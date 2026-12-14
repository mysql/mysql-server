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

#include "sql/binlog_parallel_flush.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <thread>

#include "my_sys.h"                                  // my_micro_time, my_mkdir
#include "mysql/components/services/log_builtins.h"  // LogErr
#include "mysql/my_loglevel.h"
#include "sql/binlog/binlog_ofile.h"
#include "sql/binlog/services/iterator/file_storage.h"
#include "sql/binlog/thd_backup_and_restore.h"
#include "sql/mysqld.h"
#include "sql/binlog_event_writer.h"
#include "sql/binlog_reader.h"
#include "sql/debug_sync.h"

Binlog_parallel_flush binlog_parallel_flush;
#include <mutex>
#include <sstream>
#include "mutex_lock.h"
#include "my_dbug.h"
#include "my_inttypes.h"
#include "my_thread.h"
#include "mysql/psi/mysql_cond.h"
#include "mysql/psi/mysql_memory.h"
#include "mysql/psi/mysql_mutex.h"
#include "mysqld_error.h"
#include "sql/clone_handler.h"
#include "sql/handler.h"
#include "sql/mysqld_thd_manager.h"
#include "sql/raii/thread_condition_guard.h"
#include "sql/sql_class.h"
#include "sql/sql_thd_internal_api.h"  // create_internal_thd

#include "sql/rpl_gtid.h"     // Gtid_set, gtid_state
#include "sql/rpl_handler.h"  // RUN_HOOK

static constexpr char kFlushStageError[] =
    "An error occurred during flush stage of the commit.";
static constexpr char kSyncStageError[] =
    "An error occurred during sync stage of the commit.";

/*
  atomic<T>::value_type is not define in old versions, so micros
  are used instead of the template functions
*/
#define relax_load(t) t.load(std::memory_order_relaxed)
#define acquire_load(t) t.load(std::memory_order_acquire)
#define relax_store(t, v) t.store(v, std::memory_order_relaxed)

uint opt_sync_binlog_interval = 1000000;
uint opt_binlog_buffer_size = 20 * 1024 * 1024;

static PSI_thread_key key_thread_binlog_flush;
static PSI_thread_key key_thread_binlog_sync;
static PSI_mutex_key key_binlog_flush_mutex;
static PSI_mutex_key key_binlog_leader_mutex;
static PSI_mutex_key key_binlog_sync_mutex;
static PSI_cond_key key_binlog_flush_cond;
static PSI_cond_key key_binlog_flushed_cond;
static PSI_cond_key key_binlog_leader_cond;
static PSI_cond_key key_binlog_sync_cond;
static PSI_cond_key key_binlog_synced_cond;
PSI_memory_key key_memory_binlog_buffer;

static PSI_stage_info stage_waiting_for_binlog_write_queue_empty = {
    0, "Waiting for binlog write queue empty", 0, PSI_DOCUMENT_ME};
static PSI_stage_info stage_waiting_for_binlog_writer_threads_to_stop = {
    0, "Waiting for binlog writer threads to stop", 0, PSI_DOCUMENT_ME};
static PSI_stage_info stage_waiting_for_binlog_write_queue_node_available = {
    0, "Waiting for binlog write queue node available", 0, PSI_DOCUMENT_ME};
static PSI_stage_info stage_waiting_for_binlog_write_buffer_available = {
    0, "Waiting for binlog write buffer available", 0, PSI_DOCUMENT_ME};
static PSI_stage_info stage_waiting_for_binlog_written = {
    0, "Waiting for binlog events to be written into binlog file", 0,
    PSI_DOCUMENT_ME};
static PSI_stage_info stage_waiting_for_binlog_synced = {
    0, "Waiting for binlog events to be synced", 0, PSI_DOCUMENT_ME};
static PSI_stage_info stage_waiting_for_earlier_groups_to_commit = {
    0, "Waiting for earlier binlog groups to commit", 0, PSI_DOCUMENT_ME};

#ifdef HAVE_PSI_INTERFACE
static void binlog_parallel_flush_init_psi_keys() {
  const char *category = "sql";
  int count;

  static PSI_thread_info all_threads[] = {
      {&key_thread_binlog_flush, "binlog_flush_thread", "binlog_flush",
       PSI_FLAG_SINGLETON, 0, PSI_DOCUMENT_ME},
      {&key_thread_binlog_sync, "binlog_sync_thread", "binlog_sync",
       PSI_FLAG_SINGLETON, 0, PSI_DOCUMENT_ME}};
  static PSI_mutex_info all_mutexs[] = {
      {&key_binlog_flush_mutex, "Binlog_parallel_flush::m_flush_mutex",
       PSI_FLAG_SINGLETON, 0, PSI_DOCUMENT_ME},
      {&key_binlog_sync_mutex, "Binlog_parallel_flush::m_sync_mutex",
       PSI_FLAG_SINGLETON, 0, PSI_DOCUMENT_ME},
      {&key_binlog_leader_mutex, "Binlog_parallel_flush::Leader_cond::mutex", 0,
       0, PSI_DOCUMENT_ME}};
  static PSI_cond_info all_conds[] = {
      {&key_binlog_flush_cond, "Binlog_parallel_flush::m_flush_cond",
       PSI_FLAG_SINGLETON, 0, PSI_DOCUMENT_ME},
      {&key_binlog_flushed_cond, "Binlog_parallel_flush::m_flushed_cond",
       PSI_FLAG_SINGLETON, 0, PSI_DOCUMENT_ME},
      {&key_binlog_leader_cond, "Binlog_parallel_flush::Leader_cond::cond", 0,
       0, PSI_DOCUMENT_ME},
      {&key_binlog_sync_cond, "Binlog_parallel_flush::m_sync_cond",
       PSI_FLAG_SINGLETON, 0, PSI_DOCUMENT_ME},
      {&key_binlog_synced_cond, "Binlog_parallel_flush::m_synced_cond",
       PSI_FLAG_SINGLETON, 0, PSI_DOCUMENT_ME}};
  static PSI_stage_info *all_stages[] = {
      &stage_waiting_for_binlog_write_queue_empty,
      &stage_waiting_for_binlog_writer_threads_to_stop,
      &stage_waiting_for_binlog_write_queue_node_available,
      &stage_waiting_for_binlog_write_buffer_available,
      &stage_waiting_for_binlog_written,
      &stage_waiting_for_binlog_synced,
      &stage_waiting_for_earlier_groups_to_commit};
  static PSI_memory_info all_memories[] = {
      {&key_memory_binlog_buffer, "Binlog_parallel_flush::binlog_buffer", 0, 0,
       PSI_DOCUMENT_ME}};
  count = static_cast<int>(array_elements(all_threads));
  mysql_thread_register(category, all_threads, count);

  count = static_cast<int>(array_elements(all_mutexs));
  mysql_mutex_register(category, all_mutexs, count);

  count = static_cast<int>(array_elements(all_conds));
  mysql_cond_register(category, all_conds, count);

  count = static_cast<int>(array_elements(all_stages));
  mysql_stage_register(category, all_stages, count);

  count = static_cast<int>(array_elements(all_memories));
  mysql_memory_register(category, all_memories, count);
}
#endif

/**
  It provides a mechanism to write binlog events of transactions to binlog file
  and sync binlog file in separate threads.
  - Flush thread for flushing binlog events from binlog file buffer to file
  - Sync thread for persisting the binlog file to storage.
*/
/** File name form required by the binlog storage hooks. */
static const char *current_binlog_file_name() {
  char *file_name = mysql_bin_log.get_log_fname();

  return file_name + dirname_length(file_name);
}

#ifndef NDEBUG
/** Whether a debug injection makes the reserved group length unreliable. */
static bool debug_point_requires_serial() {
  return DBUG_EVALUATE_IF("simulate_error_during_flush_cache_to_file", true,
                          false) ||
         DBUG_EVALUATE_IF("simulate_ostream_write_failure", true, false) ||
         DBUG_EVALUATE_IF("simulate_write_trans_without_gtid", true, false) ||
         DBUG_EVALUATE_IF("add_unknown_ignorable_fields_to_gtid_log_event",
                          true, false) ||
         DBUG_EVALUATE_IF("set_query_log_event_size_to_5", true, false) ||
         DBUG_EVALUATE_IF("do_not_write_xid", true, false) ||
         DBUG_EVALUATE_IF("do_not_write_rpl_timestamps", true, false);
}
#endif

struct Binlog_parallel_flush::Write_ctx {
  my_off_t start_pos = 0;
  // Reserved length, replaced with the actual length on a direct write.
  my_off_t length = 0;
  uint64_t queue_index = 0;
  ulonglong immediate_commit_ts = 0;
  bool direct_write = false;
  bool force_rotate = false;
  bool ordered = false;
  bool first_ordered_group = false;
  bool wait_for_sync = false;

  my_off_t end_pos() const { return start_pos + length; }
};

class Binlog_parallel_flush::Buffer_ostream : public virtual Basic_ostream {
 public:
  Buffer_ostream(Binlog_parallel_flush &writer, const Write_ctx &ctx)
      : m_ctx(ctx), m_writer(writer) {}

  bool write(const unsigned char *buffer, my_off_t length) override {
    if (unlikely(length > m_ctx.length - m_bytes_written)) {
      char reason[192];
      snprintf(reason, sizeof(reason),
               "Buffered binlog copy exceeds its reserved length: %llu bytes "
               "already copied, %llu bytes requested, %llu bytes reserved",
               static_cast<unsigned long long>(m_bytes_written),
               static_cast<unsigned long long>(length),
               static_cast<unsigned long long>(m_ctx.length));
      LogErr(ERROR_LEVEL, ER_BINLOG_LOGGING_NOT_POSSIBLE, reason);
      std::abort();
    }

    if (m_writer.write_to_buffer(m_ctx.start_pos + m_bytes_written, buffer,
                                 length))
      return true;

    m_bytes_written += length;

    return false;
  }

  /** Binary log position right after the bytes written so far. */
  my_off_t position() const { return m_ctx.start_pos + m_bytes_written; }

 private:
  const Write_ctx &m_ctx;
  Binlog_parallel_flush &m_writer;
  my_off_t m_bytes_written = 0;
};

/** Size of the buffer; LOCK_log. */
inline uint Binlog_parallel_flush::buffer_size() const { return m_buffer_size; }

/**
  Whether a write or sync of the binary log failed with
  binlog_error_action=IGNORE_ERROR. It is never cleared: the binary log is
  closed for the rest of the server's life, as the regular flush stage does.
*/
inline bool Binlog_parallel_flush::has_failure() const {
  return acquire_load(m_failure_index) != NO_FAILURE;
}

/** Whether this group is in the invalid suffix after the first failure. */
inline bool Binlog_parallel_flush::is_in_failure(const Write_ctx &ctx) const {
  return ctx.queue_index >= acquire_load(m_failure_index);
}

/** Condition shard for a queue index. */
inline Binlog_parallel_flush::Leader_cond &
Binlog_parallel_flush::leader_cond_shard(uint64_t index) {
  return m_leader_conds[index % LEADER_COND_COUNT];
}

inline bool Binlog_parallel_flush::write_queue_empty() {
  return relax_load(m_flushed_index) == relax_load(m_assigned_index);
}

inline bool Binlog_parallel_flush::sync_queue_empty() {
  return relax_load(m_synced_index) == relax_load(m_assigned_index);
}

inline Binlog_parallel_flush::Write_state *Binlog_parallel_flush::queue_node(
    uint64_t index) {
  return &m_write_queue_nodes[index % QUEUE_NODE_COUNT];
}

bool Binlog_parallel_flush::init_writer() {
  mysql_mutex_init(key_binlog_flush_mutex, &m_flush_mutex, MY_MUTEX_INIT_FAST);
  mysql_cond_init(key_binlog_flush_cond, &m_flush_cond);
  mysql_cond_init(key_binlog_flushed_cond, &m_flushed_cond);

  mysql_mutex_init(key_binlog_sync_mutex, &m_sync_mutex, MY_MUTEX_INIT_FAST);
  mysql_cond_init(key_binlog_sync_cond, &m_sync_cond);
  mysql_cond_init(key_binlog_synced_cond, &m_synced_cond);

  for (auto &leader_cond : m_leader_conds) {
    mysql_mutex_init(key_binlog_leader_mutex, &leader_cond.mutex,
                     MY_MUTEX_INIT_FAST);
    mysql_cond_init(key_binlog_leader_cond, &leader_cond.cond);
  }

  reset_queue();

  m_writer_inited = true;

  return false;
}

void Binlog_parallel_flush::cleanup_writer() {
  if (m_writer_inited) {
    my_free(m_buffer);
    m_buffer = nullptr;
    m_buffer_size = 0;

    mysql_mutex_destroy(&m_flush_mutex);
    mysql_cond_destroy(&m_flush_cond);
    mysql_cond_destroy(&m_flushed_cond);

    mysql_mutex_destroy(&m_sync_mutex);
    mysql_cond_destroy(&m_sync_cond);
    mysql_cond_destroy(&m_synced_cond);

    for (auto &leader_cond : m_leader_conds) {
      mysql_mutex_destroy(&leader_cond.mutex);
      mysql_cond_destroy(&leader_cond.cond);
    }
  }
}

/**
  Allocate a buffer of size bytes for set_buffer_size(). It is called
  without LOCK_log.
*/
bool Binlog_parallel_flush::allocate_buffer_memory(uint size, uchar **buffer) {
  *buffer = nullptr;

  if (DBUG_EVALUATE_IF("binlog_parallel_flush_buffer_oom", true, false))
    return true;

  *buffer =
      static_cast<uchar *>(my_malloc(key_memory_binlog_buffer, size, MYF(0)));

  return *buffer == nullptr;
}

/**
  Initialize queue nodes to an unavailable end position. It is called after
  the binary log is rotated too, when positions start again in a new file.
*/
void Binlog_parallel_flush::reset_queue() {
  for (auto &node : m_write_queue_nodes) {
    node.end_pos = 1;
    node.leader = nullptr;
  }
}

/**
  Wait on m_flushed_cond until predict() holds, or until a failure unless
  wait_after_failure: the progress waited for never comes then.
*/
template <class Predict>
void Binlog_parallel_flush::wait_for_flush(THD *thd, PSI_stage_info &stage,
                                           const Predict &predict,
                                           bool wait_after_failure) {
  auto done = [&] {
    return predict() || (!wait_after_failure && has_failure());
  };

  if (likely(done())) return;

  NAMED_THD_COND_GUARD(guard, thd, &m_flushed_cond, &m_flush_mutex, &stage);

  while (!done()) {
    m_need_flushed_signal = true;
    mysql_cond_wait(&m_flushed_cond, &m_flush_mutex);
  }
}

/** Wait until everything assigned to the old file has been synced. */
void Binlog_parallel_flush::wait_for_sync_queue_empty(THD *thd) {
  NAMED_THD_COND_GUARD(guard, thd, &m_synced_cond, &m_sync_mutex,
                       &stage_waiting_for_binlog_write_queue_empty);

  while (!sync_queue_empty() && !has_failure()) {
    // Request a sync even if the group count is below sync_binlog.
    m_need_synced_signal = true;
    m_sync_pending = true;
    mysql_cond_signal(&m_sync_cond);
    mysql_cond_wait(&m_synced_cond, &m_sync_mutex);
  }
}

bool Binlog_parallel_flush::wait_for_queue_node_available(
    THD *thd, const Write_ctx &ctx) {
  const uint64_t index = ctx.queue_index;

  if (index - acquire_load(m_synced_index) < QUEUE_NODE_COUNT) {
    assert(index > relax_load(m_flushed_index));
    return false;
  }

  NAMED_THD_COND_GUARD(guard, thd, &m_synced_cond, &m_sync_mutex,
                       &stage_waiting_for_binlog_write_queue_node_available);

  while (!is_in_failure(ctx) &&
         index - acquire_load(m_synced_index) >= QUEUE_NODE_COUNT) {
    m_need_synced_signal = true;
    m_sync_pending = true;
    mysql_cond_signal(&m_sync_cond);
    mysql_cond_wait(&m_synced_cond, &m_sync_mutex);
  }

  return is_in_failure(ctx);
}

bool Binlog_parallel_flush::wait_for_buffer_available(THD *thd,
                                                      const Write_ctx &ctx) {
  /*
    Acquire pairs with the flush thread's store of m_flushed_pos after its
    write() returned, so the range is not overwritten while being written.
  */
  auto available = [&] {
    return acquire_load(m_flushed_pos) + m_buffer_size >=
           ctx.start_pos + ctx.length;
  };
  wait_for_flush(
      thd, stage_waiting_for_binlog_write_buffer_available,
      [&] { return available() || is_in_failure(ctx); }, true);
  return !available();
}

/**
  Before a leader writes its group straight into the file, under LOCK_log:
  wait until every group before its allocated queue index is written. The
  sync is not waited for.

  @retval true  A write or sync failed; the caller commits without binlog.
*/
bool Binlog_parallel_flush::wait_for_previous_writes(THD *thd,
                                                     uint64_t queue_index) {
  wait_for_flush(thd, stage_waiting_for_binlog_write_queue_empty, [&] {
    return acquire_load(m_flushed_index) + 1 >= queue_index;
  });

  return has_failure();
}

/** Wait until the preceding ordered group has enrolled in the commit stage. */
void Binlog_parallel_flush::wait_for_previous_enrolled(THD *thd,
                                                       const Write_ctx &ctx) {
  assert(ctx.ordered);

  // The preceding index belongs to an unordered or earlier ordered epoch.
  if (ctx.first_ordered_group) return;

  const uint64_t previous = ctx.queue_index - 1;

  if (previous <= acquire_load(m_enrolled_index)) return;

  Leader_cond &leader_cond = leader_cond_shard(ctx.queue_index);

  NAMED_THD_COND_GUARD(guard, thd, &leader_cond.cond, &leader_cond.mutex,
                       &stage_waiting_for_earlier_groups_to_commit);

  while (previous > m_enrolled_index.load(std::memory_order_seq_cst))
    mysql_cond_wait(&leader_cond.cond, &leader_cond.mutex);
}

/** Return false if this group was synced, true otherwise. */
bool Binlog_parallel_flush::wait_for_synced(THD *thd, const Write_ctx &ctx) {
  Leader_cond &leader_cond = leader_cond_shard(ctx.queue_index);

  NAMED_THD_COND_GUARD(guard, thd, &leader_cond.cond, &leader_cond.mutex,
                       &stage_waiting_for_binlog_synced);

  while (ctx.queue_index > m_synced_index.load(std::memory_order_seq_cst)) {
    if (unlikely(ctx.queue_index >= acquire_load(m_failure_index))) return true;

    mysql_cond_wait(&leader_cond.cond, &leader_cond.mutex);
  }

  return ctx.queue_index >= acquire_load(m_failure_index);
}

/** Return true if the group was not flushed or was invalidated. */
bool Binlog_parallel_flush::wait_for_flushed(THD *thd, const Write_ctx &ctx) {
  if (ctx.queue_index <= acquire_load(m_flushed_index))
    return ctx.queue_index >= acquire_load(m_failure_index);

  Leader_cond &leader_cond = leader_cond_shard(ctx.queue_index);

  NAMED_THD_COND_GUARD(guard, thd, &leader_cond.cond, &leader_cond.mutex,
                       &stage_waiting_for_binlog_written);

  while (ctx.queue_index > m_flushed_index.load(std::memory_order_seq_cst)) {
    if (unlikely(ctx.queue_index >= acquire_load(m_failure_index))) return true;

    mysql_cond_wait(&leader_cond.cond, &leader_cond.mutex);
  }

  return ctx.queue_index >= acquire_load(m_failure_index);
}

/** The commit-stage queue lock serializes updates. */
void Binlog_parallel_flush::commit_stage_enrolled(uint64_t index) {
  // A group from an older epoch can enroll after a newer group.
  if (index > m_enrolled_index.load(std::memory_order_relaxed))
    m_enrolled_index.store(index, std::memory_order_seq_cst);

  wake_leaders(index + 1, index + 1);
}

/**
  Assign a binlog position range and a write-queue node to a group.

  @param[out] ctx            Allocated write context.
  @param[in]  length         Number of bytes reserved in the binlog file.
*/
void Binlog_parallel_flush::reserve_pos(Write_ctx *ctx, my_off_t length) {
  DBUG_EXECUTE_IF("reserve_pos_shorter", { --length; });
  DBUG_EXECUTE_IF("reserve_pos_longer", { ++length; });

  /*
    When switching from sync mode to async mode, m_flushed_pos and
    m_reserved_pos are invalid, they should be updated here.
  */
  if (unlikely(!m_async_mode)) {
    MUTEX_LOCK(guard, &mysql_bin_log.LOCK_sync);

    m_reserved_pos = mysql_bin_log.get_binlog_file()->position();
    relax_store(m_flushed_pos, m_reserved_pos);
    m_async_mode = true;
  }

  ctx->start_pos = m_reserved_pos;
  ctx->length = length;
  ctx->queue_index =
      m_assigned_index.fetch_add(1, std::memory_order_relaxed) + 1;
  m_reserved_pos += length;
}

/**
  Writes data into binlog file buffer.
*/
bool Binlog_parallel_flush::write_to_buffer(my_off_t start_pos,
                                            const unsigned char *data,
                                            my_off_t length) {
  assert(length <= m_buffer_size);
  assert(start_pos >= relax_load(m_flushed_pos));

  const size_t buffer_offset = start_pos % m_buffer_size;
  const size_t write_length = length;

  if (write_length <= m_buffer_size - buffer_offset) {
    memcpy(m_buffer + buffer_offset, data, write_length);
  } else {
    const size_t first_part_length = m_buffer_size - buffer_offset;

    memcpy(m_buffer + buffer_offset, data, first_part_length);
    memcpy(m_buffer, data + first_part_length,
           write_length - first_part_length);
  }

  return false;
}

/**
  Tells flush thread that its buffer is ready for writing into binlog file.
*/
void Binlog_parallel_flush::publish_buffered_group(THD *leader,
                                                   const Write_ctx &ctx) {
  Write_state *node = queue_node(ctx.queue_index);

  if (unlikely(wait_for_queue_node_available(leader, ctx))) return;

  node->leader = leader;
  node->wait_for_sync = ctx.wait_for_sync;
  /*
    Release: the flush thread may see end_pos before this thread takes the
    mutex, and must then also see the bytes and leader published above.
  */
  node->end_pos.store(ctx.start_pos + ctx.length, std::memory_order_release);

  mysql_mutex_lock(&m_flush_mutex);
  m_flush_pending = true;
  mysql_cond_signal(&m_flush_cond);
  mysql_mutex_unlock(&m_flush_mutex);
}

/**
  The leader wrote its group straight into the file, up to end_pos;
  LOCK_log. Mark it written, as flush() does for the groups in the buffer.
*/
void Binlog_parallel_flush::publish_direct_group(THD *leader,
                                                 const Write_ctx &ctx) {
  if (unlikely(wait_for_queue_node_available(leader, ctx))) return;

  const my_off_t end_pos = ctx.end_pos();

  queue_node(ctx.queue_index)->wait_for_sync = ctx.wait_for_sync;
  // The actual length of a direct write may differ from the reserved length.
  m_reserved_pos = end_pos;

  if (!ctx.wait_for_sync) mysql_bin_log.update_binlog_end_pos(end_pos);

  m_flushed_pos.store(end_pos, std::memory_order_seq_cst);
  m_flushed_index.store(ctx.queue_index, std::memory_order_seq_cst);
  if (ctx.wait_for_sync || acquire_load(m_need_synced_signal))
    wake_sync_thread();
}

/** Write the data ready from binlog file buffer to binlog file. */
bool Binlog_parallel_flush::flush() {
  DBUG_EXECUTE_IF("binlog_parallel_flush_hold_flush", {
    while (DBUG_EVALUATE_IF("binlog_parallel_flush_hold_flush", true, false))
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
  });

  const uint64_t flushed_index = relax_load(m_flushed_index);
  const uint64_t head = flushed_index + 1;
  my_off_t binlog_offset = relax_load(m_flushed_pos);
  uint64_t ready_index = flushed_index;
  uint64_t flush_wait_max = 0;
  bool wait_for_sync = false;

  /* Find the consecutive ready nodes */
  while (ready_index - flushed_index < QUEUE_NODE_COUNT &&
         acquire_load(queue_node(ready_index + 1)->end_pos) > binlog_offset) {
    ready_index++;

    if (queue_node(ready_index)->wait_for_sync)
      wait_for_sync = true;
    else
      flush_wait_max = ready_index;
  }

  /* If failure happens, it flush only the nodes before the failure index */
  const uint64_t failure_index = acquire_load(m_failure_index);

  if (unlikely(failure_index != NO_FAILURE)) {
    if (head >= failure_index) return false;
    ready_index = std::min(ready_index, failure_index - 1);
  }

  if (unlikely(ready_index < head)) return false;

  /* Write binlog buffer to file */
  bool error = false;
  MYSQL_BIN_LOG::Binlog_ofile *file = mysql_bin_log.get_binlog_file();

  my_off_t ready_end_pos = relax_load(queue_node(ready_index)->end_pos);
  my_off_t length = ready_end_pos - binlog_offset;
  const size_t buffer_offset = binlog_offset % m_buffer_size;

  assert(length <= m_buffer_size);

  if (length <= m_buffer_size - buffer_offset) {
    error = file->write(m_buffer + buffer_offset, length);
  } else {
    const size_t part1_len = m_buffer_size - buffer_offset;
    error = file->write(m_buffer + buffer_offset, part1_len) ||
            file->write(m_buffer, length - part1_len);
  }

  if (unlikely(
          error ||
          DBUG_EVALUATE_IF("binlog_parallel_flush_write_error", true, false) ||
          file->flush())) {
    report_failure(nullptr,
                   "An error occurred during flush stage of the commit. "
                   "Could not write the binary log file.");
    return true;
  }

  bool hook_error = false;

  for (uint64_t index = head; index <= ready_index; index++) {
    Write_state *node = queue_node(index);
    THD *leader = node->leader;
    const my_off_t node_end_pos = relax_load(node->end_pos);

    if (DBUG_EVALUATE_IF("binlog_parallel_flush_after_flush_hook_error", true,
                         false) ||
        RUN_HOOK(binlog_storage, after_flush,
                 (leader, current_binlog_file_name(), node_end_pos))) {
      LogErr(ERROR_LEVEL, ER_BINLOG_FAILED_TO_RUN_AFTER_FLUSH_HOOK);
      report_failure(leader, kFlushStageError);
      if (index == head) return true;

      ready_index = index - 1;
      ready_end_pos = relax_load(queue_node(index - 1)->end_pos);
      hook_error = true;
      break;
    }
  }

  if (!wait_for_sync) mysql_bin_log.update_binlog_end_pos(ready_end_pos);

  m_flushed_pos.store(ready_end_pos, std::memory_order_seq_cst);
  m_flushed_index.store(ready_index, std::memory_order_seq_cst);

  if (flush_wait_max != 0) wake_leaders(head, flush_wait_max);

  if (wait_for_sync || acquire_load(m_need_synced_signal)) wake_sync_thread();

  return hook_error;
}

/** Synchronizes binlog file to storage. */
bool Binlog_parallel_flush::sync() {
  assert(m_synced_index <= m_flushed_index);

  uint64_t flushed_index = acquire_load(m_flushed_index);

  if (relax_load(m_synced_index) == flushed_index) return false;

  MYSQL_BIN_LOG::Binlog_ofile *file = mysql_bin_log.get_binlog_file();
  if (!file || !file->is_open()) return false;

  const my_off_t synced_pos = m_flushed_pos.load(std::memory_order_seq_cst);

  DBUG_EXECUTE_IF("binlog_parallel_flush_hold_sync", {
    DBUG_EXECUTE_IF("binlog_parallel_flush_log_sync_capture", {
      LogErr(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
             "Parallel flush test captured the sync position");
    });
    while (DBUG_EVALUATE_IF("binlog_parallel_flush_hold_sync", true, false))
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
  });

  if (unlikely(
          DBUG_EVALUATE_IF("binlog_parallel_flush_sync_error", true, false) ||
          file->sync())) {
    report_failure(nullptr,
                   "An error occurred during sync stage of the commit. "
                   "Could not sync the binary log file.");
    return true;
  }

  const uint64_t old_synced_index = relax_load(m_synced_index);
  bool wait_for_sync = false;

  for (uint64_t index = old_synced_index + 1; index <= flushed_index; index++) {
    if (queue_node(index)->wait_for_sync) {
      wait_for_sync = true;
      break;
    }
  }

  if (wait_for_sync) {
#ifndef NDEBUG
    my_off_t published_pos = 0;
    DBUG_EXECUTE_IF("binlog_parallel_flush_check_sync_position", {
      published_pos = mysql_bin_log.get_binlog_end_pos();
      assert(synced_pos < published_pos);
    });
#endif

    mysql_bin_log.update_binlog_end_pos(synced_pos);

    DBUG_EXECUTE_IF("binlog_parallel_flush_check_sync_position", {
      assert(mysql_bin_log.get_binlog_end_pos() == published_pos);
    });
  }

  m_synced_index.store(flushed_index, std::memory_order_seq_cst);

  if (wait_for_sync) wake_leaders(old_synced_index + 1, flushed_index);

  {
    MUTEX_LOCK(guard, &m_sync_mutex);
    if (m_need_synced_signal) {
      mysql_cond_broadcast(&m_synced_cond);
      m_need_synced_signal = false;
    }
  }

  DBUG_EXECUTE_IF("sync_binlog_thread_print_log", {
    LogErr(INFORMATION_LEVEL, ER_LOG_PRINTF_MSG,
           "binlog synced by Binlog_parallel_flush::sync");
  });
  return false;
}

/**
  The flush thread sleeps until a publisher has set m_flush_pending under
  m_flush_mutex. The publisher's end_pos store happens before its mutex
  release, so the flush() that follows the wake-up sees the published node.
  flush() may also see nodes whose publisher has not taken the mutex yet;
  the release/acquire pair on end_pos makes their bytes visible too.
*/
void Binlog_parallel_flush::run_flush(THD *, const bool &terminate) {
  bool flush_error = false;
  while ((!terminate || !write_queue_empty()) &&
         !flushed_all_before_failure()) {
    if ((flush_error = flush())) break;

    mysql_mutex_lock(&m_flush_mutex);

    if (m_need_flushed_signal) {
      mysql_cond_broadcast(&m_flushed_cond);
      m_need_flushed_signal = false;
    }

    if (!m_flush_pending && !flushed_all_before_failure())
      mysql_cond_wait(&m_flush_cond, &m_flush_mutex);

    m_flush_pending = false;
    mysql_mutex_unlock(&m_flush_mutex);
  }

  leave_writer();
  if (flush_error) close_binlog_on_error(nullptr, /*need_lock_log=*/true);
}

void Binlog_parallel_flush::run_sync(const bool &terminate) {
  bool sync_error = false;
  while (!terminate && !has_failure()) {
    if ((sync_error = sync())) break;

    mysql_mutex_lock(&m_sync_mutex);

    /*
      Groups can become flush-ready while sync() is waiting for the
      previous fsync. Sync them at once if a leader waits for their sync,
      and when a wake-up arrived meanwhile (m_sync_pending keeps it);
      otherwise wait for the flush thread or the fallback timeout.
    */
    if (!m_sync_pending && !has_failure()) {
      struct timespec abstime;

      // opt_sync_binlog_interval is microsecond
      set_timespec_nsec(&abstime,
                        static_cast<uint64_t>(opt_sync_binlog_interval) * 1000);
      (void)mysql_cond_timedwait(&m_sync_cond, &m_sync_mutex, &abstime);
    }

    m_sync_pending = false;
    mysql_mutex_unlock(&m_sync_mutex);
  }

  leave_writer();
  if (sync_error) close_binlog_on_error(nullptr, /*need_lock_log=*/true);
}

void Binlog_parallel_flush::wake_flush_thread() {
  if (!m_writer_inited) return;

  mysql_mutex_lock(&m_flush_mutex);
  m_flush_pending = true;
  mysql_cond_signal(&m_flush_cond);
  mysql_mutex_unlock(&m_flush_mutex);
}

void Binlog_parallel_flush::wake_sync_thread() {
  if (!m_writer_inited) return;

  mysql_mutex_lock(&m_sync_mutex);
  m_sync_pending = true;
  mysql_cond_signal(&m_sync_cond);
  mysql_mutex_unlock(&m_sync_mutex);
}

/**
  Wait until every allocated group is flushed and synced, then make future
  commits use the synchronous binlog path. LOCK_log must be held.
*/
void Binlog_parallel_flush::switch_to_sync_mode(THD *thd) {
  if (m_async_mode) {
    wait_for_sync_queue_empty(thd);

    if (has_failure()) close_binlog_on_error(thd, /*need_lock_log=*/false);

    m_async_mode = false;
  }
}

/**
  Wait until every allocated group is written and return the binlog
  position after the last one. LOCK_log is held, so no group is allocated
  meanwhile; the position is the one the regular flush stage would show.
  After a failure it ends the last group written.

  @retval false  Parallel flush does not own the binlog file.
*/
bool Binlog_parallel_flush::written_position(THD *thd, my_off_t *pos) {
  if (!m_async_mode) return false;

  wait_for_flush(thd, stage_waiting_for_binlog_write_queue_empty,
                 [&] { return write_queue_empty(); });

  *pos = m_flushed_pos.load(std::memory_order_seq_cst);

  return true;
}

/**
  Report a binlog failure without requiring LOCK_log. With ABORT_SERVER the
  server aborts. With IGNORE_ERROR, log the cause before publishing the
  first invalid index and waking waiters. A writer closes the file after
  leaving async I/O; leaders may also close it after releasing their
  prepared-XID references. An explicit drain may close the file first.
*/
void Binlog_parallel_flush::report_failure(THD *thd, const char *reason) {
  char generated_reason[MYSQL_ERRMSG_SIZE];
  if (reason == nullptr) {
    assert(thd != nullptr);
    if (thd->commit_error == THD::CE_FLUSH_GNO_EXHAUSTED_ERROR) {
      reason = ER_THD(thd, ER_GNO_EXHAUSTED);
    } else {
      snprintf(generated_reason, sizeof(generated_reason),
               "%s 'binlog_error_action' is set to '%s'.", kFlushStageError,
               binlog_error_action == ABORT_SERVER ? "ABORT_SERVER"
                                                   : "IGNORE_ERROR");
      reason = generated_reason;
    }
  }

  if (binlog_error_action == ABORT_SERVER) {
    char msg[MYSQL_ERRMSG_SIZE];

    snprintf(
        msg, sizeof(msg), "%.*s Server is being stopped.",
        static_cast<int>(sizeof(msg) - sizeof(" Server is being stopped.")),
        reason);
    exec_binlog_error_action_abort(msg);
  }

  LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, reason);
  if (thd != nullptr && mysql_bin_log.check_write_error(thd))
    thd->clear_error();

  mysql_mutex_lock(&m_flush_mutex);

  const uint64_t failure_index = acquire_load(m_synced_index) + 1;
  if (failure_index < m_failure_index.load(std::memory_order_relaxed))
    m_failure_index.store(failure_index, std::memory_order_release);

  mysql_cond_broadcast(&m_flushed_cond);
  mysql_cond_signal(&m_flush_cond);
  mysql_mutex_unlock(&m_flush_mutex);

  mysql_mutex_lock(&m_sync_mutex);
  m_sync_pending = true;
  mysql_cond_signal(&m_sync_cond);
  mysql_cond_broadcast(&m_synced_cond);
  mysql_mutex_unlock(&m_sync_mutex);

  wake_all_leaders();
}

/** The flush thread has written every valid group before the failure. */
bool Binlog_parallel_flush::flushed_all_before_failure() const {
  const uint64_t failure_index = acquire_load(m_failure_index);

  return failure_index != NO_FAILURE &&
         acquire_load(m_flushed_index) + 1 >= failure_index;
}

/** Count a flush or sync thread created; see leave_writer(). */
void Binlog_parallel_flush::thread_started() {
  MUTEX_LOCK(guard, &m_flush_mutex);
  m_running_threads++;
}

void Binlog_parallel_flush::wake_all_leaders() {
  for (auto &leader_cond : m_leader_conds) {
    MUTEX_LOCK(guard, &leader_cond.mutex);
    mysql_cond_broadcast(&leader_cond.cond);
  }
}

/**
  Wake the leaders waiting on queue indexes [first, last]. The caller has
  stored the progress they wait for, and a leader checks it under the
  shard mutex, so taking the mutex here is enough. 64 consecutive indexes
  cover every shard once.
*/
void Binlog_parallel_flush::wake_leaders(uint64_t first, uint64_t last) {
  for (uint64_t index = first;
       index <= last && index < first + LEADER_COND_COUNT; index++) {
    Leader_cond &leader_cond = leader_cond_shard(index);

    MUTEX_LOCK(guard, &leader_cond.mutex);
    mysql_cond_broadcast(&leader_cond.cond);
  }
}

void Binlog_parallel_flush::close_binlog_on_error(THD *thd,
                                                  bool need_lock_log) {
  if (thd != nullptr) DEBUG_SYNC(thd, "before_binlog_closed_due_to_error");
  if (need_lock_log) mysql_mutex_lock(&mysql_bin_log.LOCK_log);
  /*
    LOCK_log blocks new groups. Wait for existing groups to finish copying
    and committing before closing resources they may still use.
  */
  mysql_bin_log.wait_for_prep_xids();
  wait_for_writer_stop(thd);
  /*
    It can happen that other group leader encountered
    error and already closed the binary log. So print
    error only if it is in open state. But we should
    call close() always just in case if the previous
    close did not close index file.
  */
  if (mysql_bin_log.is_open()) {
    binlog::services::iterator::FileStorage::unregister_service();
    LogErr(ERROR_LEVEL, ER_TURNING_LOGGING_OFF_FOR_THE_DURATION,
           "See the preceding binlog write or sync error.");
  }
  mysql_bin_log.close(LOG_CLOSE_INDEX | LOG_CLOSE_STOP_EVENT,
                      false /*need_lock_log=false*/,
                      true /*need_lock_index=true*/);
  if (thd != nullptr) DEBUG_SYNC(thd, "after_binlog_closed_due_to_error");
  if (need_lock_log) mysql_mutex_unlock(&mysql_bin_log.LOCK_log);
}

/** Wait for the writer threads to leave async I/O. */
void Binlog_parallel_flush::wait_for_writer_stop(THD *thd) {
  wait_for_flush(
      thd, stage_waiting_for_binlog_writer_threads_to_stop,
      [&] { return m_running_threads == 0; }, true);

  m_async_mode = false;
}

/** This thread will no longer perform asynchronous binlog I/O. */
void Binlog_parallel_flush::leave_writer() {
  MUTEX_LOCK(guard, &m_flush_mutex);
  m_running_threads--;
  mysql_cond_broadcast(&m_flushed_cond);
}

static bool terminate_binlog_writer_threads = false;
static my_thread_handle binlog_flush_thread_id;
static my_thread_handle binlog_sync_thread_id;

bool update_sync_binlog_interval(sys_var *, THD *, enum_var_type) {
  binlog_parallel_flush.wake_sync_thread();
  return false;
}

bool update_sync_binlog_period(sys_var *, THD *, enum_var_type) {
  binlog_parallel_flush.wake_sync_thread();
  return false;
}

/**
  Replace the buffer after SET binlog_buffer_size stored the new value. The
  global variable locks are held, so the replacements and the values happen
  in the same order. If the buffer cannot be allocated, the value of the
  buffer in use is restored and the statement fails.
*/
bool update_binlog_buffer_size(sys_var *, THD *thd, enum_var_type) {
  // Before the binary log is set up, init() allocates the buffer.
  if (!opt_bin_log || !binlog_parallel_flush.is_inited()) return false;
  if (opt_binlog_buffer_size == binlog_parallel_flush.buffer_size())
    return false;

  if (binlog_parallel_flush.set_buffer_size(thd, opt_binlog_buffer_size)) {
    opt_binlog_buffer_size = binlog_parallel_flush.buffer_size();
    return true;
  }
  return false;
}

void *Binlog_parallel_flush::binlog_flush_thread(void *arg) {
  my_thread_init();

  static_cast<Binlog_parallel_flush *>(arg)->run_flush(
      nullptr, terminate_binlog_writer_threads);

  my_thread_end();
  my_thread_exit(0);
  return 0;
}

void *Binlog_parallel_flush::binlog_sync_thread(void *arg) {
  my_thread_init();
  static_cast<Binlog_parallel_flush *>(arg)->run_sync(
      terminate_binlog_writer_threads);

  my_thread_end();
  my_thread_exit(0);
  return 0;
}

static void join_binlog_writer_thread(my_thread_handle *thread,
                                      const char *name) {
  if (thread->thread == 0) return;
  if (my_thread_join(thread, nullptr))
    LogErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, name);
  thread->thread = 0;
}

/**
  Stop the flush and sync threads. The caller has drained the queue, so the
  flush thread exits at once and every flushed group is synced.
*/
void Binlog_parallel_flush::stop_binlog_writer_threads() {
  terminate_binlog_writer_threads = true;
  wake_flush_thread();
  wake_sync_thread();
  join_binlog_writer_thread(&binlog_flush_thread_id,
                            "Failed to join binlog flush thread");
  join_binlog_writer_thread(&binlog_sync_thread_id,
                            "Failed to join binlog sync thread");
}

bool Binlog_parallel_flush::create_binlog_writer_threads() {
  my_thread_attr_t attr;

  if (my_thread_attr_init(&attr)) {
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
           "Failed to initialize binlog writer thread attribute");
    return true;
  }

#ifndef _WIN32
  if (pthread_attr_setscope(&attr, PTHREAD_SCOPE_SYSTEM)) {
    (void)my_thread_attr_destroy(&attr);
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG,
           "Failed to set binlog writer thread scope");
    return true;
  }
#endif

  terminate_binlog_writer_threads = false;
  bool error = false;
  // Counted before they start, as they count themselves out when they end.
  thread_started();
  thread_started();
  int thread_error = DBUG_EVALUATE_IF(
      "binlog_parallel_flush_thread_fail", EAGAIN,
      mysql_thread_create(key_thread_binlog_flush, &binlog_flush_thread_id,
                          &attr, binlog_flush_thread, this));
  if (thread_error != 0) {
    LogErr(ERROR_LEVEL, ER_FAILED_TO_CREATE_BINLOG_WRITER_THREAD, "flush",
           thread_error);
    error = true;
  } else if ((thread_error = mysql_thread_create(
                  key_thread_binlog_sync, &binlog_sync_thread_id, &attr,
                  binlog_sync_thread, this)) != 0) {
    LogErr(ERROR_LEVEL, ER_FAILED_TO_CREATE_BINLOG_WRITER_THREAD, "sync",
           thread_error);
    stop_binlog_writer_threads();
    error = true;
  }

  (void)my_thread_attr_destroy(&attr);
  return error;
}

Binlog_parallel_flush::Binlog_parallel_flush() {}

void Binlog_parallel_flush::init_pthread_objects() {
#ifdef HAVE_PSI_INTERFACE
  binlog_parallel_flush_init_psi_keys();
#endif
}

bool Binlog_parallel_flush::init() {
  open_binlog_file();

  if (init_writer()) return true;

  m_inited = true;

  if (set_buffer_size(nullptr, opt_binlog_buffer_size)) {
    char msg[128];

    snprintf(msg, sizeof(msg),
             "Failed to allocate %u bytes for the binlog buffer of "
             "binlog_parallel_flush",
             opt_binlog_buffer_size);
    LogErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, msg);

    return true;
  }

  if (create_binlog_writer_threads()) return true;

  return false;
}

bool Binlog_parallel_flush::set_buffer_size(THD *thd, uint size) {
  uchar *buffer;

  if (allocate_buffer_memory(size, &buffer)) {
    if (thd) my_error(ER_OUTOFMEMORY, MYF(0), static_cast<int>(size));
    return true;
  }

  mysql_mutex_lock(&mysql_bin_log.LOCK_log);
  // No new groups can be allocated until the buffer has been replaced.
  wait_for_flush(thd, stage_waiting_for_binlog_write_queue_empty,
                 [&] { return write_queue_empty(); });
  if (has_failure()) {
    mysql_mutex_unlock(&mysql_bin_log.LOCK_log);
    my_free(buffer);
    if (thd)
      my_printf_error(ER_UNKNOWN_ERROR,
                      "Cannot resize the binlog buffer after a binlog failure",
                      MYF(0));
    return true;
  }

  uchar *old_buffer = m_buffer;
  m_buffer = buffer;
  m_buffer_size = size;
  mysql_mutex_unlock(&mysql_bin_log.LOCK_log);

  my_free(old_buffer);
  return false;
}

void Binlog_parallel_flush::cleanup() {
  /*
    The server can abort before init() has run, for instance when an invalid
    option is found. Nothing was set up in that case, and tearing the objects
    down would abort the server instead of letting it exit with the proper
    error.
  */
  if (m_inited) {
    // The groups parallel flush took are written before the threads stop.
    mysql_mutex_lock(&mysql_bin_log.LOCK_log);
    switch_to_sync_mode(nullptr);
    mysql_mutex_unlock(&mysql_bin_log.LOCK_log);
    stop_binlog_writer_threads();
    cleanup_writer();
    m_inited = false;
  }
}

bool Binlog_parallel_flush::open_binlog_file() {
  reset_queue();

  return false;
}

void Binlog_parallel_flush::flush_to_file(THD *thd,
                                          ulonglong immediate_commit_timestamp,
                                          Write_ctx &ctx) {
  if (unlikely(wait_for_previous_writes(thd, ctx.queue_index))) return;

  CONDITIONAL_SYNC_POINT_FOR_TIMESTAMP("before_write_binlog");

  MYSQL_BIN_LOG &binlog = mysql_bin_log;
  my_off_t end_pos = 0;
  THD *failed_thd = thd;
  Binlog_event_writer writer(binlog.get_binlog_file());

  for (THD *trx_thd = thd; trx_thd != nullptr;
       trx_thd = trx_thd->next_to_commit) {
    if (unlikely(binlog_parallel_flush_cache(trx_thd, &writer,
                                             immediate_commit_timestamp))) {
      failed_thd = trx_thd;
      goto err;
    }
  }

  if (unlikely(binlog.flush_cache_to_file(&end_pos))) goto err;

  /*
    The hook observes a group which has reached the file, but the group must
    not be published as flushed before the hook completes.
  */
  if (DBUG_EVALUATE_IF("binlog_parallel_flush_after_flush_hook_error", true,
                       false) ||
      RUN_HOOK(binlog_storage, after_flush,
               (thd, current_binlog_file_name(), end_pos))) {
    LogErr(ERROR_LEVEL, ER_BINLOG_FAILED_TO_RUN_AFTER_FLUSH_HOOK);
    goto err;
  }

  ctx.length = end_pos - ctx.start_pos;
  DEBUG_SYNC(thd, "binlog_parallel_flush_direct_before_publish");
  publish_direct_group(thd, ctx);
  return;

err:
  report_failure(failed_thd, nullptr);
}

void Binlog_parallel_flush::flush_to_buffer(
    THD *thd, ulonglong immediate_commit_timestamp, Write_ctx &write_ctx) {
  DEBUG_SYNC(thd, "before_flush_binlog_cache");
  DBUG_EXECUTE_IF("crash_commit_before_log", DBUG_SUICIDE(););

  Buffer_ostream ostream(*this, write_ctx);
  Binlog_event_writer event_writer(&ostream, write_ctx.start_pos);

  if (likely(!wait_for_buffer_available(thd, write_ctx))) {
    for (THD *trx_thd = thd; trx_thd != nullptr;
         trx_thd = trx_thd->next_to_commit) {
      if (unlikely(binlog_parallel_flush_cache(trx_thd, &event_writer,
                                               immediate_commit_timestamp))) {
        report_failure(trx_thd, nullptr);
        break;
      }
    }
  }

  // Never publish a reservation containing bytes we did not copy.
  if (unlikely(ostream.position() != write_ctx.end_pos()) &&
      !is_in_failure(write_ctx)) {
    char reason[160];
    snprintf(reason, sizeof(reason),
             "Buffered binlog copy ended at position %llu, but its reserved "
             "end position is %llu",
             static_cast<unsigned long long>(ostream.position()),
             static_cast<unsigned long long>(write_ctx.end_pos()));
    LogErr(ERROR_LEVEL, ER_BINLOG_LOGGING_NOT_POSSIBLE, reason);
    std::abort();
  }

  DEBUG_SYNC(thd, "binlog_parallel_flush_before_publish");
  CONDITIONAL_SYNC_POINT_FOR_TIMESTAMP("before_write_binlog");

  publish_buffered_group(thd, write_ctx);
}

bool Binlog_parallel_flush::commit_without_binlog(THD *thd) {
  mysql_mutex_unlock(&mysql_bin_log.LOCK_log);

  // The caches are cleared in finish_commit().
  mysql_bin_log.process_commit_stage_queue(thd, thd);
  mysql_bin_log.process_after_commit_stage_queue(thd, thd);
  Commit_stage_manager::get_instance().signal_done(thd);
  (void)mysql_bin_log.finish_commit(thd);

  return thd->commit_error == THD::CE_COMMIT_ERROR;
}

void Binlog_parallel_flush::commit_in_order(THD *thd, const Write_ctx &ctx) {
  Commit_stage_manager &stage_manager = Commit_stage_manager::get_instance();

  wait_for_previous_enrolled(thd, ctx);

  // Only the head of an ordered epoch enters the commit stage. Different
  // epochs can overlap and share the regular stage queues.
  if (!mysql_bin_log.change_stage(thd, Commit_stage_manager::COMMIT_STAGE, thd,
                                  nullptr, mysql_bin_log.get_commit_lock(),
                                  ctx.queue_index)) {
    THD *commit_queue = stage_manager.fetch_queue_acquire_lock(
        Commit_stage_manager::COMMIT_STAGE);
    mysql_bin_log.process_commit_stage_queue(thd, commit_queue);

    if (!mysql_bin_log.change_stage(
            thd, Commit_stage_manager::AFTER_COMMIT_STAGE, commit_queue,
            mysql_bin_log.get_commit_lock(),
            mysql_bin_log.get_after_commit_lock())) {
      THD *after_queue = stage_manager.fetch_queue_acquire_lock(
          Commit_stage_manager::AFTER_COMMIT_STAGE);
      DEBUG_SYNC(thd, "binlog_parallel_flush_before_after_commit");
      mysql_bin_log.process_after_commit_stage_queue(thd, after_queue);
      mysql_mutex_unlock(mysql_bin_log.get_after_commit_lock());
      stage_manager.signal_done(after_queue);
    }
  }
}

void Binlog_parallel_flush::commit_unordered(THD *thd) {
  Commit_stage_manager &stage_manager = Commit_stage_manager::get_instance();

  THD *head = thd;
  while (head != nullptr) {
    THD *last = head;
    while (last->next_to_commit != nullptr &&
           last->next_to_commit->m_bgc_done_shard_index ==
               head->m_bgc_done_shard_index)
      last = last->next_to_commit;
    THD *rest = last->next_to_commit;

    // A released session may immediately reuse next_to_commit.
    last->next_to_commit = nullptr;
    mysql_bin_log.process_commit_stage_queue(thd, head);
    mysql_bin_log.process_after_commit_stage_queue(thd, head);
    stage_manager.signal_done(head);
    head = rest;
  }
}

bool Binlog_parallel_flush::flush_prepare(THD *thd, Write_ctx &ctx) {
  my_off_t group_binlog_size = 0;
  ctx.immediate_commit_ts = my_micro_time();

  if (unlikely(binlog_parallel_flush_prepare(thd, ctx.immediate_commit_ts,
                                             &group_binlog_size,
                                             &ctx.force_rotate))) {
    report_failure(thd, nullptr);
    close_binlog_on_error(thd, /*need_lock_log=*/false);
    return true;
  }

  ctx.direct_write = group_binlog_size >= binlog_parallel_flush.buffer_size()
#ifndef NDEBUG
                     || debug_point_requires_serial()
#endif
      ;

  const uint period = mysql_bin_log.get_sync_period();
  if (likely(period == 1)) {
    ctx.wait_for_sync = true;
  } else if (period > 1 && ++m_sync_counter >= period) {
    m_sync_counter = 0;
    ctx.wait_for_sync = true;
  } else {
    ctx.wait_for_sync = false;
  }

  ctx.ordered = opt_binlog_order_commits || Clone_handler::need_commit_order();
  ctx.first_ordered_group = ctx.ordered && !m_ordered_epoch;
  m_ordered_epoch = ctx.ordered;
  reserve_pos(&ctx, group_binlog_size);
  return false;
}

bool Binlog_parallel_flush::commit(THD *thd) {
  DBUG_TRACE;

  auto &stage_manager = Commit_stage_manager::get_instance();

  bool do_rotate = false;
  Write_ctx write_ctx;

  // As in the regular flush stage: the queue is not taken yet.
  DEBUG_SYNC(thd, "waiting_in_the_middle_of_flush_stage");

  /*
    Step 1: Flush prepare

    It is protected by Lock_log, all of the things need to be done in order
    are in this step. E.g. assign GTID, sequence number.
  */
  stage_manager.fetch_queue_acquire_lock(
      Commit_stage_manager::BINLOG_FLUSH_STAGE);

  if (unlikely(!mysql_bin_log.is_open())) return commit_without_binlog(thd);

  if (unlikely(flush_prepare(thd, write_ctx)))
    return commit_without_binlog(thd);

  ++thd->status_var.binlog_total_write_groups;

  /*
    In the case that required space is larger than binlog buffer, and some
    debug cases, the leader will flush caches to binlog fire directly.
  */
  if (write_ctx.direct_write) {
    ++thd->status_var.binlog_direct_write_groups;

    (void)ha_flush_logs(true);
    DBUG_EXECUTE_IF("crash_after_flush_engine_log", DBUG_SUICIDE(););

    flush_to_file(thd, write_ctx.immediate_commit_ts, write_ctx);
  }

  /*
    Increases only once for each group, all of the transactions in the group is
    committed by the leader. It is decreased after all transactions are
    committed by the leader.
  */
  mysql_bin_log.inc_prep_xids();

  do_rotate =
      write_ctx.force_rotate ||
      write_ctx.end_pos() +
              mysql_bin_log.get_binlog_file()->get_encrypted_header_size() >=
          (my_off_t)mysql_bin_log.max_size ||
      DBUG_EVALUATE_IF("simulate_max_binlog_size", true, false) ||
      DBUG_EVALUATE_IF("force_rotate", true, false);

  if (!do_rotate) mysql_mutex_unlock(&mysql_bin_log.LOCK_log);

  /*
      Step 2: Flush caches to the binlog buffer

      Lock_log is released, so more than one leaders can flush their caches
      to the binlog buffer concurrenctly.
  */
  if (!write_ctx.direct_write) {
    (void)ha_flush_logs(true);
    DBUG_EXECUTE_IF("crash_after_flush_engine_log", DBUG_SUICIDE(););

    flush_to_buffer(thd, write_ctx.immediate_commit_ts, write_ctx);
  }

  DBUG_EXECUTE_IF("crash_commit_after_log", {
    (void)wait_for_flushed(thd, write_ctx);
    DBUG_SUICIDE();
  });
  DEBUG_SYNC(thd, "bgc_between_flush_and_sync");

  /*
    Step 3: Wait for the group is flushed or synced to binlog file.
  */
  bool io_error;
  if (write_ctx.wait_for_sync) {
    DEBUG_SYNC(thd, "before_wait_for_binlog_synced");

    io_error = wait_for_synced(thd, write_ctx);

    DEBUG_SYNC(thd, "after_wait_for_binlog_synced");
    DBUG_EXECUTE_IF("crash_commit_after_sync_binlog", DBUG_SUICIDE(););
  } else {
    io_error = wait_for_flushed(thd, write_ctx);

    DEBUG_SYNC(thd, "after_wait_for_binlog_flushed");
  }
  DBUG_EXECUTE_IF("crash_after_flush_binlog", DBUG_SUICIDE(););

  /*
    A group that was not written, or not synced when that was waited for,
    commits without the binary log, as the regular stages do after a flush
    or sync error with IGNORE_ERROR; it does not wait for replicas either.
  */
  if (!io_error) {
    DEBUG_SYNC(thd, "binlog_parallel_flush_before_after_sync");
    CONDITIONAL_SYNC_POINT_FOR_TIMESTAMP(
        "after_binlog_write_before_engine_commit");

    if (unlikely(mysql_bin_log.call_after_sync_hook(thd))) {
      report_failure(thd, kSyncStageError);
    }
  }

  DEBUG_SYNC(thd, "bgc_after_sync_stage_before_commit_stage");
  CONDITIONAL_SYNC_POINT_FOR_TIMESTAMP("after_writing_to_tc_log");

  /*
    Step 4: Commit the group in the engines.
  */
  if (write_ctx.ordered) {
    commit_in_order(thd, write_ctx);
  } else {
    commit_unordered(thd);
  }

  mysql_bin_log.dec_prep_xids(nullptr);

  (void)mysql_bin_log.finish_commit(thd);

  DEBUG_SYNC(thd, "bgc_after_commit_stage_before_rotation");
  CONDITIONAL_SYNC_POINT_FOR_TIMESTAMP(
      "bgc_after_commit_stage_before_rotation_timestamp");

  if (do_rotate) {
    if (unlikely(has_failure()))
      mysql_mutex_unlock(&mysql_bin_log.LOCK_log);
    else
      rotate(thd, write_ctx.force_rotate ||
                      DBUG_EVALUATE_IF("force_rotate", true, false));
  }

  if (unlikely(has_failure()))
    close_binlog_on_error(thd, /*need_lock_log=*/true);

  return thd->commit_error == THD::CE_COMMIT_ERROR;
}

void Binlog_parallel_flush::rotate(THD *thd, bool force_rotate) {
  if (force_rotate || thd->commit_error == THD::CE_NONE) {
    DEBUG_SYNC(thd, "ready_to_do_rotation");

    bool check_purge = false;
    int error = mysql_bin_log.rotate(true, &check_purge);

    mysql_mutex_unlock(&mysql_bin_log.LOCK_log);

    if (error)
      thd->commit_error = THD::CE_COMMIT_ERROR;
    else if (check_purge)
      mysql_bin_log.auto_purge();
  } else {
    mysql_mutex_unlock(&mysql_bin_log.LOCK_log);
  }
}
