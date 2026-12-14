/* Copyright (c) 2025, 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is designed to work with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have either included with
   the program or referenced in the documentation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#ifndef BINLOG_PARALLEL_FLUSH_INCLUDED
#define BINLOG_PARALLEL_FLUSH_INCLUDED

#include <my_systime.h>
#include <atomic>
#include <limits>
#include <vector>
#include "map_helpers.h"
#include "my_inttypes.h"
#include "mysql/binlog/event/control_events.h"
#include "mysql/components/services/bits/mysql_mutex_bits.h"
#include "rpl_commit_stage_manager.h"
#include "sql/basic_ostream.h"
#include "sql/binlog.h"
#include "sql/log_event.h"
#include "sql/set_var.h"
#include "sql/sql_class.h"
#include "sql/xa.h"

class Binlog_event_writer;

/**
  Prepare a flush group in binlog order while LOCK_log is held.

  This assigns GTIDs and logical timestamps, converts deferred incidents into
  incident events, and computes the exact encoded length. Both buffered and
  direct-file writes consume this prepared state.

  @param group                       Flush group leader
  @param immediate_commit_timestamp  Final immediate commit timestamp
  @param[out] length                 Total encoded length in bytes
  @param[out] force_rotate           Whether the group requires rotation
  @retval false Success
  @retval true  Preparation failed
*/
bool binlog_parallel_flush_prepare(THD *group,
                                   ulonglong immediate_commit_timestamp,
                                   my_off_t *length, bool *force_rotate);
/**
  Write the session's finalized caches and reset them.

  @param thd                         Session owning the caches
  @param event_writer                Destination event writer
  @param immediate_commit_timestamp  Final immediate commit timestamp
  @retval false Success
  @retval true  Writing a cache failed
*/
bool binlog_parallel_flush_cache(THD *thd, Binlog_event_writer *event_writer,
                                 ulonglong immediate_commit_timestamp);
/** Parallel binlog flush implementation associated with MYSQL_BIN_LOG. */
class Binlog_parallel_flush {
 public:
  Binlog_parallel_flush();

  /** Register instrumentation during MYSQL_BIN_LOG::init_pthread_objects(). */
  void init_pthread_objects();
  /**
    Initialize at server startup: allocate binlog_buffer_size bytes and
    create the flush and sync threads, which run until cleanup().

    @retval  false Success
    @retval  true  Error, logged; the server cannot start.
  */
  bool init();
  void cleanup();

  /**
    Reset queue nodes for a newly opened binlog file.

    @return false; resetting the queue cannot fail.
  */
  bool open_binlog_file();

  bool is_inited() const { return m_inited; }

  /**
    Replace the buffer by one of size bytes after the groups in the current
    one are written.

    @param thd The session setting binlog_buffer_size, or nullptr at startup.
    @param size The new buffer size in bytes.

    @retval  false The buffer was replaced successfully.
    @retval  true  Allocation failed or a binlog failure prevented replacement;
                   the current buffer is kept and the error is reported to thd.
  */
  bool set_buffer_size(THD *thd, uint size);

  /**
    Commits the group of the binary log flush queue leader, called with
    LOCK_log held. Every commit that writes the binary log goes through it:
    groups are copied into the buffer and written by the flush thread, or,
    when that is not possible, written by the leader straight into the file
    once every earlier group is written.

    @param[in]   thd                 The leader.

    @retval  false  Succeeds
    @retval  true   Error
  */
  bool commit(THD *thd);

  /**
    Publish a group's enrollment and wake the next group while holding the
    commit-stage queue lock.

    @param index  Enrolled group's queue index
  */
  void commit_stage_enrolled(uint64_t index);

  /**
    Drain outstanding groups and sync the file before leaving asynchronous
    mode. On failure, close the binlog instead. LOCK_log must be held.

    @param thd The calling session, or nullptr during shutdown.
  */
  void switch_to_sync_mode(THD *thd);

  /**
    Wait for outstanding writes and return the end of the flushed prefix.
    LOCK_log must be held. After a failure, only completed writes count.

    @param thd       Calling session, or nullptr
    @param[out] pos  End position of the flushed prefix when returning true

    @retval true   Parallel flush supplied the position.
    @retval false  The regular path owns the binlog file: use its position.
  */
  bool written_position(THD *thd, my_off_t *pos);

  /**
    Wait for the writer threads to finish. LOCK_log must be held and failure
    must have been reported.

    @param thd  Calling session, or nullptr.
  */
  void wait_for_writer_stop(THD *thd);

 private:
  Binlog_parallel_flush &operator=(const Binlog_parallel_flush &) = delete;
  Binlog_parallel_flush(const Binlog_parallel_flush &) = delete;
  Binlog_parallel_flush(Binlog_parallel_flush &&) = delete;

  /**
    Whether init() has completed. The server may abort before init() runs (for
    instance on an invalid option); cleanup() must not tear down objects which
    were never set up.
  */
  bool m_inited = false;

  struct Write_ctx;
  class Buffer_ostream;

  friend bool update_binlog_buffer_size(sys_var *, THD *, enum_var_type);
  friend bool update_sync_binlog_interval(sys_var *, THD *, enum_var_type);
  friend bool update_sync_binlog_period(sys_var *, THD *, enum_var_type);

  /**
    Flush thread entry point.

    @param arg  Owning Binlog_parallel_flush instance
    @return nullptr when the thread exits
  */
  static void *binlog_flush_thread(void *arg);
  /**
    Sync thread entry point.

    @param arg  Owning Binlog_parallel_flush instance
    @return nullptr when the thread exits
  */
  static void *binlog_sync_thread(void *arg);
  /**
    Create the flush and sync threads.

    @retval false Threads were created
    @retval true Thread creation or attribute initialization failed
  */
  bool create_binlog_writer_threads();
  void stop_binlog_writer_threads();
  /** Writer synchronization objects have been initialized. */
  bool m_writer_inited = {false};

  bool m_async_mode = {false};

  /*
    The buffer and its size change only under LOCK_log while the queue is
    drained, see set_buffer_size(). A leader uses them after it took LOCK_log
    and the flush thread after it saw a node published by such a leader.
  */
  uchar *m_buffer = {nullptr};
  uint m_buffer_size = 0;
  /** End position of the last flushed group in the current file. */
  std::atomic_uint64_t m_flushed_pos = {1};
  /** End of the binlog range reserved for groups in the current file. */
  uint64_t m_reserved_pos = 0;

  struct Write_state {
    std::atomic<my_off_t> end_pos;
    THD *leader;
    bool wait_for_sync;
  };
  static const int QUEUE_NODE_COUNT = 5120;
  Write_state m_write_queue_nodes[QUEUE_NODE_COUNT];
  std::atomic_uint64_t m_flushed_index = {0};
  std::atomic_uint64_t m_assigned_index = {0};

  /** Mutex for protecting operations related to flush thread. */
  mysql_mutex_t m_flush_mutex;
  mysql_cond_t m_flush_cond;
  mysql_cond_t m_flushed_cond;
  bool m_need_flushed_signal = {false};

  /** Set by publishers, cleared by the flush thread; m_flush_mutex. */
  bool m_flush_pending = false;

  /** Groups assigned since the last sync_binlog threshold; LOCK_log. */
  uint64_t m_sync_counter = 0;

  /** Protects sync-thread notification and drain state. */
  mysql_mutex_t m_sync_mutex;
  mysql_cond_t m_sync_cond;
  mysql_cond_t m_synced_cond;
  /** Waiters set this under m_sync_mutex; writers use it to wake sync. */
  std::atomic_bool m_need_synced_signal{false};
  /** Set by wakers of the sync thread, cleared by it; m_sync_mutex. */
  bool m_sync_pending = false;

  std::atomic_uint64_t m_synced_index = {0};
  static constexpr uint64_t NO_FAILURE = std::numeric_limits<uint64_t>::max();
  /** First queue index that cannot complete after a failure. */
  std::atomic_uint64_t m_failure_index = {NO_FAILURE};
  /** Flush and sync threads running; m_flush_mutex. */
  std::atomic_int m_running_threads = {0};

  /** Highest enrolled ordered group; writes hold the commit-stage queue lock.
   */
  std::atomic_uint64_t m_enrolled_index = {0};
  /** Whether the last allocated group was ordered; protected by LOCK_log. */
  bool m_ordered_epoch = false;

  struct Leader_cond {
    mysql_mutex_t mutex;
    mysql_cond_t cond;
  };
  static const int LEADER_COND_COUNT = 64;
  Leader_cond m_leader_conds[LEADER_COND_COUNT];

  /**
    Initialize writer synchronization objects.

    @return false; initialization cannot fail
  */
  bool init_writer();
  void cleanup_writer();
  /**
    Allocate a buffer for parallel flush.

    @param size  Buffer size in bytes
    @param[out] buffer  Allocated buffer, or nullptr on failure
    @retval false Allocation succeeded
    @retval true Allocation failed
  */
  static bool allocate_buffer_memory(uint size, uchar **buffer);
  void reset_queue();
  /**
    Wait for all allocated groups to be synced.

    @param thd  Calling session, or nullptr
  */
  void wait_for_sync_queue_empty(THD *thd);
  /**
    Wait until the group can use its queue node.

    @param thd  Group leader
    @param ctx  Group write context
    @retval false Queue node is available
    @retval true Group belongs to the failed suffix
  */
  bool wait_for_queue_node_available(THD *thd, const Write_ctx &ctx);
  /**
    Wait until the reserved buffer range is available or invalid.

    @param thd  Group leader
    @param ctx  Group write context
    @retval false Buffer range is available
    @retval true Group belongs to the failed suffix and the range is unavailable
  */
  bool wait_for_buffer_available(THD *thd, const Write_ctx &ctx);
  /**
    Wait for previous groups to be written.

    @param thd  Group leader
    @param queue_index  Current group index
    @retval false Previous groups were written
    @retval true A write or sync failure occurred
  */
  bool wait_for_previous_writes(THD *thd, uint64_t queue_index);
  /**
    Wait for the previous ordered group to enroll.

    @param thd  Group leader
    @param ctx  Group write context
  */
  void wait_for_previous_enrolled(THD *thd, const Write_ctx &ctx);
  /**
    Wait for the group to be synced or for sync to stop.

    @param thd  Group leader
    @param ctx  Group write context
    @retval false Group was synced without failure
    @retval true Group was invalidated or was not synced
  */
  [[nodiscard]] bool wait_for_synced(THD *thd, const Write_ctx &ctx);
  /**
    Wait for the group to be flushed or invalidated.

    @param thd  Group leader
    @param ctx  Group write context
    @retval false Group was flushed without failure
    @retval true Group was invalidated or was not flushed
  */
  [[nodiscard]] bool wait_for_flushed(THD *thd, const Write_ctx &ctx);
  /**
    Wait for flush progress or a failure.

    @param thd                 Calling session, or nullptr
    @param stage               Instrumented wait stage
    @param predict             Predicate that ends the wait
    @param wait_after_failure  Continue waiting after a failure
  */
  template <class Predict>
  void wait_for_flush(THD *thd, PSI_stage_info &stage, const Predict &predict,
                      bool wait_after_failure = false);
  /** @return Buffer size in bytes; LOCK_log must be held. */
  uint buffer_size() const;
  /**
    Reserve a file range and queue index under LOCK_log.

    @param[out] ctx  Group write context
    @param length    Number of bytes to reserve
  */
  void reserve_pos(Write_ctx *ctx, my_off_t length);
  /**
    Copy bytes to the circular binlog buffer.

    @param start_pos  Starting binlog position
    @param data  Bytes to copy
    @param length  Number of bytes
    @return false; the copy cannot fail
  */
  bool write_to_buffer(my_off_t start_pos, const unsigned char *data,
                       my_off_t length);
  /**
    Publish a buffered group to the flush thread.

    @param leader  Group leader
    @param ctx  Group write context
  */
  void publish_buffered_group(THD *leader, const Write_ctx &ctx);
  /**
    Publish a group written directly to the binary log.

    @param leader  Group leader
    @param ctx  Group write context
  */
  void publish_direct_group(THD *leader, const Write_ctx &ctx);
  /**
    Write available buffered groups to the binary log.

    @retval false No write error
    @retval true A write or after-flush hook failed
  */
  bool flush();
  /**
    Synchronize flushed groups to storage.

    @retval false No sync error
    @retval true Synchronization failed
  */
  bool sync();
  /**
    Run the background flush loop.

    @param terminate  Shutdown flag, observed by reference
  */
  void run_flush(THD *, const bool &terminate);
  /**
    Run the background sync loop.

    @param terminate  Shutdown flag, observed by reference
  */
  void run_sync(const bool &terminate);
  void wake_flush_thread();
  void wake_sync_thread();
  /** @return Whether a parallel flush write or sync failure was published. */
  bool has_failure() const;
  /**
    Check whether a group is in the invalid suffix.

    @param ctx  Group write context
    @return true if the group is in the invalid suffix
  */
  bool is_in_failure(const Write_ctx &ctx) const;
  /**
    Report and publish a binary log failure.

    @param thd     Session whose write error should be cleared, or nullptr
    @param reason  Failure message, or nullptr to derive it from thd
  */
  void report_failure(THD *thd, const char *reason);
  /**
    Close the binary log for the rest of the server's life after a write or
    sync error with binlog_error_action=IGNORE_ERROR.

    @param thd            Calling session, or nullptr.
    @param need_lock_log  Whether to acquire LOCK_log; otherwise it is held.
  */
  void close_binlog_on_error(THD *thd, bool need_lock_log);
  /** @return Whether all groups preceding the failure have been flushed. */
  bool flushed_all_before_failure() const;
  void thread_started();
  void wake_all_leaders();
  /**
    Find the condition shard for a group.

    @param index  Group queue index
    @return Condition shard for the index
  */
  Leader_cond &leader_cond_shard(uint64_t index);
  /**
    Wake leaders in an inclusive index range.

    @param first  First queue index
    @param last  Last queue index
  */
  void wake_leaders(uint64_t first, uint64_t last);
  void leave_writer();
  /** @return Whether every allocated group has been flushed. */
  bool write_queue_empty();
  /** @return Whether every allocated group has been synced. */
  bool sync_queue_empty();
  /**
    Find the queue node for an index.

    @param index  Group queue index
    @return Node associated with the index
  */
  Write_state *queue_node(uint64_t index);

  /**
    Prepare caches and reserve the group's binlog range under LOCK_log.

    @param thd      Group leader
    @param[out] ctx Prepared group and reservation
    @retval false Success
    @retval true  Preparation failed
  */
  bool flush_prepare(THD *thd, Write_ctx &ctx);

  /**
    With LOCK_log held, wait for earlier writes, then write the group
    directly to the binlog file. The sync thread handles persistence.

    @param[in]   thd           The leader.
    @param[in]   immediate_commit_timestamp  The group's timestamp.
    @param[in,out] ctx         Group allocation; length is updated to actual
    bytes.

    Report write failures without publishing the group. Under IGNORE_ERROR,
    the leader still commits in order when required before handling closure.
  */
  void flush_to_file(THD *thd, ulonglong immediate_commit_timestamp,
                     Write_ctx &ctx);

  /**
    Copy the group into its reserved buffer range and publish it for flushing.

    @param thd                         Group leader
    @param immediate_commit_timestamp  Group's commit timestamp
    @param[in,out] write_ctx           Reservation and failure state
  */
  void flush_to_buffer(THD *thd, ulonglong immediate_commit_timestamp,
                       Write_ctx &write_ctx);

  /**
    Release LOCK_log and commit the group without writing the binlog.

    @param thd  Group leader
    @retval false Commit succeeded
    @retval true  Commit failed
  */
  bool commit_without_binlog(THD *thd);

  /**
    Commit and release an ordered group.

    @param thd  Group leader
    @param ctx  Group's write context
  */
  void commit_in_order(THD *thd, const Write_ctx &ctx);

  /**
    Commit and release an unordered group in condition-index slices.

    @param thd  Group leader
  */
  void commit_unordered(THD *thd);

  /**
    Rotate the binary log after a group commit when required.

    @param thd  Group leader
    @param force_rotate  Whether rotation was explicitly requested
  */
  void rotate(THD *thd, bool force_rotate);
};

extern Binlog_parallel_flush binlog_parallel_flush;
/* Option globals of the parallel binlog flush feature. */
extern uint opt_sync_binlog_interval;
extern uint opt_binlog_buffer_size;
/** Smallest and default binlog_buffer_size. */
static constexpr uint BINLOG_BUFFER_MIN_SIZE = 1024 * 1024;

/* Sys var pre-update callback for binlog_buffer_size. */
bool update_binlog_buffer_size(sys_var *, THD *thd, enum_var_type);

/* Sys var update callback for opt_sync_binlog_interval. */
bool update_sync_binlog_interval(sys_var *, THD *, enum_var_type);

/* Sys var update callback for sync_binlog. */
bool update_sync_binlog_period(sys_var *, THD *, enum_var_type);

#endif  // BINLOG_PARALLEL_FLUSH_INCLUDED
