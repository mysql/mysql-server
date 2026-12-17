# Binlog Parallel Flush

- Primary issue: mysql/mysql-server#832
- Related issues: mysql/mysql-server#833 (depends on this proposal),
  mysql/mysql-community#114 (original proposal), mysql/mysql-community#126
  (discussion)
- Design: `design/binary-log/832-binlog-parallel-flush.md`
- Contributors: Libing Song, Genze Wu
---

## 1. High Level Design (HLD)

### 1.1 Executive Summary

On large servers with many concurrent writers, MySQL commit throughput
stops growing because the binary log is written for one group of
transactions at a time by a single session. Binlog Parallel Flush lets
many groups prepare their binary log data and finish their commits at
the same time, which improves write performance at high concurrency.

### 1.2 Motivation and User Stories

With the binary log enabled, the commit throughput of a large server stops
growing long before its CPUs and storage are busy: at high concurrency
the binary log is written for one group of transactions at a time, and
every other committing transaction waits for it.

Users need more throughput without giving up anything the binary log
guarantees today: the same content, durability and crash recovery, and
replication and tools that keep working unchanged.

- As a database administrator (DBA) I want MySQL to deliver higher write
  throughput with 128 or more concurrent connections on a large server so
  that I use the hardware I pay for.
- As a DBA I want every workload to benefit without configuration so
  that I do not have to know which transactions the feature supports.
- As a replication operator I want the binary log to keep its content
  and order so that replicas, `mysqlbinlog` and backup tools keep working.

### 1.3 Scope

Components and functional modules extended or modified:

- Binary log: the commit path (grouping transactions, writing them to the
  binary log file, syncing the file, committing them), which replaces
  today's binary log group commit for every transaction.
- Server configuration: new system variables and their observability,
  and the deprecation of the sync delay variables.

Out of scope:

- Windows, where the feature has not been tested.


### 1.4 Related Work

- Issue mysql/mysql-server#833, "Deferred Binlog Sync with Redo Protection",
  depends on this proposal. It addresses the second bottleneck, the two
  disk syncs in a row, by protecting binary log data with the InnoDB redo
  log so that the binary log file sync can leave the commit path.

### 1.5 References

- Dimitri Kravtchuk, "MySQL Performance: 8.0 and binlog group commit"
  (analysis showing the binary log as the scalability limit).

---

## 2. Requirements

### 2.1 Functional Requirements

- FR-1 The feature MUST apply to every commit that writes the binary log,
  whatever the transaction and the server settings, without a setting to
  enable it.
- FR-2 There MUST be no observable change in the behaviour of the binary
  log, including:
  - its content;
  - binary log transaction compression and binary log encryption;
  - durability and crash recovery, except when the binary log is synced
    with `sync_binlog` other than 1;
  - reading a binary log file while it is being written;
  - replicas, `mysqlbinlog`, binlog dump clients and semisynchronous
    replication;
  - Group Replication;
  - the commit order kept by `binlog_order_commits` and
    `replica_preserve_commit_order`;
  - binary log administration statements;
  - error handling under `binlog_error_action`;
  - clean shutdown.

### 2.2 Non-Functional Requirements

- NFR-1 Performance: on the reference setup of issue #832 (64-core server,
  sysbench `oltp_write_only` and `oltp_update_non_index`, 8 tables x 1M
  rows, `sync_binlog=1`, `innodb_flush_log_at_trx_commit=1`,
  `binlog_order_commits=OFF`) the feature
  MUST deliver higher transactions per second than today at 128 threads and
  above, MUST NOT reduce transactions per second by more than 3% at
  32 threads or below, and the 99th percentile commit latency at 256
  threads MUST NOT be higher than today's.
- NFR-2 Performance where groups gain less: with
  `binlog_order_commits=ON`, and with transactions larger than
  `binlog_buffer_size`, throughput and commit latency MUST NOT be worse
  than today's.

---

## 3. High Level Specification (HLS)

### 3.1 Technical Summary

Today `ordered_commit()` runs three serialized stages, each led by one
session at a time:

```
flush stage  (LOCK_log)    : flush engine redo, assign GTIDs, format every
                             transaction cache into the binlog file
sync stage   (LOCK_sync)   : fsync according to sync_binlog
commit stage (LOCK_commit) : engine commit, GTID state, after_commit hooks
```

The stages form a pipeline: a group can sync or commit while the next
group is in the flush stage. But only one group at a time is in the
flush stage, and its leader formats and writes every transaction cache
under `LOCK_log`. That serialization is what the new path removes.

The new path keeps `LOCK_log` only for what fixes the binlog order, and
lets many groups do everything else concurrently. Groups A, B and C run
at the same time. The only step they take one after another is a sub part
of the old Flush that we now call Flush Prepare, where it decides binlog
order. It gives each group its binlog position, global transaction
identifiers (GTIDs) and sequence numbers. It runs under `LOCK_log`;
subsequent work of different groups can overlap. And in order to make the
rest of the flush parallel, we introduce a ring
buffer where caches will be concurrently written to, and from where a
background thread will write data according to the order defined in the
flush prepare. A summary of the process can be found below:

```
 Committing sessions (groups A, B, C)               Background
 ====================================               ==========

   group A      group B      group C
 ┌─────────┐  ┌─────────┐  ┌─────────┐
 │grouping │  │grouping │  │grouping │ flush stage queue:
 └────┬────┘  └────┬────┘  └────┬────┘ leader + followers
      │            │            │
      ▼            ▼            ▼
 ┌───────────────────────────────────┐
 │ flush prepare                     │
 │ (LOCK_log, one group at a time)   │
 └────┬────────────┬────────────┬────┘
      │            │            │
      ▼            ▼            ▼
 ┌─────────┐  ┌─────────┐  ┌─────────┐    flush     ┌──────────────────┐
 │ flush   │  │ flush   │  │ flush   │ ───────────► │ ring buffer      │
 └────┬────┘  └────┬────┘  └────┬────┘ in parallel  │ [ A | B | C ... ]│
      │            │            │                   └─────────┬────────┘
      ▼            ▼            ▼                             │ contiguous
 ┌─────────┐  ┌─────────┐  ┌─────────┐                        ▼ published groups
 │ wait    │  │ wait    │  │ wait    │    wake      ┌──────────────────┐
 │ flushed │  │ flushed │  │ flushed │ ◄─────────── │ flush thread     │
 │ /synced │  │ /synced │  │ /synced │ sync_binlog  └─────────┬────────┘
 │         │  │         │  │         │ != 1                   │ wake every
 │         │  │         │  │         │                        │ sync_binlog
 │         │  │         │  │         │                        │ groups
 │         │  │         │  │         │    wake                ▼
 │         │  │         │  │         │ ◄─────────── ┌──────────────────┐
 │         │  │         │  │         │ sync_binlog  │ sync thread      │
 └────┬────┘  └────┬────┘  └────┬────┘ = 1          └──────────────────┘
      │            │            │
      ▼            ▼            ▼
 ┌─────────┐  ┌─────────┐  ┌─────────┐
 │ commit  │  │ commit  │  │ commit  │ engine commit + GTID state,
 │ group   │  │ group   │  │ group   │ release followers
 └─────────┘  └─────────┘  └─────────┘
```

The boxes in the diagram, top to bottom, are the steps every group goes
through; the right column is shared by all groups:

1. **grouping.** Groups are formed by the flush stage queue of today's
   binary log group commit: committing sessions enter the queue, the first
   one becomes the leader and the others its followers.
2. **flush prepare** (`LOCK_log`, one group at a time). The leader
   computes the exact byte length of the group's events, assigns
   automatic GTIDs, sequence numbers and `last_committed`, and allocates
   the group's binlog position `(start, length)`.
3. **flush** (in parallel). Without holding `LOCK_log`, the leader flushes all
   caches of the group into the ring buffer. It then flushes the engine log, so
   that every transaction of the group is durably prepared before its events can
   reach the file, and publishes the group. Different groups flush their caches
   and the engine log in parallel.
4. **ring buffer, flush thread, sync thread** (right column). The flush
   thread takes the longest contiguous run of published groups and writes it
   to the file. The sync thread `fsync`s the flushed data. The new end
   position is published to dump threads by the flush thread when
   `sync_binlog != 1`, and by the sync thread after the `fsync` when
   `sync_binlog = 1`, so replicas never receive events that are not yet
   durable on the source, as today.
5. **wait flushed / synced.** The leader waits until the flush thread has
   written its group or, if the group waits for the sync, until the sync
   thread has synced it.
6. **commit group.** The leader commits the whole group in the engine,
   updates GTID state, runs `after_commit`, and releases its followers,
   which finish their own commits. Each group commits as soon as its wait
   ends, so groups may commit out of binlog order. When the commit order
   is required (`binlog_order_commits=ON`, the default, or a clone needs
   it), groups instead enter today's commit stage in binlog order, and its
   leader commits them in that order.

Every commit takes this path: today's flush and sync stages are removed.
A group that does not fit the buffer is not copied into it: once every
earlier group is written, its leader writes the group straight into the
file under `LOCK_log`, and the group then waits and commits like the
others.

Guarantees that follow:

- Binlog order, GTID order, sequence numbers and `last_committed` are
  fixed in the flush prepare step under `LOCK_log`, so they are
  identical to today (FR-2).
- The file is always a prefix: the flush thread writes groups in
  allocation order and only when contiguous, and a leader writes its
  group straight into the file only after every earlier group (FR-2).
- A transaction is visible in the file only after it is durably prepared
  in the engine, and committed in the engine only after its group is
  flushed or synced, so recovery is unchanged (FR-2).

#### Alternatives Considered

- Keeping the existing three-stage protocol: split its flush stage into
  two (flush prepare and a parallel flush) and let the leaders write and
  sync the file themselves. Coordinating many leaders that write and sync
  one file in order is complex, and Deferred Binlog Sync with Redo
  Protection (mysql/mysql-server#833) needs flush and sync to run
  separately from the leaders. Separate background flush and sync threads
  serve both.
- Committing each transaction on its own, without groups: every
  transaction does flush prepare, the flush and the wait by itself. At
  high concurrency this means many more threads competing for CPU, much
  more contention on `LOCK_log` and the other shared mutexes, and many
  small writes instead of a few large ones. Tests showed it performs worse
  than today's binary log group commit.


### 3.2 User Interface

#### Controls

New system variables, one subsection each.

##### sync_binlog_interval

- NAME: `sync_binlog_interval`
- VALUES: 1 to 100000000 (microseconds)
- DEFAULT: 1000000
- SCOPE: GLOBAL
- REPLICATED: No
- DYNAMIC: Yes
- PERSIST: PERSIST
- PRIVILEGES: read: none; update: `SYSTEM_VARIABLES_ADMIN`
- COMMAND LINE: Yes, `--sync-binlog-interval=#`
- DESCRIPTION: When `sync_binlog` is not 1, the longest time the server
  waits after a binary log sync completes before it starts the next one.
  With `sync_binlog=N`, a sync also starts after `N` groups. The time
  between two syncs can exceed this interval by the duration of a sync
  and by scheduling delays.
- OBSERVABILITY: `SHOW GLOBAL VARIABLES` and
  `performance_schema.global_variables` show the runtime value, which is
  always the configured value; `performance_schema.persisted_variables`
  shows a persisted value.

##### binlog_buffer_size

- NAME: `binlog_buffer_size`
- VALUES: 1048576 to 4294967295 (bytes)
- DEFAULT: 10485760 (10 MiB)
- SCOPE: GLOBAL
- REPLICATED: No
- DYNAMIC: Yes
- PERSIST: PERSIST
- PRIVILEGES: read: none; update: `SYSTEM_VARIABLES_ADMIN`
- COMMAND LINE: Yes, `--binlog-buffer-size=#`
- DESCRIPTION: Size of the memory buffer that holds binary log data before
  it is written to the binary log file.
- OBSERVABILITY: `SHOW GLOBAL VARIABLES` and
  `performance_schema.global_variables` show the runtime value, which is
  always the configured value; `performance_schema.persisted_variables`
  shows a persisted value. The allocated buffer is shown by the
  Performance Schema memory instrument for the binlog buffer.

##### sync_binlog (changed)

- `1`: unchanged. A commit returns after its group is synced to disk.
- `0`: today the server never syncs the binary log and leaves it to the
  operating system. Now the server also syncs it at most
  `sync_binlog_interval` microseconds after the previous sync completes.
- `N` greater than 1: today the commit that completes every `N` groups
  waits for the sync. Now no commit waits for a sync: a commit returns
  once its group is written to the binary log file, and the server syncs
  the file after every `N` groups or `sync_binlog_interval` microseconds
  after the previous sync completes, whichever comes first. Commits
  continue while a sync is slow. As today, the number of transactions an
  operating system crash may lose is not fixed, because groups have no
  fixed size.

##### Sync delay variables (deprecated)

`binlog_group_commit_sync_delay` and
`binlog_group_commit_sync_no_delay_count` are deprecated and have no
effect, but setting them is still accepted, with a deprecation warning,
as is reading them. No commit waits before the sync: the server syncs
every group written since the previous sync with one `fsync`, so groups
are batched without a delay.

#### Observability

- Threads `binlog_flush_thread` and `binlog_sync_thread` in
  `performance_schema.threads`. Both are created at start-up when the
  binary log is enabled and run until shutdown.

- New session stages, shown as the `State` column of `SHOW PROCESSLIST`
  and in `performance_schema.threads.PROCESSLIST_STATE` and
  `events_stages_*`.
  - `Waiting for binlog write buffer available`: the leader waits for
    the flush thread to free the buffer space of its group. Seen when the
    buffer is too small for the write rate.
  - `Waiting for binlog write queue node available`: the leader waits for
    a free queue node. Seen only under extreme backlog.
  - `Waiting for binlog events to be written into binlog file`: the
    leader waits for the flush thread to write its group
    (`sync_binlog != 1`).
  - `Waiting for binlog events to be synced`: the leader waits for the
    sync thread to sync its group (`sync_binlog = 1`).
  - `Waiting for earlier binlog groups to commit`: with the commit order
    required, the leader waits until the previous group has entered the
    commit stage.
  - `Waiting for binlog write queue empty`: a session waits until every
    buffered group is written and synced, before a rotation, a reset or
    shutdown; or only until every buffered group is written, before a
    leader writes a group that does not fit the buffer, before a buffer
    resize and before reading the current binary log position
    (`SHOW BINARY LOG STATUS`, `SHOW BINARY LOGS`,
    `performance_schema.log_status`, clone).
  - Followers keep the existing `waiting for handler commit` state.
- Status variables:
  - `binlog_total_write_groups`: global count of commit groups for both
    buffer write and direct write groups in flush stage.
  - `binlog_direct_write_groups`: global count of those groups selected
    for direct write (see 4.1.15).

  Each counter is incremented once per group when the write path is
  selected, regardless of a later failure. Both are visible in
  `SHOW GLOBAL STATUS` and `performance_schema.global_status`.
- Performance Schema tables: none added, removed or modified.
- New instrumentation keys, all in the `sql` category:
  - threads: `binlog_flush_thread`, `binlog_sync_thread`;
  - mutexes: flush and sync mutexes, and the 64 leader wait-shard mutexes;
  - conditions: flush, flushed, sync and synced conditions, and the leader
    wait-shard conditions;
  - memory: the binlog buffer.
  The 256 follower shards of the flush stage queue reuse the existing
  `MYSQL_BIN_LOG::LOCK_done` and `MYSQL_BIN_LOG::COND_done` keys. The
  mutex `MYSQL_BIN_LOG::LOCK_sync_queue` is removed with the sync stage.
- Error log messages, server component:
  - A failed background write or sync logs the reason "Could not write
    the binary log file." or "Could not sync the binary log file." in
    the existing messages of `binlog_error_action`:
    `ER_BINLOG_LOGGING_NOT_POSSIBLE` with `ABORT_SERVER`,
    `ER_TURNING_LOGGING_OFF_FOR_THE_DURATION` with `IGNORE_ERROR`.
  - New `ER_BINLOG_BUFFER_ALLOCATION_FAILED`, error: "Could not allocate
    %u bytes for binlog_buffer_size. Lower binlog_buffer_size or make
    more memory available." The server does not start.
  - A failed writer-thread creation logs
    `ER_FAILED_TO_CREATE_BINLOG_WRITER_THREAD` with the thread name and
    error number. The server does not start.
  - A failed `SET GLOBAL binlog_buffer_size` returns the existing client
    error `ER_OUTOFMEMORY`.

#### Usage

```sql
-- full durability, highest concurrency: no commit order
SET PERSIST binlog_order_commits = OFF;
SET PERSIST sync_binlog = 1;

-- request periodic syncing with a 10 ms wait after each sync
SET PERSIST sync_binlog = 0;
SET PERSIST sync_binlog_interval = 10000;
```

### 3.3 Security

Not applicable.

### 3.4 System Resources

- Memory: one buffer of `binlog_buffer_size` bytes (10 MiB by default),
  allocated at start-up whenever the binary log is enabled, and replaced
  only when the variable is set. 
- Threads: two background threads, `binlog_flush_thread` and
  `binlog_sync_thread`, for the life of the server when the binary log is
  enabled.
- CPU: the flush thread runs only when a group is published. The sync
  thread waits at most `sync_binlog_interval` (1 s by default) after a
  sync and does nothing if no data waits for a sync, so an idle server
  pays one wake-up per interval.
- Disk: the same bytes as today, in fewer and larger writes; the number
  of syncs follows `sync_binlog`, plus at most one per
  `sync_binlog_interval`.

### 3.5 Deployment and Installation

Not applicable.

### 3.6 Protocols

Not applicable.

### 3.7 Failure Model

Abnormal restart, write and sync errors, disk full and network: same
as the original.

New in this feature:

- Normal restart: shutdown writes and syncs every queued group before
  the flush and sync threads stop.
- Memory: a `binlog_buffer_size` buffer that cannot be allocated at
  startup stops the server from starting.

### 3.8 Upgrade/Downgrade

Not applicable.

### 3.9 Cross-version Replication

Not applicable.

---

## 4. Low Level Design (LLD)

### 4.1 Block Diagram

```
 sql/rpl_commit_stage_manager               sql/binlog.cc
 ┌─────────────────────────────────┐        ┌─────────────────────────────────┐
 │ flush stage queue forms groups; │        │ ordered_commit(): the leader    │
 │ follower done shards; commit    │ ─────► │ holding LOCK_log hands the      │
 │ stages for ordered groups       │ leader │ group to parallel flush;        │
 │                                 │        │ rotation, reset drain           │
 └─────────────────────────────────┘        └────────────────┬────────────────┘
                                                             │ commit()
                                                             ▼
 sql/binlog_event_writer.h (new)            sql/binlog_parallel_flush (new)
 ┌─────────────────────────────────┐        ┌─────────────────────────────────┐
 │ writes events to any stream     │        │ flush prepare, parallel flush,  │
 │ at a given start position       │ ◄───── │ serial write, ring buffer,      │
 └─────────────────────────────────┘  write │ write queue, flush and sync     │
                                            │ threads, commit of the group    │
 sql/rpl_gtid                               └────────────────┬────────────────┘
 ┌─────────────────────────────────┐                         │
 │ GTID commit without LOCK_commit │                         │
 │ shared by concurrent groups     │ ◄───────────────────────┘
 └─────────────────────────────────┘  concurrent groups
```

- `sql/rpl_commit_stage_manager`: the flush stage queue of today's binary
  log group commit (BGC) still forms the groups. The commit and
  after-commit stages remain for groups that
  commit in binlog order; the sync stage is removed. The commit order
  flush stage is split out of the binary log commit.
- `sql/binlog.cc`: `ordered_commit()` hands every group to
  `Binlog_parallel_flush::commit()`; the code of today's flush, sync and
  commit stages is removed from it. Rotation and reset drain first.
- `sql/binlog_parallel_flush` (new): flush prepare under `LOCK_log`,
  parallel flush into the ring buffer, serial writes of groups that do
  not fit it, the flush and sync threads, and the commit of the group.
- `sql/binlog_event_writer.h` (new): the event writer, moved out of
  `binlog.cc`, writes into the buffer at the group's position.
- `sql/rpl_gtid`: GTID state accepts concurrent groups.

#### 4.1.1 Grouping with the Flush Stage Queue

Groups are formed by the flush stage queue (`BINLOG_FLUSH_STAGE`) of
today's binary log group commit. `ordered_commit()` is unchanged up to
the flush stage: a replica applier preserving the commit order waits for
its turn (Stage #0), and every session enters the flush stage queue. The
first session in the queue is the leader and takes `LOCK_log`; the others
are followers and wait for it, as today. The leader then calls
`Binlog_parallel_flush::commit()`. Because the queue is the same, Group
Replication tickets and the existing sync points keep working.

#### 4.1.2 Flush Prepare

Once it holds `LOCK_log` and has taken the queue, the leader prepares the
group:

1. Assign automatic GTIDs to the members.
2. Assign sequence numbers and compute `last_committed` in binlog order.
   The dependency trackers need this order because writeset history can be
   reset when full.
3. Compute the exact serialized size of the group's events.
4. Reserve the group's binlog position and queue index.
5. If the group's event size is at least the binlog buffer size, use
   the direct flush path: flush engine logs and write the group
   under `LOCK_log` (see 4.1.15).
6. Increment the existing prepared transaction ID (XID) group counter before
   releasing the lock, so rotation waits for the group to commit.

Then it releases `LOCK_log`.

#### 4.1.4 Binlog Buffer

The binlog buffer is a circular buffer of `binlog_buffer_size` bytes.

##### Mapping between the buffer and the binlog file

Two positions describe the state; both are binlog file positions:

- `m_flushed_pos`: everything before it has been written to the binlog
  file. It equals the file's end position.
- `m_reserved_pos`: the end of the file-position ranges reserved for
  groups. Reservation does not allocate buffer memory and can run ahead
  of writing by more than the buffer size.

The file is logically cut into blocks of `binlog_buffer_size` bytes, and
every block maps onto the whole buffer at a fixed offset:

```
buffer_offset = binlog_pos mod binlog_buffer_size
```

So the buffer divides the allocated part of the file into three regions:

```
                               ┌───────────────────┐
                               ▼                   │
                              ┌─────────────┐      │
             Circular Buffer  │ 2nd  ┆ 1st  │      │
                              │ part ┆ part │      │
                              └─────────────┘      │
Current binlog  ┆             ┆      ┆      ┆      │      ┆             ┆
  ▓▓▓▓▓▓▓▓▓▓▓▓▓▓┆▓▓▓▓▓▓▓▓▓▓▓▓▓┆▓▓▓▓▓▓░░░░░░░┆░░░░░░░░░░░░░┆░░░░░░░░░░ ──►
  ▲                                  ▲             ▲                ▲
  │                                  │             │                │
  │                                  │             │                │
  0                            m_flushed_pos m_flushed_pos   m_reserved_pos
                                             + buffer size

  └──── data written into file ─────┘└─ available ─┘
                                     └────── allocated buffer ──────┘
```

- Written to the file: positions below `m_flushed_pos`. Their buffer
  region is free and will be reused by later positions.
- Available buffer: positions in `[m_flushed_pos, m_flushed_pos +
  binlog_buffer_size)`. A group may write them into the buffer now.
- Allocated but not writable: positions at or beyond
  `m_flushed_pos + binlog_buffer_size`. Their buffer region still holds
  data the flush thread has not written; the group must wait.

##### Reserving a range for a group (`reserve_pos`)

Under `LOCK_log` the leader reserves a contiguous file-position range
`[m_reserved_pos, m_reserved_pos + length)` for its group and advances
`m_reserved_pos`; the group's first byte lands at the old
`m_reserved_pos`, which is also the position used for `end_log_pos` in
the event headers. One queue slot is taken at the same time (slot index =
allocation order). This reserves logical positions, not extra buffer
memory; a group waits for its range to become writable before copying.

##### Checking that the buffer can be written (`wait_for_buffer_available`)

Before writing, the leader waits until

```
start + length <= m_flushed_pos + binlog_buffer_size
```

i.e. until its whole range lies inside the available buffer. The flush
thread wakes it each time it advances `m_flushed_pos`. Because allocation is in
`LOCK_log` order and the flush thread writes positions in that same order, the
condition becomes true once the older groups are written; a buffered group
never exceeds the buffer size. A larger group uses direct writing
(see 4.1.15);

#### 4.1.5 Parallel Flush

After flush prepare, without holding `LOCK_log`, the leaders flush
binlog caches of all transactions into the binlog buffer in parallel.
Major actions are described below:

1. flushes the engine log, so the group is durably prepared before its
   events can reach the file;
2. waits until the buffer region of its group is free;
3. flush binlog caches of every transaction into the buffer.
4. Publish the group and wakes the flush thread, then flush thread will
   written events of the ready nodes accordingly.
   Write-state queue (described below) is used to publish a group, tells
   flush thread a group is ready for write.

Different groups can perform these steps concurrently.

##### Writing into the buffer (`write_to_buffer`)

The group's events are copied to `buffer_offset = start mod
binlog_buffer_size`. Several groups write their
own ranges at the same time without any lock, since the ranges are
disjoint by construction.

#### 4.1.6 Flush Thread

Leaders finish writing their parts of the buffer in any order, but the
file must be written in binlog order. The write state queue tells the
flush thread which groups are complete and in which order.

##### Write state queue

- `m_write_queue_nodes`: `QUEUE_NODE_COUNT` nodes, each holding one
  atomic `end_pos`, the binlog end position of its group.
- `m_assigned_index`, `m_flushed_index`, `m_synced_index`: the queue
  index of the last allocated, written and synced group.
- Every group gets a queue index when its binlog position is allocated
  (allocation order, increasing forever) and the node
  `node[index mod QUEUE_NODE_COUNT]` (`node` is short for
  `m_write_queue_nodes`). In the timelines below, `node[a]` is short for
  `node[a mod QUEUE_NODE_COUNT]`.
- `end_pos` is atomic, so publishing a group needs no mutex.
- A node with `end_pos` beyond `m_flushed_pos` is "published"; the flush
  thread writes published nodes in index order only.
- `QUEUE_NODE_COUNT` : each node holds a whole group, and far
  fewer groups are in flight even with thousands of sessions. A node is
  reused after the sync thread has processed its group and advanced
  `m_synced_index`.

The queue maps onto the index space exactly like the buffer maps onto
the file:

```
                                ┌───────────────────┐
                            ┌───┼───────────────┐   │
                        ┌───┼───┼───────────┐   │   │
                        ▼   ▼   ▼           │   │   │
                      ┌───────────────────┐ │   │   │
      Circular Queue  │   │   │   ┆   │   │ │   │   │
                      └───────────────────┘ │   │   │
  ┆                   ┆           ┆ ▲     ┆ │   │   │         ┆
  │▓▓▓│▓▓▓│▓▓▓│▓▓▓│▒▒▒┆▒▒▒│▒▒▒│▒▒▒┆   │   ┆   │   │   │   │   ┆   │   │   │ ──►
  ▲               ▲               ▲                   ▲                   ▲
  │               │               │                   │                   │
  │               │               │                   │                   │
  0        m_synced_index  m_flushed_index     m_synced_index       m_assigned_index
                                               + QUEUE_NODE_COUNT

  └─── synced ───┘└── flushed ───┘
                  └───────── available nodes ─────────┘
                  └──────────────── assigned nodes ───────────────────────┘
```

A node for `index` can be used when
`index - m_synced_index < QUEUE_NODE_COUNT`. The limit shown above is
exclusive; the leader waits when its index reaches or exceeds it.

- `m_synced_index <= m_flushed_index <= m_assigned_index`.
- The write queue is empty when `m_flushed_index == m_assigned_index`;
  the sync queue is empty when `m_synced_index == m_assigned_index`.
- If a leader must wait to reuse a node, it wakes the sync thread. This
  reduces pressure on the node queue by allowing the nodes to be freed
  upon sync.

##### Waking the flush thread

The flush thread sleeps on a condition variable, `m_flush_cond`, guarded
by `m_flush_mutex`. A leader that has published its group takes
`m_flush_mutex`, sets `m_flush_pending`, signals `m_flush_cond`, and
releases the mutex. The flush thread, after each flush, takes the mutex
and waits on the condition only if `m_flush_pending` is not set, then
clears it. The flag keeps a wake-up that arrives while the flush thread
is writing, so it is never lost.

##### One flush (`flush`)

Starting at `m_flushed_index + 1`, take the longest run of consecutive
published nodes. The run stops at the first node that is not published.
Write the buffer region `[m_flushed_pos, end of the run)` to the file,
then flush the file. Then, in this order:

1. call `after_flush` for each written group, in queue order;
2. publish the end position to dump threads if no group in the run waits
   for sync;
3. advance `m_flushed_pos`, then `m_flushed_index` to the last node of
   the run (this frees buffer space);
4. broadcast the shards from `head` through the highest index in the run
   whose node does not wait for sync, if any (see 4.1.11);
5. count the written groups and wake the sync thread at the configured
   threshold or when any group in the run waits for sync.

A write or flush error stops the thread; the indexes are not advanced.
The failure protocol in 4.1.14 wakes pending waiters.

##### Waiting for the flush (`wait_for_binlog_flushed`)

The leader returns at once if `m_flushed_index` has reached its queue
index. Otherwise it waits on condition shard `queue_index mod 64` until
it has.

##### Synchronisation between leaders and the flush thread

Three things connect a leader and the flush thread: the node's `end_pos`
(leader to flush thread, "my group is ready"), `m_flush_pending` and
`m_flush_cond` (leader to flush thread, "wake up"), and
`m_flushed_index` plus one of the 64 condition shards (flush thread to
leader, "your group is written"). The timeline below shows two leaders,
A then B, with the flush thread asleep when A publishes:

```
 time Leader A                   Leader B                      Flush thread
  │  ────────                    ────────                      ────────────
  │
  │  events written to buffer                                  asleep (m_flush_cond)
  │  node[a].end_pos = end_a
  │
  │  lock m_flush_mutex
  │  m_flush_pending = true
  │  signal m_flush_cond ──────────────────────────────────────► wakes
  │  unlock m_flush_mutex
  │
  │                              events written to buffer      flush():
  │                              node[b].end_pos = end_b         run = a, b
  │                              lock, set pending,              write up to end_b
  │                              signal, unlock                  flush file
  │
  │  wait_for_binlog_flushed(a)                                m_flushed_pos = end_b
  │    a <= m_flushed_index? no                                m_flushed_index = b
  │
  │   ┌ WAIT cond[a mod 64] ┐
  │   │                     │             broadcast
  │   │                     │    ◄──────────────────────────── wake shards of a .. b
  │   └─────────────────────┘                                  (through last write waiter)
  │
  │  after_sync, commit ...      wait_for_binlog_flushed(b):     lock m_flush_mutex
  │                                b <= m_flushed_index? yes     pending? yes: flush()
  │                                no wait                       nothing new
  │                                                              pending? no
  │                                                              wait on m_flush_cond
  ▼
```

#### 4.1.7 Sync Thread

The sync thread is the only writer of `m_synced_index`, the index of the
last node whose data is known to be on storage. It decides when to call
`fsync` from two inputs: the flush thread's progress and the
`sync_binlog_interval` timer.

##### State

- `m_synced_index`: nodes up to it are on storage.
- `m_sync_mutex` and `m_sync_cond`: wake the sync thread;
  `m_sync_pending`, under `m_sync_mutex`, records a wake-up that arrived
  while the thread was busy.
- `m_synced_cond`: wakes a session draining the queue, not group leaders;
  leaders use the shards described below.

Leaders waiting for their group to be synced do not use `m_sync_mutex`:
they sleep on the same 64 condition shards as leaders waiting for the
flush, so that an `fsync` wakes only the leaders whose groups it
covered.

##### One sync (`sync`)

1. Snapshot `m_flushed_index` and then `m_flushed_pos`. If the index is
   not beyond `m_synced_index` there is nothing to do.
2. `fsync` the binlog file. Everything the flush thread had written up to
   the snapshot was in the file before the `fsync` started, so it is
   covered.
3. Check whether any group in the synced range waits for sync. If so,
   publish the snapshot position to dump threads if it is beyond the
   position already published.
4. Set `m_synced_index` to the snapshot index.
5. If any group in the range waits for sync, broadcast the shards from the
   previous synced index plus one through the snapshot index (see 4.1.11).
   Wake leaders waiting to reuse nodes.

##### Main loop (`run_sync`)

1. Call `sync()`, and wake a session waiting for the drain, if any.
2. Go to 1 at once if `m_sync_pending` is set: a wake-up arrived while
   the `fsync` was running, and waiting for another one would add a whole
   `fsync` of latency to groups that are already written.
3. Otherwise wait on `m_sync_cond` for at most `sync_binlog_interval` µs,
   then go to 1 regardless of `m_sync_pending`. The timeout bounds the wait
   between the end of one `fsync` and the start of the next. It serves
   `sync_binlog = 0` and `sync_binlog = N` when fewer than N groups arrive.
   Other events can wake the thread earlier, as listed below.

##### Who wakes the sync thread

All wakers set `m_sync_pending` and signal `m_sync_cond` under
`m_sync_mutex`.

- The flush thread or a direct-write leader, at the `sync_binlog` group
  threshold or when a written group waits for sync.
- A leader waiting for a reusable queue node, even if its group does not
  wait for sync.
- `SET GLOBAL sync_binlog` and `SET GLOBAL sync_binlog_interval`, so a
  new setting takes effect without waiting out the old timeout.
- A session draining the queue, which then waits on `m_synced_cond`
  until `m_synced_index == m_assigned_index`.

##### Waiting for the sync (`wait_for_binlog_synced`)

Like the flush wait, with `m_synced_index` in place of
`m_flushed_index` and on the same shard.

```
 time Leader 1          Leader 2           Flush thread       Sync thread
  │  ────────           ────────           ────────────       ───────────
  │
  │  publish node 1                        write node 1       asleep
  │                                        flushed_index = 1
  │                                        sync_binlog reached
  │                                        signal ──────────► wakes
  │
  │  wait synced(1)                                           sync():
  │    1 <= synced? no                                          flushed = 1
  │                                                             fsync ...
  │   ┌ WAIT cond[1] ┐
  │   │              │  publish node 2
  │   │              │                     write node 2
  │   │              │                     flushed_index = 2
  │   │              │                     signal ──────────► (in fsync: sets
  │   │              │                                        m_sync_pending)
  │   │              │                                        fsync done
  │   │              │                                        synced_index = 1
  │   │              │ ◄─ broadcast ───────────────────────── wake shards 1..1
  │   └──────────────┘
  │  after_sync,        wait synced(2)                        pending: sync()
  │  commit ...           2 <= synced? no                     fsync,
  │                                                           synced_index = 2
  │                      ┌ WAIT cond[2] ┐
  │                      │              │ ◄─ broadcast ────── wake shards 2..2
  │                      └──────────────┘
  │                     after_sync,                           timed wait on
  │                     commit ...                            m_sync_cond
  ▼
```

#### 4.1.8 Committing After Flush or Sync and Changing `sync_binlog`

The leaders, the flush thread and the sync thread run at the same time
and may each read a different value of `sync_binlog`, so if each simply
used the value it read, a change could:

- Unnecessarily delay a group commit until the periodic sync, because the
  sync thread now runs only every sync_binlog_interval;
- let a leader re-read the value and wait for something other than what
  its group was prepared for;
- leave data flushed under `sync_binlog = 1`, which the flush thread did
  not publish, unseen by dump threads until a later write.

The design below avoids these without pausing commits.

1. During flush prepare under `LOCK_log`, the leader decides whether its
   group waits for sync: it does so when `sync_binlog = 1`; otherwise it
   waits for the write. The leader keeps this decision and stores it in
   the group's write-state node as `wait_for_sync` before publishing the
   buffered group or writing it directly.
2. The leader waits for `m_synced_index` or `m_flushed_index` to reach
   its group, according to that decision. A later change to `sync_binlog`
   does not change its wait.
3. After writing groups, the flush thread uses their write-state flags to
   broadcast to write waiters and wake the sync thread if a group waits
   for sync. After syncing, the sync thread uses the flags to broadcast
   to sync waiters. A direct-write leader also wakes the sync thread if
   its group waits for sync. Each leader rechecks its progress index after
   waking.

The end position published to dump threads also follows `wait_for_sync`.
If a group waits for sync, the sync thread publishes the position after
`fsync`; otherwise, the flush thread publishes it after the write. For a
run of groups, the flush thread publishes its end only if none of the
groups waits for sync. A direct-write leader publishes its group's end
after the write when the group does not wait for sync.

When `sync_binlog` changes from 1 to 0, the flush thread can publish a
later end position before the sync thread publishes its earlier captured
position. Therefore, `update_binlog_end_pos(pos)` checks under
`LOCK_binlog_end_pos` that the published position is smaller than `pos`
before updating it and notifying dump threads. The published position
cannot move backward. Existing BGC also prevents the published position
from moving backward.

#### 4.1.9 Switching Between Sync and Async Mode

The flush thread writes the file in the background, at positions handed
out from `m_reserved_pos`, while rotation and reset write and close the
file through the file object at its current position. The two must never
run at the same time. The writer therefore has two modes, recorded in
`m_async_mode`, and the flag is changed only under `LOCK_log`:

- **sync mode**: the file object's position is the truth; nothing is
  buffered; `m_reserved_pos` and `m_flushed_pos` are not maintained and
  may become stale.
- **async mode**: `m_reserved_pos` is the truth; the file object's
  position equals `m_flushed_pos` and lags behind by whatever is still
  in the buffer or yet to be written into it.

```
                 first allocation (reserve_pos, under LOCK_log):
                 m_reserved_pos = m_flushed_pos = file position; no wait
   ┌───────────┐ ─────────────────────────────────────────────► ┌────────────┐
   │ sync mode │                                                │ async mode │
   │ file pos  │ ◄───────────────────────────────────────────── │ positions  │
   │ is truth  │   switch_to_sync_mode (under LOCK_log):        │ handed out │
   └───────────┘   wait write queue empty, then sync queue empty│ from       │
                                                                │ m_alloc... │
                                                                └────────────┘
```

##### Entering async mode

The first group that allocates a position while the writer is in sync
mode does the switch, also for a serial write: under `LOCK_sync` (so
that no sync or close of the file object is in progress) it reads the
file object's position into `m_reserved_pos` and `m_flushed_pos`, then
sets `m_async_mode`.

##### Leaving async mode (`switch_to_sync_mode`)

The caller holds `LOCK_log`, so no new position can be allocated while
it runs. If the writer is in async mode it drains the queue
(`wait_for_queue_empty`):

1. Wait until the write queue is empty, `m_flushed_index ==
   m_assigned_index`. Every allocated byte is now in the file and the
   file object's position equals `m_reserved_pos`.
2. Wake the sync thread and wait until the sync queue is empty,
   `m_synced_index == m_assigned_index`. Every allocated byte is now on
   storage.

After clearing `m_async_mode`, the caller can perform synchronous file
operations using the file object's position. The next group allocation
re-enters async mode by re-reading that position.

##### Who switches to sync mode

- Binary log rotation (`new_file_impl`), after `wait_for_prep_xids()`,
  so that the old file is complete and synced before it is closed.
- `RESET BINARY LOGS AND GTIDS` (`reset_logs`), before the files are
  deleted.
- Shutdown, before the two threads are stopped.

##### Rotation and the queue

After a rotation the writer is in sync mode and the rotation has
written the new file's header. `open_binlog_file()` then clears
`end_pos` in every queue node, so that a position left over from the old
file can never be taken for a published node in the new one. The three
indexes are not reset; they keep increasing across files, which is why
`m_synced_index <= m_flushed_index <= m_assigned_index` stays true. The
first parallel group in the new file re-enters async mode and reads the
position after the header.

##### Reading the current position (`raw_get_current_log`)

`SHOW BINARY LOG STATUS`, `SHOW BINARY LOGS`,
`performance_schema.log_status` and clone read the current position
under `LOCK_log`, and a backup or clone records it as the point a
replica continues from, so it must end a complete group. In async mode
the file object's position is moved by the flush thread without
`LOCK_log` and can stop inside a group.

In async mode `raw_get_current_log()` therefore first waits until the
write queue is empty (`m_flushed_index == m_assigned_index`), then
reads the file position as today. `LOCK_log` stops new allocations
meanwhile, so the position ends the last group, as after the removed
flush stage. Writing needs no lock the reader holds, so the wait cannot
deadlock.

#### 4.1.10 Start-up and Shutdown

The buffer and the flush and sync threads are set up with the binary
log and stay until shutdown:

- At start-up, `init()` allocates `binlog_buffer_size` bytes and creates
  the two threads, before replication starts, so every commit finds
  them. The server does not start if either fails.
- At shutdown, `cleanup()` drains the queue under `LOCK_log`, then stops
  the threads.

##### Changing `binlog_buffer_size`

The `ON_UPDATE` function `update_binlog_buffer_size()` replaces the
buffer under the global variable locks, so concurrent `SET` statements
are serialized and the value shown is the size of the buffer in use:

1. allocate the new buffer without `LOCK_log`; on failure the old value
   is restored and `SET` returns `ER_OUTOFMEMORY`;
2. under `LOCK_log`, which stops new allocations, wait until every
   allocated group is written, then install the new buffer;
3. free the old buffer after releasing `LOCK_log`.

Taking `LOCK_log` under the global variable locks follows the existing
order of `max_binlog_size`.

#### 4.1.11 Condition and Mutex Shards

Waiting sessions are split into mutex/condition shards, and a wake-up
broadcasts only the shards of the sessions that are done, to avoid the
thundering herd of a single condition.

##### BGC Follower Completion Wait Shards

The flush stage queue of `Commit_stage_manager` replaces today's single
`m_lock_done`/`m_stage_cond_binlog` pair for binlog sessions with
`m_done_shards[256]`:

- Sessions are assigned a condition index as they enter the flush queue.
  The index advances at the start of each new group and after every
  `DONE_SHARD_MEMBERS` (6) sessions within a group.
  `m_done_shard_index` holds the current index, and `m_done_shard_members`
  counts the sessions assigned to it. Each session stores its assigned
  index in `THD::m_bgc_done_shard_index` and uses shard index % 256 when
  waiting.
- Wait: a session that is not the leader of a stage it enrolls for
  (flush, commit or after commit) waits in
  `wait_for_group_done()` on shard `m_bgc_done_shard_index mod 256`
  until `tx_commit_pending` is false. A flush leader that becomes a
  follower in the commit stage therefore waits on its own shard too.
- Committing in slices: the leader of a group that is not ordered cuts
  it where the condition index changes. For each slice, in enroll order
  and its own first, it does what a commit stage leader does for its
  queue, and `signal_done()` wakes only that slice before the next one.
  The commit stage leader of ordered groups passes its whole queue to
  `signal_done()`, which broadcasts once per condition index.

##### Group Leaders

A group leader waits on entry `queue_index mod 64` in the leader wait-shard
array until the flush or sync index reaches its group. The flush or sync
thread stores the corresponding index, then locks each shard of the range
and broadcasts; the leader checks the index under the shard mutex, so no
wake-up is lost. An ordered leader waits on its own queue-index shard until
the preceding group has entered the commit stage.

Rare waits (buffer space, a free queue node, draining the queue) and the
replica appliers in the commit order queue keep a single condition each.

#### 4.1.12 Replica Preserve Commit Order

Appliers that write the binary log need nothing new: an applier gives
the turn to the next one when it enters the flush stage queue, and the
queue order is the binlog order, so the replica's binary log keeps the
source's order.

Appliers that do not write the binary log (binary log or
`log_replica_updates` off) commit in the engine in order and then use
the commit order flush stage (`COMMIT_ORDER_FLUSH_STAGE`).
The two stages are merged only so that one engine log flush
serves both an applier group and a binary log group. There is no
commit order between them: `log_replica_updates` makes all appliers
take the same path, and local sessions are not ordered with appliers.

So COMMIT_ORDER_FLUSH_STAGE is separate from the binary log commit:

- The stage has its own queue lock. The first applier in the empty
  queue is the leader and enters with `LOCK_commit`; it takes the
  queue, flushes the engine log, adds the GTIDs, releases
  `LOCK_commit` and wakes the followers.
- `LOCK_commit` serializes the groups, so their GTIDs are added in
  commit order; an applier still lets the next one commit when it
  enters the queue.
- The binary log flush stage leader does not take this queue. The
  leader hand-over between the two queues is removed.

The split costs at most one more engine log flush, and the binary log
leader does not have to commit applier groups under `LOCK_log`.

#### 4.1.13 Semisynchronous Replication

The `after_flush` hook registers each group's position with semisync
before that position is made visible to dump threads. For buffered groups,
the flush thread calls the hook in queue order after writing the data and
before publishing progress. For a direct write, the group leader calls it
after writing and before publishing progress. The flush thread publishes
the end position after the write if no group in the run waits for sync;
otherwise, the sync thread publishes it after `fsync` (see 4.1.8).

#### 4.1.14 Write and Sync Errors

With `binlog_error_action=ABORT_SERVER`, a failure aborts the server. With
`IGNORE_ERROR`, the binary log cannot always be closed immediately. Closing
requires `LOCK_log` and must wait for outstanding groups and the flush and
sync threads. A drain may already hold `LOCK_log` while waiting for the
failing group or thread. Closing from that group or thread before it has
finished its own work could therefore deadlock the drain or wait for itself.

The solution has two parts: first report the failure and wake the waiters;
then close the binary log. A leader closes after committing its group and
releasing its prepared-XID reference. A flush or sync thread closes after
it has stopped asynchronous I/O and marked itself no longer running. A
drain holding `LOCK_log` can also observe the failure and close the log
first.

#### 4.1.15 Replacing Binary Log Group Commit

Every commit that writes the binary log goes through
Binlog_parallel_flush::commit(). The existing flush-stage queue still forms
groups, but flush processing is replaced by flush prepare, parallel buffer
filling, and background file writing. The sync-stage queue and leader protocol
are replaced by the background sync thread. The commit and after-commit stages
remain for groups that require binlog commit order.

The following diagram shows the normal path for a group:

```text
                        ┌─────────────────────────────────┐
                        │ Group leader acquires LOCK_log  │
                        └────────────────┬────────────────┘
                                         ▼
                      ┌─────────────────────────────────────┐
                      │ Flush prepare: assign GTIDs,        │
                      │ reserve byte range and queue index  │
                      └──────────────────┬──────────────────┘
                                         │
                                         │ Fit the buffer?
                                         │
                  ┌──────────────────────┴──────────────────────┐
                  │ YES                                         │ NO
                  ▼                                             ▼
   ┌─────────────────────────────┐               ┌─────────────────────────────┐
   │ Release LOCK_log            │               │ Keep LOCK_log               │
   └──────────────┬──────────────┘               └──────────────┬──────────────┘
                  ▼                                             ▼
   ┌─────────────────────────────┐               ┌─────────────────────────────┐
   │ Flush engine logs           │               │ Flush engine logs           │
   └──────────────┬──────────────┘               └──────────────┬──────────────┘
                  ▼                                             ▼
   ┌─────────────────────────────┐               ┌─────────────────────────────┐
   │ Wait for buffer space       │               │ Wait for all earlier groups │
   │                             │               │ to be WRITTEN               │
   │                             │               │ (no sync wait here)         │
   └──────────────┬──────────────┘               └──────────────┬──────────────┘
                  ▼                                             ▼
   ┌─────────────────────────────┐               ┌─────────────────────────────┐
   │ Copy caches into buffer     │               │ Write caches directly       │
   └──────────────┬──────────────┘               └──────────────┬──────────────┘
                  ▼                                             ▼
   ┌─────────────────────────────┐               ┌─────────────────────────────┐
   │ Publish group as ready      │               │ Mark group written          │
   └──────────────┬──────────────┘               └──────────────┬──────────────┘
                  ▼                                             ▼
   ┌─────────────────────────────┐               ┌─────────────────────────────┐
   │ Background flush thread     │               │ Release LOCK_log            │
   │ writes groups in order      │               │                             │
   └──────────────┬──────────────┘               └──────────────┬──────────────┘
                  └──────────────────────┬──────────────────────┘
                                         ▼
                       ┌───────────────────────────────────┐
                       │ Wait for sync if sync_binlog=1    │
                       │ (otherwise writing is sufficient) │
                       └─────────────────┬─────────────────┘
                                         │
                                         │ Ordered commit?
                                         │
                  ┌──────────────────────┴──────────────────────┐
                  │ YES                                         │ NO
                  ▼                                             ▼
   ┌─────────────────────────────┐               ┌─────────────────────────────┐
   │ BGC commit and              │               │ Group leader commits        │
   │ after-commit stages         │               │ independently               │
   └─────────────────────────────┘               └─────────────────────────────┘
```

If rotation is needed, the leader keeps `LOCK_log` until rotation instead
of releasing it at the points shown. Error handling is described in 4.1.14.

##### Groups that do not fit the buffer

Commits with no captured binlog data bypass `ordered_commit()` and commit in the
engines directly;

A group will flush events into binlog file directly when its size is larger than
the buffer size. It is called direct write here. Direct write is protected by
`LOCK_log`. The major actions are below:

1. prepares flush like a normal group.
2. flushes engine logs.
3. waits until all earlier groups are written, so that the file
   position is the end of the last group and the flush thread has
   nothing to write; the sync is not waited for;
4. flushes the caches directly to the binlog file.
5. After successfully writing the group, publish its end position to dump
   threads if its stored `wait_for_sync` flag is false. Count the group
   toward the `sync_binlog` group threshold, and wake the sync thread if
   that threshold is reached. If `wait_for_sync` is true, wake the sync
   thread immediately, regardless of the current `sync_binlog` value. When
   `sync_binlog=0`, no group-count threshold applies.

From then on the group is like any other: it waits on its queue index
for the sync if needed, and commits, in binlog order when that is
required. A transaction of any size is therefore supported;
`binlog_buffer_size` only decides which groups are copied.

##### Committing in binlog order

With `binlog_order_commits=ON` or when a clone needs the commit order,
groups use the BGC commit and after-commit stages:

1. During flush prepare, the leader records whether the group is ordered.
   Consecutive ordered groups form an ordered epoch. The first ordered
   group after an unordered group, or after re-entering async mode, starts
   a new epoch.
2. After its flush or sync wait, an ordered group's leader waits for the
   preceding group in the same epoch to enter the commit stage. The first
   group of an epoch does not wait for an earlier epoch or an unordered
   group, so their commits can overlap.

   After an ON → OFF → ON change, the first group of the new ordered
   epoch can advance the highest enrolled index past an earlier epoch.
   A later group in that earlier epoch can then pass the check before its
   predecessor has enrolled and may commit first. This is permitted once
   an intervening group has been prepared with commit order disabled. It
   keeps the enrollment logic simple. As with existing BGC, setting
   `binlog_order_commits=ON` does not wait for earlier unordered commits
   to finish, so a successful `SET GLOBAL` is not a transition barrier.
   A user requiring such a barrier can use `FLUSH TABLES WITH READ LOCK`
   to quiesce commits around the change. Clone similarly enforces commit
   order and waits for prepared transactions to complete before
   it synchronizes the binlog position.
3. The leader enters the commit stage queue. Under the queue lock, it
   advances the highest enrolled index if its index is higher and wakes the next
   group's leader. The index never moves backward, since an older epoch
   can enter after a newer one.
4. The commit stage leader commits its queue under `LOCK_commit`. The
   queue then enters the after-commit stage, whose leader runs the hooks
   and releases the sessions.

Unordered groups do not wait for the preceding group to enter the commit
stage. Switching to unordered commits therefore requires no such wait.

##### Sessions with data in both caches

This happens only to anonymous transactions: a statement that would fill
both caches is refused as GTID-unsafe when the transaction commits with
a GTID. Such a session is logged as two transactions, the statement
cache first, each with its own anonymous GTID event, and the second
depends on the first. Flush prepare computes two pairs of logical
timestamps for it, one after the other, as the removed flush stage did,
and keeps the second pair for the second transaction. The size bound and
the exact size count both transactions. Transactions on
non-transactional tables need nothing more: their events are in one of
the two caches.

### 4.2 Interface Specification

Not applicable.

### 4.3 Implementation Steps

1. Binlog writer: move `Binlog_event_writer` to its own header; add a
   `binlog_cache_data::flush()` overload that writes through a given writer
   with the group's `immediate_commit_timestamp` (so all members of a group
   share one timestamp); `write_transaction()` takes that timestamp.
2. `sql/binlog_parallel_flush.{h,cc}`: the buffer and write queue, the
   two threads, `Binlog_parallel_flush::commit()`, Performance Schema
   instrumentation registration, and variable globals.
3. `MYSQL_BIN_LOG` integration: create the object for non-relay logs;
   at start-up after recovery, allocate the buffer and start the two
   threads, which run until shutdown; `ordered_commit()` leaves the
   whole commit to `commit()` once the leader holds `LOCK_log`, and the
   code of today's flush, sync and commit stages is removed from it;
   `new_file_impl()` and `reset_logs()` drain first and stop if the
   drain closed the binary log after an error; `close_binlog_on_error()`
   is split out of `handle_binlog_flush_or_sync_error()`; `cleanup()`
   tears down. `raw_get_current_log()` waits for the write queue
   to be empty in async mode. Remove the `LOCK_log` assertion in
   `write_cache()` and the `LOCK_commit` assertion in
   `process_commit_stage_queue()`; `write_cache()` no longer records the
   session's next event position from the file position, which
   `flush_thread_caches()` does for a serial write.
4. GTID state: `update_commit_group()` without `LOCK_commit` and a
   per-call `commit_group_sidnos`. Logical timestamps: computed in flush
   prepare and stored in `Transaction_ctx`, a second pair for a session
   with data in both caches; `write_transaction()` uses them.
5. `Commit_stage_manager`: the sync stage, its queue lock
   `LOCK_sync_queue` and `wait_count_or_timeout()` are removed.
   Commit order flush stage: its own queue lock, entered with
   `LOCK_commit`; remove the leader hand-over, `m_stage_cond_leader`
   and `process_final_stage_for_ordered_commit_group()`.
6. `sys_vars.cc`: two new variables; `binlog_group_commit_sync_delay`
   and `binlog_group_commit_sync_no_delay_count` are deprecated.
   `sync_binlog` and `sync_binlog_interval` wake the sync thread on
   update.
   `binlog_buffer_size` calls `set_buffer_size()` from its `ON_UPDATE`
   function, under the global variable locks.
7. MySQL Test Run (MTR) tests.

Invariants the code relies on:

- Only the `LOCK_log` holder advances the allocated position and index;
  only the flush thread, or a leader after a serial write, advances the
  flushed position and index; only the sync thread advances the synced
  index.
- A slot is "published" when its `end_pos` is beyond the flushed position;
  slots are cleared on rotation so a position from the previous file is
  never mistaken for a published slot.
- Async mode is entered and left only under `LOCK_log`; entering re-reads
  the file position because a rotation may have written meanwhile.
- Each node keeps its group's `wait_for_sync` choice until the sync thread
  advances past it; only then can a later group reuse the node.
- Each group copied into the buffer holds one prepared XID from flush
  prepare until the whole group has committed, so `wait_for_prep_xids()`
  waits for every such group to commit.
- A serial write starts only when the write queue is empty, at the
  file position, and takes the next queue index; it ends with the
  allocated and the flushed position at the end of the group.
- Ordered groups enter the commit stage in queue index order.

### 4.4 Test Plan

Written with the implementation, which is not part of this design-only
pull request:

- `binlog.binlog_parallel_flush_basic`: both wait modes (FR-1, FR-2).
- `binlog.binlog_parallel_flush_buffer_size`: the threads and the buffer
  exist; a new `binlog_buffer_size` replaces the buffer after its groups
  are written; a concurrent `SET` ends with the variable equal to the
  buffer in use; a failed allocation is refused and keeps the current
  buffer; a transaction larger than the buffer keeps the binary log
  open (FR-1).
- `binlog.binlog_parallel_flush_status_position`: `SHOW BINARY LOG STATUS`
  and `SHOW BINARY LOGS` wait for a group being written and show the end
  of the file (FR-2).
- `binlog.binlog_parallel_flush_group`: grouping and followers (FR-2).
- `binlog.binlog_parallel_flush_next_event_pos`: with the flush thread
  held, a group copied behind an unwritten one records the end of its
  own transaction as `binlog_next_event_pos`, not the file position
  (FR-2).
- `binlog.binlog_parallel_flush_tagged_gtid`: groups of tagged GTIDs
  whose GNO and sequence numbers cross the widths 63/64 and 8191/8192,
  mixed with untagged and assigned GTIDs; every event is readable with
  `mysqlbinlog` and `SHOW BINLOG EVENTS` (FR-2).
- `binlog.binlog_parallel_flush_order_commits`: within a continuous
  ordered epoch, a later synced group is not visible before the earlier
  group commits; with `binlog_order_commits=OFF`, it does not wait. A new
  ordered epoch does not wait for an earlier unordered group. The test
  also covers direct-write groups before and after an ordered group (FR-2).
- `binlog.binlog_parallel_flush_direct_write`: a group larger than the
  buffer follows a group held in the buffer, waits for the sync thread
  with `sync_binlog=1`, and with `IGNORE_ERROR` a failed write leaves
  nothing of it in the closed binary log (FR-1, FR-2).
- `binlog.binlog_parallel_flush_both_caches`: a statement with data in
  both caches, a MyISAM `INSERT` and a mixed transaction get the events
  and logical timestamps of the removed flush stage (FR-1, FR-2).
- `binlog.binlog_parallel_flush_large_trx` (big test): a transaction
  larger than 4 GiB is written serially (FR-1).
- `binlog.binlog_parallel_flush_writeset_order`: a group that formats
  its events before an earlier group still gets dependencies in binlog
  order after both reset the writeset history (FR-2).
- `binlog.binlog_parallel_flush_rotate_wait`: rotation waits for the
  followers' commit (FR-2).
- `binlog.binlog_parallel_flush_sync_switch`: `sync_binlog` changed
  between 1 and 0 while groups are in flight (FR-2).
- `binlog.binlog_parallel_flush_write_error`: with `IGNORE_ERROR`, a
  write error and a sync error while `FLUSH BINARY LOGS` drains the
  queue under `LOCK_log`: the transactions commit, the binary log is
  closed and keeps only the complete groups; with `ABORT_SERVER` the
  server stops (FR-2).
- `binlog.binlog_parallel_flush_xa`: XA transactions (FR-2).
- `rpl.rpl_binlog_parallel_flush_dynamic`: `binlog_buffer_size`,
  `sync_binlog` and `binlog_order_commits` changed under load on a
  replicating source, with large transactions (FR-2).
- `rpl.rpl_binlog_parallel_flush_semisync`: semisynchronous replication
  (FR-2).
- `rpl.rpl_binlog_parallel_flush_end_pos`: with `sync_binlog=1` the
  replica receives events only after the sync (FR-2).
- `rpl.rpl_binlog_parallel_flush_commit_order`: with
  `replica_preserve_commit_order=ON` the replica's binary log keeps the
  source's order, also when an earlier group is written serially
  (FR-2).
- `rpl_gtid.rpl_mts_spco_nobinlog_parallel_flush` and
  `rpl_gtid.rpl_mts_replica_preserve_commit_order_with_binlog`: a local
  transaction commits while a commit order leader holds its stage; with
  `binlog_order_commits=ON` it waits for `LOCK_commit` (FR-2).
- Existing binary log group commit tests that tested the sync delay are
  removed; `binlog_error_action` loses the two cases of a group closing
  the binary log without `LOCK_log`, which no longer exists.

To add before merge. Most items run the same workload on a server
without the patch and with it and compare the results; each cites what
it covers.

- Sync delay: nonzero `binlog_group_commit_sync_delay` and
  `binlog_group_commit_sync_no_delay_count` are accepted with a
  deprecation warning and delay no commit (FR-2).
- Content: same events in the same order, same positions, checksums,
  GTIDs and dependency information, compared with `mysqlbinlog`, for every
  combination of checksum, encryption, transaction compression and
  dependency tracking settings (FR-2).
- Durability and crash recovery: crash before a group is published,
  after publish but before sync, and after sync but before engine commit,
  for every
  combination of `sync_binlog` in {0,1,2} and
  `innodb_flush_log_at_trx_commit` in {0,1,2}. After restart, the binary
  log and the engine MUST agree exactly as without the patch; with both
  set to 1, no transaction whose COMMIT returned success is lost (FR-2).
- Reading while writing: dump threads and `mysqlbinlog` read the active
  file under concurrent commits and buffer wrap-around (minimal
  `binlog_buffer_size`, many large transactions); everything before the
  end position is complete and has no gaps (FR-2).
- Group Replication: the full `group_replication` suite, and
  single-primary and multi-primary groups under concurrent writes, with
  `binlog_order_commits` ON and OFF; the same result as without the
  patch (FR-2).
- Consumers: single-threaded and multi-threaded replicas with writeset
  dependency tracking, GTID ownership with many UUIDs, semisynchronous
  source with `AFTER_SYNC` and `AFTER_COMMIT` (FR-2).
- Commit order: clone under load; the same result as without the patch
  (FR-2).
- Mixed groups: non-transactional tables, data in both caches,
  incidents and transactions larger than the buffer in one group with
  other transactions; the same result as without the patch (FR-1,
  FR-2).
- Administration: rotation at `max_binlog_size`, `FLUSH BINARY LOGS`,
  `PURGE BINARY LOGS`, `RESET BINARY LOGS AND GTIDS`,
  `SHOW BINARY LOG STATUS` and `SHOW BINLOG EVENTS` under concurrent
  commits (FR-2).
- Shutdown: clean shutdown with queued groups loses no committed
  transaction; start-up without `--log-bin` (FR-2).
- `sync_binlog` changes: switch between 0 and 1 repeatedly under load
  with a semisync `AFTER_SYNC` replica; no commit stalls for
  `sync_binlog_interval` (FR-2).
- `sync_binlog` greater than 1: with `sync_binlog=2` and the sync held,
  commits continue, and a sync starts after two groups and after
  `sync_binlog_interval`; with `sync_binlog=0` a sync starts after
  `sync_binlog_interval`; with each `fsync` delayed longer than the
  interval, the next sync starts within `sync_binlog_interval` after the
  delayed one completes (FR-2).
- Observability: verify `binlog_total_write_groups` counts buffered and
  direct-write groups, and `binlog_direct_write_groups` counts only the
  latter, once per group regardless of group size. Verify concurrent updates
  and that a failure after path selection does not undo the count.
- Sync-delay evaluation: compare batching, throughput and commit tail
  latency at `sync_binlog=1` with an equivalent configurable delay in a
  controlled experiment; report the workload and settings.
- Variables: `sys_vars` tests for the two new variables.
- Regression: full `binlog`, `rpl`, `rpl_gtid`, `innodb`, `sys_vars` suites
  with `binlog_order_commits` ON and OFF (FR-2).
- Resources: buffer memory visible in Performance Schema; no CPU on an
  idle server.
- Performance: sysbench `oltp_write_only` / `oltp_update_non_index`, 8 to
  512 threads, without and with the patch, `sync_binlog` 1 and 0,
  `binlog_order_commits=OFF`; results to issue #832 (NFR-1).
- Performance where groups gain less: the same sysbench runs with
  `binlog_order_commits=ON`, and with transactions larger than
  `binlog_buffer_size` alone and mixed with small ones; with the patch
  MUST NOT be slower (NFR-2).

Deferred: other background-thread activity counters; long-running crash
injection stress in release QA.

## References

- Primary GitHub Issue: mysql/mysql-server#832
- Related GitHub Issues: mysql/mysql-server#833,
  mysql/mysql-community#114, mysql/mysql-community#126
- Design review PR: to be added when the pull request is opened
- Implementation PRs: the same pull request
- Related WorkLogs and designs: none
