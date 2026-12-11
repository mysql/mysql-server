// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

#include "vector0dd.h"

#include <stdbool.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "kmeans0index.h"
#include "vector0persist.h"
#include "vector0tab_service.h"
#include "vector0tab_types.h"
#include "vector0vector.h"

#include "db0err.h"
#include "dict0dd.h"
#include "dict0dict.h"
#include "dict0mem.h"
#include "dict0types.h"
#include "lob0lob.h"
#include "log0recv.h"
#include "my_dbug.h"
#include "rem0rec.h"
#include "scope_guard.h"
#include "sql/dd/types/column.h"
#include "sql/sql_class.h"
#include "sync0rw.h"
#include "sync0sync.h"
#include "sync0types.h"
#include "univ.i"
#include "ut0core.h"
#include "ut0dbg.h"
#include "ut0log.h"
#include "ut0new.h"
#include "ut0ut.h"
#include "vector0pk.h"

namespace ib_vector {
std::unique_ptr<IndexRegistry> index_registry{nullptr};

#ifdef UNIV_DEBUG
namespace {
// Runtime protection covers preparation/tokenization only. Release it before
// posting scans, SQL execution or auxiliary mutations can acquire another
// runtime. Nested S-latches could deadlock with an eviction waiting for X.
thread_local const VectorIndexInfo *runtime_lock_owner = nullptr;
thread_local const KMeansIndex *scan_runtime = nullptr;
}  // namespace
thread_local bool vector_runtime_scan_worker = false;

/** Explain one same-rank X-latch acquisition to the sync checker.

A loader holds its requester's X latch while choosing a victim in state
INDEX_READY_TO_USE under registry X. Waiting for a busy victim lets the request
make progress when all reclaimable runtimes are temporarily in use. The
registry latch is released before the wait so the victim's owner can finish.

Consider the first requester in a hypothetical cycle to acquire its X latch.
Its index is in INDEX_PENDING_LOAD or INDEX_PENDING_BUILD and stays in that
state until its reservation finishes. Every other requester in the cycle
selects its victim later. None can select that first requester because only
INDEX_READY_TO_USE indexes qualify. Therefore no edge can close the cycle.
The victim can change state after selection. Eviction rechecks its state under
victim X before reclaiming memory.

The thread-local pointer carries both identities down the ordinary rw-lock
call to check_order(). A latch pointer alone cannot recover its enclosing
VectorIndexInfo or the earlier observation of READY. The annotation lasts
only through this acquisition. */
class Scoped_vector_eviction_wait : private ut::Non_copyable {
 public:
  Scoped_vector_eviction_wait(const VectorIndexInfo &requester,
                              const VectorIndexInfo &victim)
      : m_requester(requester), m_victim(victim) {
    ut_ad(current == nullptr && &requester != &victim);
    ut_ad(rw_lock_own(&requester.m_latch, RW_LOCK_X));
    const auto state = requester.index()->state();
    // These are the two reservation paths. Both exclude INDEX_READY_TO_USE,
    // so the requester cannot itself be selected during this wait.
    ut_ad(state == INDEX_PENDING_LOAD || state == INDEX_PENDING_BUILD);
    // The selection loop observed READY. Invalidation can change it even
    // before we release registry X. Only the requester is stable under X.
    current = this;
  }
  ~Scoped_vector_eviction_wait() {
    ut_ad(current == this);
    current = nullptr;
  }

  static const latch_t *requester_for(const latch_t *victim) {
    if (current != nullptr && victim == &current->m_victim.m_latch) {
      return &current->m_requester.m_latch;
    }
    return nullptr;
  }

 private:
  static inline thread_local const Scoped_vector_eviction_wait *current{};
  const VectorIndexInfo &m_requester;
  const VectorIndexInfo &m_victim;
};

const latch_t *eviction_requester_for(const latch_t *victim) {
  return Scoped_vector_eviction_wait::requester_for(victim);
}

void KMeansIndex::debug_assert_runtime_readable() const {
  ut_ad(!vector_runtime_scan_worker);
  // During training/build, the DDL operation and its workers own the search
  // structures. The registry can already expose diagnostic metadata, protected
  // separately. Searchable runtimes require the actual per-index latch, not
  // merely a live shared_ptr to the containing object.
  const auto state = m_state.load();
  ut_ad(is_pending_training(state) || state == INDEX_PENDING_BUILD ||
        (m_debug_owner != nullptr &&
         (rw_lock_own(&m_debug_owner->m_latch, RW_LOCK_S) ||
          rw_lock_own(&m_debug_owner->m_latch, RW_LOCK_X))));
}

void KMeansIndex::debug_assert_runtime_writable() const {
  debug_assert_no_scan();
  const auto state = m_state.load();
  ut_ad(is_pending_training(state) || state == INDEX_PENDING_BUILD ||
        (m_debug_owner != nullptr &&
         rw_lock_own(&m_debug_owner->m_latch, RW_LOCK_X)));
}

void KMeansIndex::debug_assert_no_scan() const {
  ut_ad(!vector_runtime_scan_worker);
  ut_ad(scan_runtime != this);
}

void KMeansIndex::debug_assert_scan() const {
  ut_ad(scan_runtime == this);
  debug_assert_runtime_readable();
}

void KMeansIndex::debug_enter_scan() const {
  ut_ad(runtime_lock_owner == m_debug_owner);
  ut_ad(scan_runtime == nullptr);
  debug_assert_runtime_readable();
  scan_runtime = this;
}

void KMeansIndex::debug_leave_scan() const {
  debug_assert_scan();
  scan_runtime = nullptr;
}
#endif

void i_s_fill_vector_info(std::vector<VectorIndexStats> &info) {
  if (index_registry) {
    index_registry->i_s_info(info);
  }
}

bool i_s_fill_vector_memory_info(VectorIndexMemoryInfo &info) {
  if (!index_registry) {
    return false;
  }
  index_registry->i_s_memory_info(info);
  return true;
}

VectorIndexDetails index_details(const dict_index_t *index) {
  VectorIndexDetails details;
  const auto info = tab_index_info(index);
  if (info != nullptr) {
    details.sub_table_id = info->sub_table_id();
    // Retain object lifetime while copying diagnostics. The shared_ptr is
    // not an eviction pin; config_json takes its own short metadata lock and
    // returns owned bytes, without exposing search structures.
    const auto runtime = info->index();
    if (runtime != nullptr) {
      details.state = describe_index_state(runtime->state()).name;
      details.config = runtime->config_json();
    }
  }
  return details;
}

dberr_t VectorIndexInfo::load_and_lock_index(dict_index_t *index) {
  ut_ad(runtime_lock_owner == nullptr);
  size_t retry_count = 0;

  while (true) {
    rw_lock_s_lock(&m_latch, UT_LOCATION_HERE);

    if (is_ready()) {
      ut_d(runtime_lock_owner = this);
      return DB_SUCCESS;
    }
    if (m_index->state() != INDEX_PENDING_LOAD) {
      // some runtime error, e.g, some other loader just found out that this
      // index is corrupt
      rw_lock_s_unlock(&m_latch);
      return DB_VEC_INDEX_LOAD_FAILED;
    }

    // at this point, the index state has to be INDEX_PENDING_LOAD
    if (retry_count++ > m_thrashing_retry_limit) {
      ib::warn() << "Failed to load and lock index, retry count exceeded";
      rw_lock_s_unlock(&m_latch);
      return DB_VEC_INDEX_LOAD_TIMEDOUT;
    }

    // upgrade to X lock so that we gain the privilege to reload the index
    rw_lock_s_unlock(&m_latch);
    rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);
    auto unlock = create_scope_guard([this] { rw_lock_x_unlock(&m_latch); });

    // check again due to the lock gap during the upgrade
    if (is_ready()) {
      // Another loader finished while we upgraded the latch. Reacquire S
      // through the ready path without charging for the same runtime twice.
      continue;
    }
    if (m_index->state() != INDEX_PENDING_LOAD) {
      return DB_VEC_INDEX_LOAD_FAILED;
    }

    // request memory from the index registry
    if (!index_registry->request_memory(*this)) {
      // TODO: Distinguish temporary memory pressure from a runtime that exceeds
      // the total budget. For temporary pressure, consider a bounded wait with
      // cancellation checks, releasing the X-latch before waiting.
      continue;
    }

    // The reservation belongs to this reload until it publishes a ready
    // runtime. A rejected model (or an allocation exception) must return it,
    // even when no partitioner was constructed. Discard partial partitioners
    // first so later corruption cleanup cannot release the same charge again.
    auto rollback = create_scope_guard([this] {
      m_index->release_memory();
      index_registry->release_memory(*this);
    });

    // no index registry lock is needed anymore, since
    //     1. the deflation of other indexes are already done
    //     2. this index's memory is already reserved
    //     3. the index lrd list is already updated
    //     4. this index is safe from pre-mature deflation because the index
    //        lock is still held in X-mode

    // reloading index can be a long process but all other users of this
    // index has to wait on the X latch
    auto err = m_index->reload(ib_vector::PersistType::PAGED, index);

    // add a 3 second sleep to simulate a long running reload
    DBUG_EXECUTE_IF("vector_mem_mgmt_test",
                    { std::this_thread::sleep_for(std::chrono::seconds(3)); });

    if (err != DB_SUCCESS) {
      ib::error() << "Failed to reload vector index: " << ut_strerr(err);
      return DB_VEC_INDEX_LOAD_FAILED;
    }
    rollback.release();

    // The guard releases X at the end of this iteration. Reacquire S and
    // recheck readiness: another thread can evict the runtime in that gap.
  }
}

void VectorIndexInfo::release_index_lock() {
  ut_ad(runtime_lock_owner == this);
  ut_ad(scan_runtime == nullptr);
  ut_d(runtime_lock_owner = nullptr);
  rw_lock_s_unlock(&m_latch);
}

dict_table_t *VectorIndexInfo::open_sub_table() const {
  if (m_sub_table_id == 0) {
    return nullptr;
  }

  /** No MDL locking for sub table. */
  auto table =
      dd_table_open_on_id(m_sub_table_id, nullptr, nullptr, false, false);
  if (table == nullptr) {
    ib::error() << "Failed: open sub table " << m_sub_table_id;
  }
  return table;
}

void VectorIndexInfo::close_sub_table(dict_table_t *sub_table) const {
  ut_a(m_sub_table_id != 0);
  dd_table_close(sub_table, nullptr, nullptr);
}

void VectorIndexInfo::write_to_dd(dd::Properties &p, const dict_index_t *) {
  ut_ad(ready_for_write_to_dd());
  if (!ready_for_write_to_dd()) {
    ib::error() << "Failed to write vector index to DD: " << m_sub_table_id;
    return;
  }

  // Version 2 stores only internal model settings here. Public configuration
  // comes from DD options; version 1 was a development-only private envelope.
  p.set("ivf_aux_table_version", 2);
  p.set("ivf_aux_table_sub_table_id", m_sub_table_id);
  p.set("ivf_aux_table_tree_size", tree_size());
  // Construction history, not a stored SELECT default. It lets the runtime
  // derive the same built-in heuristic after reopen without today's row count.
  p.set("ivf_aux_table_build_rows", m_index->initial_size());
  // Do not persist a second copy of logical DD options or query defaults.
  dd::String_type config(m_index->config_json(true));
  p.set("ivf_aux_table_config", config);
}

void VectorIndexInfo::read_from_dd(const dd::Properties &p,
                                   const dict_index_t *index) {
  ut_ad(m_sub_table_id == 0);
  ut_ad(m_index == nullptr);
  ut_ad(tree_size() == 0);

  uint32_t version{};
  table_id_t sub_table_id{};
  uint64_t tree_size{};
  uint32_t build_rows{};
  dd::String_type config;

  THD *thd = current_thd;
  ut_ad(thd != nullptr);
  MDL_ticket *mdl_ticket{nullptr};
  dict_table_t *table{nullptr};

  auto table_name = index->table->name.m_name;
  auto index_name = index->name();

  DBUG_EXECUTE_IF("simulate_dd_vector_read_error", return;);

  // get() asserts on missing keys. In particular, the development version 1
  // envelope has no construction row count and must be rejected, not asserted.
  if (!p.exists("ivf_aux_table_version") ||
      !p.exists("ivf_aux_table_sub_table_id") ||
      !p.exists("ivf_aux_table_tree_size") ||
      !p.exists("ivf_aux_table_build_rows") ||
      !p.exists("ivf_aux_table_config") ||
      p.get("ivf_aux_table_version", &version) ||
      p.get("ivf_aux_table_sub_table_id", &sub_table_id) ||
      p.get("ivf_aux_table_tree_size", &tree_size) ||
      p.get("ivf_aux_table_build_rows", &build_rows) ||
      p.get("ivf_aux_table_config", &config)) {
    ib::error() << "Vector index: failed to read from DD: " << index->name();
    return;
  }

  if (version != 2) {
    ib::error() << "Vector index: Unsupported version: " << version;
    return;
  }

  if (sub_table_id == 0) {
    ib::error() << "Vector index: Invalid sub table id: " << sub_table_id;
    return;
  }

  if (tree_size == 0 || tree_size > lob::MAX_SIZE) {
    ib::error() << "Vector index: Invalid tree size: " << tree_size;
    return;
  }

  m_sub_table_id = sub_table_id;
  m_tree_size.store(tree_size, std::memory_order_relaxed);

  /* Load the table in memory and pin it in InnoDB cache. As we are loading
  it for the first time, we do need to get MDL lock or else global DD will
  complain. Once it is loaded and pinned, we'll never need to go to DD again as
  the table is pinned in InnoDB dictionary cache. Therefore, during normal
  operations we can continue wihtout MDL locking.*/
  table = dd_table_open_on_id(m_sub_table_id, thd, &mdl_ticket, false, false);
  if (table == nullptr) {
    ib::error() << "Vetor index: failed to open sub table " << m_sub_table_id;
    return;
  }

  dict_sys_mutex_enter();
  dict_table_prevent_eviction(table);
  dict_sys_mutex_exit();

  dd_table_close(table, thd, &mdl_ticket);

  VectorCfg cfg(config.c_str());
  if (get_vector_index_config(index, cfg) != DB_SUCCESS) {
    ib::error() << "Vector index: invalid logical DD options: " << index_name;
    return;
  }
  auto restored =
      std::make_shared<KMeansIndex>(index_name, table_name, std::move(cfg));
  restored->set_initial_size(build_rows);
  // Reconstruct inexpensive derived settings before publishing the object to
  // I_S. The partitioner itself remains unloaded until it is actually needed.
  restored->generate_kmeans_native_cfg();
  m_index = std::move(restored);
  ut_d(m_index->debug_bind_owner(this));
  m_index->set_state(INDEX_PENDING_LOAD);
  m_index->set_pk_fixed_len(get_pk_fixed_len(index->table->first_index()));
}

void VectorIndexInfo::mark_unusable_if_needed(dict_index_t *index,
                                              bool dictionary_ready) {
  if (m_index == nullptr) {
    /** We haven't even created the m_index object yet. This can happen, for
    example, when we are trying to read from the DD and an error is encountered.
    Create a placeholder so that, if this descriptor wins the cold open,
    the registry can report the unusable index. */
    auto table_name = index->table->name.m_name;
    auto index_name = index->name();

    VectorCfg dummy_cfg;

    /* It is dummy but still show some respect. */
    const int dim = get_vector_dim(index);
    dummy_cfg.set_cfg(Options::VECTOR_DIMENSION, (int)dim);
    m_index = std::shared_ptr<KMeansIndex>(
        new KMeansIndex(index_name, table_name, std::move(dummy_cfg)));
    ut_d(m_index->debug_bind_owner(this));
    m_index->set_unusable();
  }

  /* dict_set_corrupted() persists dynamic metadata. An unpublished table has
  not joined the dirty-table bookkeeping yet. Allocate its placeholder above,
  while the open callback can still report allocation failure, but finalize
  corruption only after dict_table_add_to_cache()/load_dynamic_metadata(). */
  if (!dictionary_ready) {
    return;
  }

  if (m_index->state() == INDEX_NOT_USABLE) {
    if (!index->is_corrupted()) {
      ib::warn() << "Vector index marked corrupted. " << index->name()
                 << " index id: " << index->id;
      dict_set_corrupted(index);
    }
  } else if (index->is_corrupted()) {
    /* If we have an m_index object, we should have registered it in
    index_registry. We have found some reason to mark the index corrupt after
    successfully reading it from DD. This can happen, for example, if we fail
    loading index tree or CHECK TABLE marks the index corrupt or index was
    marked corrupt in dynamic metadata etc. */

    if (m_index->state() == INDEX_READY_TO_USE ||
        m_index->state() == INDEX_PENDING_LOAD) {
      rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);
      // Eviction may have unloaded the runtime before we acquired X.
      if (m_index->releasable()) {
        index_registry->release_memory(*this);
      }
      m_index->set_unusable();
      rw_lock_x_unlock(&m_latch);
    }
  } else {
    ut_a(m_index->state() == INDEX_PENDING_LOAD);
  }
}

bool VectorIndexInfo::acquire_runtime(dict_index_t *index) {
  ut_ad(index != nullptr && tab_index_info(index).get() == this);
  if (index->is_corrupted()) {
    return false;
  }
  if (is_available() && load_and_lock_index(index) == DB_SUCCESS) {
    DEBUG_SYNC_C("vector_runtime_s_acquired");
    ut_a(is_ready());
    return true;
  }
  // Preserve the existing load failure policy. A failed reload must not
  // leave the caller using a partially initialized runtime.
  ib::warn() << "Vector index marked corrupted. " << index->name()
             << " index id: " << index->id;
  dict_set_corrupted(index);
  mark_unusable_if_needed(index);
  return false;
}

dict_table_t *VectorIndexInfo::load_index_and_open_sub_table(
    dict_index_t *index) {
  if (!acquire_runtime(index)) {
    return nullptr;
  }
  auto *sub_table = open_sub_table();
  if (sub_table != nullptr) {
    return sub_table;
  }

  release_index_lock();
  if (!index->is_corrupted()) {
    ib::warn() << "Vector index marked corrupted. " << index->name()
               << " index id: " << index->id;
    dict_set_corrupted(index);
  }
  mark_unusable_if_needed(index);
  return nullptr;
}

void VectorIndexInfo::mark_ready() {
  ut_ad(m_index != nullptr);
  ut_ad(m_index->state() == INDEX_PENDING_BUILD ||
        m_index->state() == INDEX_PENDING_LOAD);
  ut_ad(m_sub_table_id != 0);

  // Here is the only place where we break the memory management rule
  // when the partitioner memory has already been allocated through training
  // but we just mark it right now.
  // It is a lesser-evil trade-off. We register this index before it is
  // READY_TO_USE since we want to be able to see if in i_s
  rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);

  index_registry->release_memory(m_index->training_memory_size());
  [[maybe_unused]] auto result = index_registry->request_memory(*this);

  // We hold the X-latch of the memory region, and released the training
  // memory first to make room. The index memory request cannot fail
  ut_ad(result);

  m_index->set_state(INDEX_READY_TO_USE);
  rw_lock_x_unlock(&m_latch);
}

VectorIndexStats VectorIndexInfo::fill_i_s_info() const {
  VectorIndexStats info;
  if (m_index == nullptr) {
    return info;
  }
  m_index->fill_i_s_info(info);
  uint64_t queries = m_queries;
  uint64_t mutations = m_mutations;
  uint64_t tree_size = this->tree_size();
  // Exercise both the statistics snapshot and SQL field widths without
  // changing live counters or allocating a multi-gigabyte partitioner.
  DBUG_EXECUTE_IF("ivf_aux_table_i_s_large_stats", {
    queries = uint64_t{1} << 32;
    mutations = queries + 1;
    tree_size = queries + 2;
  });
  info.queries_ = queries;
  info.mutations_ = mutations;
  info.tree_size_ = tree_size;
  return info;
}

IndexRegistry::IndexRegistry(size_t total_mem)
    : m_index_memory(0), m_training_memory(0), m_total_memory(total_mem) {
  rw_lock_create(vector_index_registry_key, &m_latch,
                 LATCH_ID_VECTOR_INDEX_REGISTRY);
  if (!srv_vector_tab_mem_regulation) {
    m_quota_enabled.store(false);
  }
}

IndexRegistry::~IndexRegistry() {
  if (UT_LIST_GET_LEN(m_indexes) != 0) {
    ib::error() << "Vector registry is not empty: size: "
                << UT_LIST_GET_LEN(m_indexes);
  }

  rw_lock_free(&m_latch);
}

void IndexRegistry::i_s_info(std::vector<VectorIndexStats> &vector_info) {
  vector_info.clear();
  rw_lock_s_lock(&m_latch, UT_LOCATION_HERE);
  for (const auto *index_info : m_indexes) {
    vector_info.push_back(index_info->fill_i_s_info());
  }
  rw_lock_s_unlock(&m_latch);
}

void IndexRegistry::i_s_memory_info(VectorIndexMemoryInfo &info) {
  rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);
  info.disabled_ = !m_quota_enabled.load();
  info.total_memory_ = m_total_memory;
  info.index_memory_ = m_index_memory.load();
  info.training_memory_ = m_training_memory.load();
  for (const auto *index_info : m_indexes) {
    if (index_info->is_ready()) {
      info.num_loaded_indexes_++;
    }
  }
  rw_lock_x_unlock(&m_latch);
}

bool IndexRegistry::request_memory(const VectorIndexInfo &requester) {
  // this call is entered when the requester is X-latched by the caller
  ut_ad(rw_lock_own(&requester.m_latch, RW_LOCK_X));

  ut_ad(requester.is_available() ||
        // this exception is only for the newly built index, when the it
        // has already loaded the partitioner before requesting memory
        requester.index()->state() == INDEX_PENDING_BUILD);

  auto requested = requester.tree_size();
  DBUG_EXECUTE_IF("vector_mem_mgmt_test", requested = m_fake_index_size;);
  if (!m_quota_enabled.load()) {
    m_index_memory.fetch_add(requested);
    return true;
  }

  rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);
  const bool reserved = make_room(requested, &requester);
  if (reserved) {
    m_index_memory.fetch_add(requested);
  }

  if (!reserved) {
    ib::warn() << "Failed to allocate memory for index: " << requested << ", "
               << *this;
  }

  rw_lock_x_unlock(&m_latch);
  return reserved;
}

bool IndexRegistry::request_memory(size_t size) {
  DBUG_EXECUTE_IF("vector_mem_mgmt_test", size = m_fake_training_size;);

  if (!m_quota_enabled.load()) {
    m_training_memory.fetch_add(size);
    return true;
  }

  rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);

  const bool allocated = make_room(size, nullptr);
  if (allocated) {
    m_training_memory.fetch_add(size);
  }

  if (!allocated) {
    ib::warn() << "Failed to allocate memory for training: " << size << ", "
               << *this;
  }

  rw_lock_x_unlock(&m_latch);
  return allocated;
}

void IndexRegistry::release_memory(const VectorIndexInfo &donor) {
  // make sure the caller had acquired X-latch on its own index
  ut_ad(rw_lock_own(&donor.m_latch, RW_LOCK_X));

  auto size = donor.tree_size();
  DBUG_EXECUTE_IF("vector_mem_mgmt_test", size = m_fake_index_size;);

  release_bytes(m_index_memory, size);
}

void IndexRegistry::release_memory(size_t size) {
  DBUG_EXECUTE_IF("vector_mem_mgmt_test", size = m_fake_training_size;);

  // add a 10 second sleep to simulate long running build
  DBUG_EXECUTE_IF("vector_mem_mgmt_test",
                  { std::this_thread::sleep_for(std::chrono::seconds(10)); });

  release_bytes(m_training_memory, size);
}

void IndexRegistry::release_bytes(std::atomic<size_t> &counter, size_t bytes) {
  const bool enforce = m_quota_enabled.load();
  if (enforce) {
    rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);
  }
  const auto previous = counter.fetch_sub(bytes);
  ut_a(previous >= bytes);
  if (enforce) {
    rw_lock_x_unlock(&m_latch);
  }
}

bool IndexRegistry::make_room(size_t bytes_to_reserve,
                              const VectorIndexInfo *requester,
                              std::optional<size_t> new_limit) {
  ut_ad(rw_lock_own(&m_latch, RW_LOCK_X));
  ut_ad(!new_limit || (bytes_to_reserve == 0 && requester == nullptr));
  enum class Room { available, evict, impossible };
  const auto room = [&]() {
    // Enforcement may have been disabled while waiting for registry or victim
    // X.
    if (!m_quota_enabled.load()) {
      return Room::available;
    }
    const auto limit = new_limit.value_or(m_total_memory);
    const auto training = m_training_memory.load();
    if (training > limit || bytes_to_reserve > limit - training) {
      return Room::impossible;
    }
    const size_t training_limit = m_total_memory * m_training_memory_ratio;
    if (requester == nullptr && !new_limit &&
        training + bytes_to_reserve > training_limit) {
      return Room::impossible;
    }
    return m_index_memory.load() <= limit - training - bytes_to_reserve
               ? Room::available
               : Room::evict;
  };

  for (;;) {
    const auto needed = room();
    if (needed != Room::evict) {
      return needed == Room::available;
    }

    std::shared_ptr<VectorIndexInfo> victim;
    for (auto *info : m_indexes) {
      if (info->is_ready()) {
        victim = info->shared_from_this();
        break;
      }
    }
    if (!victim) {
      return false;
    }

    {
#ifdef UNIV_DEBUG
      std::optional<Scoped_vector_eviction_wait> wait;
      if (requester != nullptr) {
        wait.emplace(*requester, *victim);
      }
#endif
      rw_lock_x_unlock(&m_latch);
      DEBUG_SYNC_C("vector_eviction_before_victim_x");
      ut_ad(requester != victim.get());
      rw_lock_x_lock(&victim->m_latch, UT_LOCATION_HERE);
    }
    rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);
    // DROP, another eviction or a reservation can win the registry latch
    // during the wait. Only deflate a still-charged runtime we still need.
    if (is_registered(*victim) && victim->is_ready() && room() == Room::evict) {
      auto size = victim->tree_size();
      ut_a(size > 0);
      DBUG_EXECUTE_IF("vector_mem_mgmt_test", size = m_fake_index_size;);
      victim->index()->set_state(INDEX_PENDING_LOAD);
      ut_a(m_index_memory.load() >= size);
      m_index_memory.fetch_sub(size);
      UT_LIST_REMOVE(m_indexes, victim.get());
      UT_LIST_ADD_LAST(m_indexes, victim.get());
    }
    rw_lock_x_unlock(&victim->m_latch);
  }
}

void IndexRegistry::update_max_mem_size() {
  if (!m_quota_enabled.load()) {
    return;
  }

  rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);
  auto new_limit = srv_vector_tab_max_mem_size;
  if (make_room(0, nullptr, new_limit)) {
    m_total_memory = new_limit;
    rw_lock_x_unlock(&m_latch);
    return;
  }

  /* We failed to deflate enough indexes to make room for the new limit. Reset
  the limit to the old value. */
  srv_vector_tab_max_mem_size = m_total_memory;
  rw_lock_x_unlock(&m_latch);

  auto thd = current_thd;
  push_warning_printf(thd, Sql_condition::SL_WARNING, ER_WRONG_ARGUMENTS,
                      "Unable to update innodb_vector_tab_max_mem_size to %lu",
                      new_limit);
  push_warning_printf(thd, Sql_condition::SL_WARNING, ER_WRONG_ARGUMENTS,
                      "innodb_vector_tab_max_mem_size set to %lu",
                      m_total_memory);
}

void update_vector_max_mem_size() {
  // Startup option parsing can precede the registry's creation.
  if (!index_registry) {
    return;
  }
  ut_a(index_registry != nullptr);
  index_registry->update_max_mem_size();
}

bool process_dd_indexes_rec(mem_heap_t *heap, const rec_t *rec,
                            const dict_index_t **index, MDL_ticket **mdl,
                            dict_table_t *dd_indexes, mtr_t *mtr) {
  ulint len;
  const byte *field;
  space_index_t index_id;
  uint32_t space_id;
  uint64_t table_id;

  *index = nullptr;

  ut_ad(!rec_get_deleted_flag(rec, dict_table_is_comp(dd_indexes)));

  ulint *offsets = rec_get_offsets(rec, dd_indexes->first_index(), nullptr,
                                   ULINT_UNDEFINED, UT_LOCATION_HERE, &heap);

  const dd::Object_table &dd_object_table = dd::get_dd_table<dd::Index>();

  field =
      rec_get_nth_field(nullptr, rec, offsets,
                        dd_object_table.field_number("FIELD_ENGINE") + 2, &len);

  /* If "engine" field is not "innodb", return. */
  if (len != 6 || memcmp(field, "InnoDB", 6) != 0) {
    mtr_commit(mtr);
    return false;
  }

  /* Get the se_private_data field. */
  field = (const byte *)rec_get_nth_field(
      nullptr, rec, offsets,
      dd_object_table.field_number("FIELD_SE_PRIVATE_DATA") + 2, &len);

  if (len == 0 || len == UNIV_SQL_NULL) {
    mtr_commit(mtr);
    return false;
  }

  /* Only process vector indexes. */
  dd::String_type prop(reinterpret_cast<const char *>(field), len);
  dd::Properties *p = dd::Properties::parse_properties(prop);
  if (!p || !p->exists("ivf_aux_table_version")) {
    if (p) {
      delete p;
    }
    mtr_commit(mtr);
    return false;
  }

  if (p->get(dd_index_key_strings[DD_INDEX_ID], &index_id)) {
    delete p;
    mtr_commit(mtr);
    return false;
  }

  /* Get the tablespace id. */
  if (p->get(dd_index_key_strings[DD_INDEX_SPACE_ID], &space_id)) {
    delete p;
    mtr_commit(mtr);
    return false;
  }

  /* Load the table and get the index. */
  if (!p->exists(dd_index_key_strings[DD_TABLE_ID])) {
    delete p;
    mtr_commit(mtr);
    return false;
  }

  if (p->get(dd_index_key_strings[DD_TABLE_ID], &table_id)) {
    delete p;
    mtr_commit(mtr);
    return false;
  }

  /* Load the table and get the index. */
  THD *thd = current_thd;
  dict_table_t *table;

  mtr_commit(mtr);
  table = dd_table_open_on_id(table_id, thd, mdl, true, true);
  if (!table) {
    delete p;
    return false;
  }

  for (const dict_index_t *t_index = table->first_index(); t_index != nullptr;
       t_index = t_index->next()) {
    if (t_index->space == space_id && t_index->id == index_id) {
      *index = t_index;
    }
  }

  if (*index == nullptr) {
    dd_table_close(table, thd, mdl);
    delete p;
    return false;
  }

  delete p;
  ut_ad(is_table_index(*index));
  return true;
}

dberr_t init_vector_index_registry() {
  ut_a(index_registry == nullptr);

  size_t mem_limit = srv_vector_tab_max_mem_size;
  DBUG_EXECUTE_IF("vector_mem_mgmt_test",
                  mem_limit = IndexRegistry::m_fake_total_memory;);

  index_registry = std::make_unique<IndexRegistry>(mem_limit);
  ut_a(index_registry);
  DBUG_EXECUTE_IF("vector_tab_startup_fail_after_registry", {
    ib::info()
        << "Injected vector backend startup failure inside IVF_AUX_TABLE";
    return DB_ERROR;
  });
  return DB_SUCCESS;
}

void disable_vector_index_memory_regulator() {
  if (!index_registry) {
    return;
  }
  ut_a(index_registry != nullptr);
  index_registry->disable_memory_regulator();
}

void abort_index_registry() { index_registry.reset(); }

void shutdown_index_registry() {
  if (opt_initialize) {
    ut_ad(index_registry == nullptr);
    return;
  }

  index_registry.reset();
  ut_a(index_registry == nullptr);
}

} /* namespace ib_vector */
