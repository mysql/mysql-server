/*****************************************************************************
Copyright (c) 2026, Oracle and/or its affiliates.
*****************************************************************************/

#include "vector0tab.h"
#ifndef UNIV_HOTBACKUP
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <set>
#include <span>
#include <string>
#include "current_thd.h"
#include "debug_sync.h"
#include "dict0dd.h"
#include "dict0dict.h"
#include "ha_prototypes.h"
#include "kmeans0searcher.h"
#include "kmeans0table.h"
#include "my_byteorder.h"
#include "my_sys.h"
#include "mysqld_error.h"
#include "que0que.h"
#include "read0mvcc_interface.h"
#include "scope_guard.h"
#include "sql/dd/properties.h"
#include "sql/field.h"
#include "sql/key.h"
#include "sql/key_spec.h"
#include "sql/sql_class.h"
#include "sql/table.h"
#include "srv0srv.h"
#include "trx0sys.h"
#include "trx0trx.h"
#include "vector0common.h"
#include "vector0dd.h"
#include "vector0pk.h"
#include "vector0subtable.h"
#include "vector0tab_service.h"
#include "vector0vector.h"

// Controls specific to the auxiliary-table vector backend.
ulong srv_vector_tab_max_mem_size = 1024UL * 1024 * 1024;
bool srv_vector_tab_test_mode = false;

namespace {

/** IVF_AUX_TABLE owns ordinary auxiliary-table rows. Their row operations
create native undo records in the foreground transaction; base-row undo/purge
must never apply a second inverse operation to the same auxiliary rows. */
class innobase_vector_ivf_aux_table_index final : public innobase_vector_index {
 public:
  explicit innobase_vector_ivf_aux_table_index(
      dict_index_t *index, const innobase_vector_metadata &definition)
      : innobase_vector_index(index, definition) {}

  std::shared_ptr<ib_vector::VectorIndexInfo> &info() { return m_info; }
  const std::shared_ptr<ib_vector::VectorIndexInfo> &info() const {
    return m_info;
  }
  bool needs_vector_ordering_undo() const override { return false; }
  bool update_requires_new_vector(
      const innobase_vector_update_fields &fields) const override {
    return fields.vector_updated;
  }
  bool supports_truncate() const override { return false; }
  bool supports_cross_schema_rename() const override { return false; }
  bool skip_dml_when_corrupt() const override { return true; }
  void on_index_renamed() const override {
    auto *index = owner();
    if (m_info && m_info->index()) {
      m_info->index()->set_name(index->name());
    }
  }
  void on_table_renamed() const override {
    auto *index = owner();
    auto *table = index->table;
    if (m_info && m_info->index()) {
      m_info->index()->set_base_table_name(table->name.m_name);
    }
  }

  bool prepare_build(trx_t *) const override;
  void abort_build() const noexcept override;
  bool open_from_dd(const dd::Properties &) const override;
  void on_index_open_complete() const override {
    auto *index = owner();
    ut_ad(dict_sys_mutex_own());
    ut_ad(m_info && m_info->index());
    // Dynamic metadata has been restored. Until we publish this descriptor,
    // the dictionary mutex excludes table users and the registry cannot see it.
    // Reconcile corruption here while the partitioner is still unloaded.
    auto &runtime = *m_info->index();
    if (runtime.state() == ib_vector::INDEX_NOT_USABLE) {
      // A DD read error left a placeholder. Persist the flag on the winner.
      if (!index->is_corrupted()) {
        ib::warn() << "Vector index marked corrupted. " << index->name()
                   << " index id: " << index->id;
        dict_set_corrupted(index);
      }
    } else {
      ut_ad(runtime.state() == ib_vector::INDEX_PENDING_LOAD);
      if (index->is_corrupted()) {
        runtime.set_unusable();
      }
    }
    ib_vector::index_registry->register_persistent_index(*m_info);
  }
  void set_storage_dd_properties(dd::Properties *) const override;
  void set_effective_dd_options(dd::Properties *) const override;
  bool create_empty_index(trx_t *) const override;
  bool finish_build(trx_t *, bool) const override { return false; }
  bool drop_index(trx_t *, bool) const override;
  void on_index_free() const noexcept override {
    if (m_info && ib_vector::index_registry) {
      ib_vector::index_registry->unregister_persistent_index(*m_info);
    }
  }

  bool uses_own_build_scan() const override { return true; }
  dberr_t build_with_scan(const innobase_vector_build_context &) const override;
  // This backend consumes no common build entries; its two auxiliary B-trees
  // use Google's parallel scan/sort/bulk-load path in build_with_scan().
  bool append_build_entry(const dtuple_t *) const override { return false; }

  innobase_vector_op_result insert_entry(
      const dtuple_t *entry, const innobase_vector_mutation_context &,
      const innobase_vector_write_context &execution) const override {
    return mutate(nullptr, entry, {true, true}, execution);
  }

  innobase_vector_op_result delete_entry(
      const innobase_vector_entry_reference &entry,
      const innobase_vector_mutation_context &,
      const innobase_vector_write_context &execution) const override {
    return mutate(entry.key, nullptr, {false, false}, execution);
  }

  innobase_vector_op_result update_entry(
      const innobase_vector_entry_reference &old_entry,
      const dtuple_t *new_entry, const innobase_vector_mutation_context &,
      const innobase_vector_mutation_context &,
      const innobase_vector_update_fields &fields,
      const innobase_vector_write_context &execution) const override {
    return mutate(old_entry.key, new_entry, fields, execution);
  }

  innobase_vector_op_result rollback_insert(
      const dtuple_t *,
      const innobase_vector_mutation_context &) const override {
    // Ordinary auxiliary-row undo already reverses insert/delete changes.
    return innobase_vector_op_result::SUCCESS;
  }

  innobase_vector_op_result rollback_delete(
      const dtuple_t *,
      const innobase_vector_mutation_context &) const override {
    // Ordinary auxiliary-row undo already reverses insert/delete changes.
    return innobase_vector_op_result::SUCCESS;
  }

  innobase_vector_op_result rollback_update(
      const dtuple_t *, const dtuple_t *,
      const innobase_vector_mutation_context &) const override {
    // The auxiliary update has its own native before-image and undo record.
    return innobase_vector_op_result::SUCCESS;
  }

  innobase_vector_op_result purge_deleted_entry(
      const dtuple_t *,
      const innobase_vector_mutation_context &) const override {
    // Auxiliary-table purge owns retirement of auxiliary record versions.
    return innobase_vector_op_result::SUCCESS;
  }

  dberr_t check_index(trx_t *, bool, size_t, uint64_t) const override;
#ifdef UNIV_DEBUG
  bool debug_validate() const override;
#endif
  bool begin_scan(const unsigned char *, uint32_t,
                  const innobase_vector_search_request &,
                  innobase_vector_query_cursor *,
                  const innobase_vector_scan_context &) const override;

 private:
  std::shared_ptr<ib_vector::VectorIndexInfo> m_info;

  innobase_vector_op_result mutate(
      const dtuple_t *old_entry, const dtuple_t *new_entry,
      const innobase_vector_update_fields &fields,
      const innobase_vector_write_context &execution) const try {
    auto *index = owner();
    if (execution.thr == nullptr || index == nullptr || m_info == nullptr) {
      return innobase_vector_op_result::ERROR;
    }
    const auto implementation = m_info->index();
    if (!implementation) {
      return innobase_vector_op_result::CORRUPTION;
    }
    ib_vector::KMeansTable writer(implementation.get(), execution.thr, nullptr);
    const auto error = writer.mutate(index, old_entry, new_entry, fields);
    if (error == DB_SUCCESS) {
      return innobase_vector_op_result::SUCCESS;
    }
    // Google's foreground path permits base-row DML after a failed load has
    // disabled the vector index. No auxiliary mutation was started in this
    // case.
    if (error == DB_VEC_INDEX_LOAD_FAILED && index->is_corrupted()) {
      return innobase_vector_op_result::SUCCESS;
    }
    thr_get_trx(execution.thr)->error_state = error;
    return innobase_vector_op_result::ERROR;
  } catch (const std::bad_alloc &) {
    if (execution.thr != nullptr) {
      thr_get_trx(execution.thr)->error_state = DB_OUT_OF_MEMORY;
    }
    return innobase_vector_op_result::ERROR;
  }
};

class innobase_vector_ivf_aux_table_backend_impl final
    : public innobase_vector_backend {
 public:
  bool validate_dd_definition(const dd::Index &index,
                              const KEY *key) const override {
    return innobase_vector_validate_ivf_key_options(index, key, *this);
  }

  dberr_t on_startup() const override {
    return ib_vector::init_vector_index_registry();
  }
  void on_shutdown() const override { ib_vector::shutdown_index_registry(); }
  void on_failed_startup() const override { ib_vector::abort_index_registry(); }
  enum_vector_index_algorithm algorithm_id() const override {
    return VECTOR_INDEX_ALGORITHM_IVF_AUX_TABLE;
  }
  const char *algorithm_name() const override { return "ivf_aux_table"; }
  bool supports_table_rebuild() const override { return false; }
  innobase_vector_index *create_index_state(
      dict_index_t *index,
      const innobase_vector_metadata &definition) const override {
    return new innobase_vector_ivf_aux_table_index(index, definition);
  }
  /** Only descriptor options cross the SQL/DD boundary. Google's training,
  quantization and adaptive partition-count defaults remain backend-owned. */
  bool prepare_ddl_key(THD *, const KEY_CREATE_INFO &, KEY *) const override;
  bool fill_metadata_from_key(const KEY *,
                              innobase_vector_metadata *) const override;
};

/** Own all search state for one common cursor. Runtime protection is needed
only while preparing scoring data or selecting centroid IDs. No evictable
partitioner or quantization storage is borrowed while scanning postings or
returning rows to Server. SQL/MDL and the auxiliary handle protect the logical
index/table lifetime independently of the disposable runtime cache. */
class ivf_aux_table_scan final : public innobase_vector_scan_source {
 public:
  ivf_aux_table_scan(dict_index_t *index, trx_t *trx,
                     const innobase_vector_search_request &options)
      : m_logical(index),
        m_info(ib_vector::tab_index_info(index)),
        m_trx(trx),
        m_capacity(innobase_vector_ivf_capacity(
            options, options.own_row_changes_upper_bound)) {
    m_options.num_leaves_to_search =
        static_cast<int>(std::min<uint32_t>(options.tuning.n_probes, INT_MAX));
    m_max_probes = std::min<uint32_t>(options.tuning.max_probes, INT_MAX);
    m_expansion_limit = options.tuning.max_expansion_postings;
    m_options.candidate_capacity = m_capacity.value_or(0);
    m_options.parallel_search = options.tuning.parallel_search;
    m_options.parallel_read_threads = options.tuning.parallel_read_threads;
  }

  ~ivf_aux_table_scan() override {
    if (m_auxiliary != nullptr) {
      m_info->close_sub_table(m_auxiliary);
    }
  }

  bool initialize(const unsigned char *bytes, uint32_t length) {
    // Retaining the descriptor does not protect its evictable contents.
    // All runtime access below is covered by the short scan pin.
    const auto index = m_info->index();
    if (!index || length == 0 || length % sizeof(float)) {
      return false;
    }
    if (length != m_logical->vector_index->metadata().byte_length()) {
      return false;
    }
    if (!m_capacity || *m_capacity == 0 || *m_capacity > SIZE_MAX ||
        m_max_probes == 0) {
      return false;
    }
    ib_vector::Vector query(length / sizeof(float));
    for (size_t i = 0; i < query.size(); ++i) {
      query[i] = float4get(bytes + i * sizeof(float));
      if (!std::isfinite(query[i])) {
        return false;
      }
    }
    m_centroid_query =
        kmeans_wrapper::CreateDatapointFromPtr(query.data(), query.size());
    m_auxiliary = m_info->load_index_and_open_sub_table(m_logical);
    if (!m_auxiliary) {
      return false;
    }
    ut_d(index->debug_enter_scan());
    const auto release = create_scope_guard([&] {
      ut_d(index->debug_leave_scan());
      m_info->release_index_lock();
    });
    // When expansion is allowed, cache a second group of centroid IDs.
    // Posting scans still consume one group at a time; only a continuation
    // beyond the cached groups needs another centroid search.
    const auto result =
        index->prepare_search(m_centroid_query, m_posting_query, m_parameters,
                              m_options.num_leaves_to_search, m_max_probes,
                              m_cached_part_ids, m_expansion_limit != 0);
    if (result == ib_vector::INDEX_EMPTY) {
      m_done = true;
    } else if (result != ib_vector::SUCCESS) {
      return false;
    }
    if (m_expansion_limit == 0 ||
        m_cached_part_ids.size() >=
            static_cast<size_t>(m_parameters.partitions)) {
      m_centroid_query.reset();
    }
    m_info->inc_queries();
    return true;
  }

  innobase_vector_scan_result next_candidate(dtuple_t *key,
                                             double *score) override {
    // The caller can reject proposals before reaching Server's filter/sort
    // cancellation checks. Keep cached delivery interruptible independently
    // of LIMIT, group size and whether the clustered lookup takes a shortcut.
    if (trx_is_interrupted(m_trx)) {
      return innobase_vector_scan_result::ERROR;
    }
    DBUG_EXECUTE_IF("vector_tab_fail_after_candidate", {
      if (m_next != 0) {
        return innobase_vector_scan_result::ERROR;
      }
    });
    while (m_next == m_candidates.size()) {
      const auto result = refill();
      if (result != innobase_vector_scan_result::READY) {
        return result;
      }
    }
    const auto &candidate = m_candidates[m_next++];
    if (!ib_vector::pk_bytes_to_tuple_view(
            candidate.first, m_logical->table->first_index(), key)) {
      return innobase_vector_scan_result::ERROR;
    }
    *score = candidate.second;
    return innobase_vector_scan_result::READY;
  }

  innobase_vector_scan_result refill() try {
    m_candidates.clear();
    m_next = 0;
    if (m_done) {
      return innobase_vector_scan_result::END;
    }
    // One next_candidate() call may traverse several empty groups, so keep
    // this check as well as the one at the entry to cached delivery.
    if (trx_is_interrupted(m_trx)) {
      return innobase_vector_scan_result::ERROR;
    }
    if (!m_first) {
      if (m_overflowed || m_expansion_postings >= m_expansion_limit) {
        return finish();
      }
      if (m_centroid_query && m_next_part == m_cached_part_ids.size() &&
          !cache_remaining_parts()) {
        return innobase_vector_scan_result::ERROR;
      }
    }
    if (m_next_part == m_cached_part_ids.size()) {
      return finish();
    }
    const auto count = std::min<size_t>(m_options.num_leaves_to_search,
                                        m_cached_part_ids.size() - m_next_part);
    const auto parts =
        std::span<const ib_vector::PartitionIdT>(m_cached_part_ids)
            .subspan(m_next_part, count);
    m_next_part += count;
    const bool expansion = !m_first;
    m_first = false;
    // No runtime latch crosses the posting scan. Workers borrow only this
    // cursor's prepared query/scalars and centroid IDs and join before the
    // searcher returns. In particular, a nested ANN may evict this runtime.
    DEBUG_SYNC_C("vector_tab_before_unpinned_posting_scan");
    ib_vector::KMeansSearcher searcher(
        m_parameters, m_posting_query, parts, m_options.candidate_capacity,
        m_auxiliary->first_index(), m_trx, m_options.parallel_search,
        m_options.parallel_read_threads);
    auto error = searcher.get_neighbors(m_candidates);
    m_overflowed = searcher.considered() > m_options.candidate_capacity;
    if (expansion) {
      // Only whether the threshold has been reached matters. Saturation also
      // avoids overflow; an admitted group is always scanned to completion.
      m_expansion_postings += std::min(m_expansion_limit - m_expansion_postings,
                                       searcher.examined());
    }
    // Alternate empty and singleton posting groups for the sparse-stream
    // test. Delivering cached candidates must not advance this pattern.
    DBUG_EXECUTE_IF("vector_stream_query_simulate_sparse_partitions", {
      if (m_sparse_group_empty) {
        m_candidates.clear();
        error = DB_VEC_INDEX_NOT_ENOUGH_DATA;
      } else if (!m_candidates.empty()) {
        m_candidates.erase(m_candidates.begin(), m_candidates.end() - 1);
      }
      m_sparse_group_empty = !m_sparse_group_empty;
    });
    if (error != DB_SUCCESS && error != DB_VEC_INDEX_NOT_ENOUGH_DATA) {
      m_candidates.clear();
      return innobase_vector_scan_result::ERROR;
    }
    // Overflow/work limits gate the next group, not delivery of this group's
    // candidates. SQL may stop earlier after collecting enough survivors.
    DBUG_EXECUTE_IF("vector_tab_fail_after_refill",
                    return innobase_vector_scan_result::ERROR;);
    return innobase_vector_scan_result::READY;
  } catch (const std::bad_alloc &) {
    m_candidates.clear();
    return innobase_vector_scan_result::ERROR;
  }

 private:
  bool cache_remaining_parts() {
    ut_ad(m_centroid_query && !m_first &&
          m_next_part == m_cached_part_ids.size());
    ib_vector::Partitions remaining;
    if (!m_cached_part_ids.empty()) {
      // SQL/MDL protects the logical index, but its runtime may have been
      // evicted while the caller consumed the cached groups' candidates.
      // Reload the persisted partitioner, never retrain it. The query owns
      // its normalized coordinates independently of the evictable runtime.
      DEBUG_SYNC_C("vector_tab_before_continuation_reload");
      if (!m_info->acquire_runtime(m_logical)) {
        return false;
      }
      const auto index = m_info->index();
      const auto release =
          create_scope_guard([&] { m_info->release_index_lock(); });
      if (!index) {
        return false;
      }
      ut_d(index->debug_enter_scan());
      const auto leave =
          create_scope_guard([&] { ut_d(index->debug_leave_scan()); });
      DBUG_EXECUTE_IF("vector_tab_fail_continuation_reload", return false;);
      if (index->search_partitions(m_centroid_query.get(), remaining,
                                   m_parameters.partitions) !=
          ib_vector::SUCCESS) {
        return false;
      }
    }
    // The cache still contains exactly the scanned groups' IDs. A Top-N result
    // need not be a prefix of the full order, particularly at equal distances.
    // Exclude the IDs actually scanned so no list is visited twice. Both the
    // posting workers and candidate delivery have finished before this change.
    std::sort(m_cached_part_ids.begin(), m_cached_part_ids.end());
    remaining.erase(std::remove_if(remaining.begin(), remaining.end(),
                                   [&](auto id) {
                                     return std::binary_search(
                                         m_cached_part_ids.begin(),
                                         m_cached_part_ids.end(), id);
                                   }),
                    remaining.end());
    m_cached_part_ids = std::move(remaining);
    m_next_part = 0;
    m_centroid_query.reset();
    return true;
  }

  innobase_vector_scan_result finish() {
    m_done = true;
    return innobase_vector_scan_result::END;
  }

  dict_index_t *m_logical;
  std::shared_ptr<ib_vector::VectorIndexInfo> m_info;
  trx_t *m_trx;
  const std::optional<uint64_t> m_capacity;
  dict_table_t *m_auxiliary{nullptr};
  /** Cursor-owned normalized query for centroid selection, without the
  quantization rescaling used for posting scores. Non-null while the remaining
  centroid order has not been requested and expansion may need it. Discarded
  after that request, or at initialization if expansion is disabled or the
  initial cache already contains every centroid. */
  ib_vector::VectorDatapoint m_centroid_query;
  /** Deep copy of the normalized query, rescaled once for scoring quantized
  postings. This still contains floating-point coordinates, not SQ8 bytes.
  Every posting group uses this representation. Centroid selection instead
  uses m_centroid_query. The L2 norm saved in m_parameters is
  computed before rescaling. Workers borrow this data until they have joined. */
  ib_vector::VectorDatapoint m_posting_query;
  ib_vector::KMeansSearchParameters m_parameters;
  ib_vector::VectorSearchOptions m_options{};
  /** Cursor-owned ordered centroid IDs. Initially caches one group, or two
  when expansion is allowed. After these groups drain, an allowed continuation
  replaces the cache with the full order excluding all IDs already scanned.
  Groups consume slices without changing the array. Hierarchical
  routing can return fewer IDs than the total number of centroids. Storage
  stays stable until the posting workers borrowing a slice have joined.
  No centroid coordinates or evictable partitioner buffers are retained. */
  ib_vector::Partitions m_cached_part_ids;

  /** Offset of the first centroid ID not yet assigned to a posting group. */
  size_t m_next_part{0};
  /** One sorted posting group's owned keys/scores. Consumed entries remain
  until the group is drained. A returned key view remains valid until the
  next next_candidate() call, including across clustered lookup retries. */
  ib_vector::Neighbors m_candidates;
  size_t m_next{0};
#ifndef DBUG_OFF
  bool m_sparse_group_empty{true};
#endif
  uint32_t m_max_probes{0};
  uint64_t m_expansion_limit{0};
  uint64_t m_expansion_postings{0};
  bool m_overflowed{false};
  bool m_first{true};
  bool m_done{false};
};

bool innobase_vector_ivf_aux_table_index::begin_scan(
    const unsigned char *query, uint32_t length,
    const innobase_vector_search_request &options,
    innobase_vector_query_cursor *cursor,
    const innobase_vector_scan_context &execution) const try {
  auto *index = owner();
  auto *table = owner()->table;
  if (!table || !index || index->table != table || !query || !cursor ||
      !m_info || options.limit == 0 || !execution.trx || !execution.read_view ||
      execution.trx->read_view != execution.read_view ||
      !trx_sys->mvcc->is_view_open(execution.trx->read_view)) {
    return false;
  }
  auto source = std::make_unique<ivf_aux_table_scan>(
      const_cast<dict_index_t *>(index), execution.trx, options);
  if (!source->initialize(query, length)) {
    return false;
  }
  if (source->refill() == innobase_vector_scan_result::ERROR) {
    return false;
  }
  cursor->source = std::move(source);
  return true;
} catch (const std::bad_alloc &) {
  return false;
}

/** Initialize only this descriptor's disposable runtime state. */
bool initialize_index_runtime(dict_index_t *index) {
  if (!index || !index->table || index->n_fields == 0) {
    return false;
  }
  const auto bytes = index->vector_index->metadata().byte_length();
  if (bytes % sizeof(float) != 0 ||
      !ib_vector::valid_dimensions(bytes / sizeof(float))) {
    return false;
  }
  if (ib_vector::tab_index_info(index) == nullptr) {
    ib_vector::tab_index_info(index) =
        std::make_shared<ib_vector::VectorIndexInfo>();
  }
  return true;
}

bool innobase_vector_ivf_aux_table_index::prepare_build(trx_t *trx) const try {
  auto *index = owner();
  auto *table = owner()->table;
  ut_ad(!dict_sys_mutex_own());
  // The contribution rejected partitioned base tables before entering InnoDB.
  // Keep that backend restriction here: per-partition auxiliary DD/storage
  // ownership is not implemented.
  if (table != nullptr && dict_table_is_partition(table)) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "IVF_AUX_TABLE on a partitioned table");
    return false;
  }
  if (!initialize_index_runtime(index)) {
    return false;
  }
  if (m_info->sub_table_id() != 0) {
    return true;
  }
  if (!dict_table_is_file_per_table(table) || table->is_temporary() ||
      dict_tf_get_rec_format(table->flags) != REC_FORMAT_DYNAMIC) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "IVF_AUX_TABLE outside a persistent DYNAMIC file-per-table table");
    return false;
  }
  DBUG_EXECUTE_IF("vector_tab_before_prepare_crash", DBUG_SUICIDE(););
  auto *auxiliary = ib_vector::create_vector_index_sub_table(trx, index);
  if (auxiliary == nullptr) {
    return false;
  }
  m_info->set_sub_table_id(auxiliary->id);
  // As in Google's prepare phase, the DD objects belong to the surrounding
  // atomic DDL transaction. They must exist before bulk loading opens them.
  const auto error = ib_vector::create_vector_index_dd_sub_table(index);
  if (error != DB_SUCCESS) {
    trx->error_state = error;
    return false;
  }
  DBUG_EXECUTE_IF("vector_tab_after_auxiliary_crash", DBUG_SUICIDE(););
  dict_sys_mutex_enter();
  ib_vector::pin_vector_index_sub_table(index);
  dict_sys_mutex_exit();
  index->fill_dd = false;
  DBUG_EXECUTE_IF("vector_tab_prepare_crash", DBUG_SUICIDE(););
  DBUG_EXECUTE_IF("vector_tab_prepare_fail", {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "injected IVF_AUX_TABLE prepare failure");
    return false;
  });
  return true;
} catch (const std::bad_alloc &) {
  trx->error_state = DB_OUT_OF_MEMORY;
  return false;
}

void innobase_vector_ivf_aux_table_index::abort_build() const noexcept {
  ut_ad(dict_sys_mutex_own());
  if (!m_info || m_info->sub_table_id() == 0) {
    return;
  }
  // Use the exact auxiliary ID: an aborted replacement must never unpin the
  // published index's table. An absent cache entry needs no cleanup.
  auto *auxiliary = dd_table_open_on_id_in_mem(m_info->sub_table_id(), true);
  if (auxiliary == nullptr) {
    return;
  }
  if (!auxiliary->can_be_evicted) {
    dict_table_allow_eviction(auxiliary);
  }
  dd_table_close(auxiliary, nullptr, nullptr);
}

bool innobase_vector_ivf_aux_table_index::open_from_dd(
    const dd::Properties &metadata) const try {
  auto *index = owner();
  if (!initialize_index_runtime(index)) {
    return false;
  }
  m_info->read_from_dd(metadata, index);
  m_info->mark_unusable_if_needed(index, false);
  DEBUG_SYNC_C("ivf_aux_table_provisional_open");
  // Preserve Google's ability to open a table with an unusable vector index.
  // ANN/DML check the runtime state; ordinary access and DROP remain possible.
  return true;
} catch (const std::bad_alloc &) {
  my_error(ER_OUT_OF_RESOURCES, MYF(0));
  return false;
}

void innobase_vector_ivf_aux_table_index::set_storage_dd_properties(
    dd::Properties *properties) const {
  ut_ad(m_info != nullptr);
  m_info->write_to_dd(*properties, owner());
}

void innobase_vector_ivf_aux_table_index::set_effective_dd_options(
    dd::Properties *options) const {
  auto effective_options = this->metadata();
  ut_ad(m_info != nullptr);
  // The runtime config contains the count actually used by training, including
  // automatically chosen counts. Publish it instead of the provisional zero.
  if (effective_options.lists == 0) {
    ut_a(m_info->is_ready());
    effective_options.lists = m_info->index()->num_partitions();
  }
  innobase_vector_store_ivf_options(effective_options, options);
}

bool innobase_vector_ivf_aux_table_index::create_empty_index(trx_t *) const {
  my_error(ER_NOT_SUPPORTED_YET, MYF(0),
           "untrained IVF_AUX_TABLE creation; populate the table before CREATE "
           "INDEX");
  return false;
}

bool innobase_vector_ivf_aux_table_index::drop_index(trx_t *trx,
                                                     bool dict_locked) const {
  ut_ad(dict_sys_mutex_own() == dict_locked);
  auto *index = owner();
  auto *table = owner()->table;
  if (!m_info || m_info->sub_table_id() == 0) {
    return true;  // No auxiliary storage was created by a failed DDL.
  }
  if (!dict_locked) {
    dict_sys_mutex_enter();
  }
  const auto error = ib_vector::drop_vector_index_sub_table(table, index, trx);
  if (!dict_locked) {
    dict_sys_mutex_exit();
  }
  // Preserve the contribution's ability to drop an orphaned logical index.
  // The auxiliary helper already emits a warning for missing storage.
  if (error == DB_TABLE_NOT_FOUND) {
    return true;
  }
  if (error != DB_SUCCESS) {
    trx->error_state = error;
  }
  return error == DB_SUCCESS;
}

dberr_t innobase_vector_ivf_aux_table_index::check_index(
    trx_t *trx, bool quick, size_t max_threads,
    uint64_t visible_base_rows) const {
  auto *index = owner();
  if (!index || !trx || !trx->mysql_thd || !m_info) {
    return DB_ERROR;
  }
  auto *thd = trx->mysql_thd;
  const auto mark_corrupt = [&] {
    if (!index->is_corrupted()) {
      dict_set_corrupted(index);
    }
    m_info->mark_unusable_if_needed(index);
  };

  // Keep the contribution's structural check, timeout allowance and QUICK
  // behavior. The common caller must not interpret auxiliary rows as postings.
  if (!quick && !index->is_corrupted()) {
    srv_fatal_semaphore_wait_extend.fetch_add(1);
    const bool valid = ib_vector::validate_sub_table_index_btree(index, trx);
    srv_fatal_semaphore_wait_extend.fetch_sub(1);
    if (trx_is_interrupted(trx)) {
      return DB_INTERRUPTED;
    }
    if (!valid) {
      mark_corrupt();
      push_warning_printf(thd, Sql_condition::SL_WARNING, ER_NOT_KEYFILE,
                          "InnoDB: The B-tree of index %s is corrupted.",
                          index->name());
      return DB_CORRUPTION;
    }
  }
  if (!index->is_usable(trx)) {
    if (index->is_corrupted()) {
      push_warning_printf(thd, Sql_condition::SL_WARNING, HA_ERR_INDEX_CORRUPT,
                          "InnoDB: Index %s is marked as corrupted",
                          index->name());
      return DB_CORRUPTION;
    }
    push_warning_printf(
        thd, Sql_condition::SL_WARNING, HA_ERR_TABLE_DEF_CHANGED,
        "InnoDB: Insufficient history for index %s", index->name());
    return DB_SUCCESS;
  }

  ulint rows = visible_base_rows;
  const auto error =
      ib_vector::scan_sub_table_recs(index, trx, max_threads, true, &rows);
  if (error == DB_INTERRUPTED || trx_is_interrupted(trx)) {
    return DB_INTERRUPTED;
  }
  bool valid = error == DB_SUCCESS;
  if (!valid) {
    push_warning_printf(thd, Sql_condition::SL_WARNING, ER_NOT_KEYFILE,
                        "InnoDB: The vector index %s is corrupted.",
                        index->name());
  }
  // Google stores a NULL-vector row too, plus two model metadata rows.
  // This invariant belongs to IVF_AUX_TABLE, not the common vector interface.
  if (rows != visible_base_rows + 2) {
    push_warning_printf(thd, Sql_condition::SL_WARNING, ER_NOT_KEYFILE,
                        "InnoDB: Vector index '%-.200s' contains %lu"
                        " entries, should be %lu.",
                        index->name(), static_cast<ulong>(rows),
                        static_cast<ulong>(visible_base_rows + 2));
    valid = false;
  }
  if (!valid) {
    mark_corrupt();
  }
  return valid ? DB_SUCCESS : DB_CORRUPTION;
}

#ifdef UNIV_DEBUG
bool innobase_vector_ivf_aux_table_index::debug_validate() const {
  auto *index = owner();
  auto *table = owner()->table;
  if (!table || !index || index->table != table || !m_info || !current_thd) {
    return false;
  }
  return ib_vector::validate_sub_table_index_btree(
      index, check_trx_exists(current_thd));
}
#endif

/** Keep the contribution's primary-key contract local to IVF_AUX_TABLE. Other
backends may use different row-reference representations and limits. */
bool valid_tab_primary_key(const TABLE *table, const dict_table_t *dictionary) {
  auto reject = [](const char *detail) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), detail);
    return false;
  };
  if (table->s->primary_key == MAX_KEY ||
      std::strcmp(dictionary->first_index()->name(), "PRIMARY") != 0) {
    return reject("IVF_AUX_TABLE without an explicit primary key");
  }
  const auto &key = table->key_info[table->s->primary_key];
  size_t bytes = 0;
  for (uint i = 0; i < key.user_defined_key_parts; ++i) {
    const auto &part = key.key_part[i];
    const auto *field = part.field;
    // A prefix key stores only the indexed prefix, not the entire column.
    bytes += part.length;
    switch (field->real_type()) {
      case MYSQL_TYPE_TINY:
      case MYSQL_TYPE_SHORT:
      case MYSQL_TYPE_INT24:
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG:
      case MYSQL_TYPE_FLOAT:
      case MYSQL_TYPE_DOUBLE:
      case MYSQL_TYPE_DECIMAL:
      case MYSQL_TYPE_NEWDECIMAL:
      case MYSQL_TYPE_YEAR:
      case MYSQL_TYPE_TIME:
      case MYSQL_TYPE_TIME2:
      case MYSQL_TYPE_DATETIME:
      case MYSQL_TYPE_DATETIME2:
      case MYSQL_TYPE_TIMESTAMP:
      case MYSQL_TYPE_TIMESTAMP2:
      case MYSQL_TYPE_DATE:
      case MYSQL_TYPE_NEWDATE:
      case MYSQL_TYPE_ENUM:
      case MYSQL_TYPE_SET:
      case MYSQL_TYPE_VAR_STRING:
        break;
      case MYSQL_TYPE_STRING:
      case MYSQL_TYPE_VARCHAR:
        if (field->charset() == &my_charset_bin) {
          return reject(
              "IVF_AUX_TABLE with a BINARY or VARBINARY primary-key part");
        }
        break;
      default:
        return reject("IVF_AUX_TABLE with this primary-key data type");
    }
  }
  // Leave space in the auxiliary key for partition_id and PK length markers.
  if (bytes > 3000) {
    return reject("IVF_AUX_TABLE with a primary key longer than 3000 bytes");
  }
  return true;
}

dberr_t innobase_vector_ivf_aux_table_index::build_with_scan(
    const innobase_vector_build_context &execution) const try {
  auto *index = owner();
  auto *table = owner()->table;
  if (execution.online || execution.rebuilding || execution.trx == nullptr ||
      execution.mysql_table == nullptr || m_info == nullptr) {
    return DB_UNSUPPORTED;
  }
  if (!valid_tab_primary_key(execution.mysql_table, table)) {
    return DB_UNSUPPORTED;
  }
  ib_vector::CreateVectorIndexInfo build(execution.trx, execution.mysql_table,
                                         execution.key_number, table, index,
                                         execution.stage);
  const auto error = ib_vector::create_persistent_vector_index(&build);
  if (error == DB_SUCCESS) {
    // This callback completes the backend-owned build before DDL publication.
    if (!m_info->is_ready()) {
      return DB_ERROR;
    }
    rw_lock_x_lock(dict_index_get_lock(index), UT_LOCATION_HERE);
    dict_index_set_online_status(index, ONLINE_INDEX_COMPLETE);
    rw_lock_x_unlock(dict_index_get_lock(index));
  }
  return error;
} catch (const std::bad_alloc &) {
  return DB_OUT_OF_MEMORY;
}

bool innobase_vector_ivf_aux_table_backend_impl::prepare_ddl_key(
    THD *, const KEY_CREATE_INFO &info, KEY *key) const {
  if (key == nullptr) {
    return false;
  }
  const auto &options = info.vector_options;
  const auto distance = options.distance;
  const auto encoding = options.encoding.value_or(Vector_index_encoding::SQ8);
  const uint64_t lists = options.lists.value_or(0);
  auto error = [](const char *detail) {
    my_error(ER_WRONG_USAGE, MYF(0), "USING IVF_AUX_TABLE", detail);
    return false;
  };
  if (distance != VECTOR_INDEX_DISTANCE_EUCLIDEAN &&
      distance != VECTOR_INDEX_DISTANCE_COSINE &&
      distance != VECTOR_INDEX_DISTANCE_DOT) {
    return error("unsupported distance");
  }
  if (encoding != Vector_index_encoding::SQ8) {
    return error("encoding must be sq8");
  }
  if (lists > INT_MAX) {
    return error("lists exceeds INT_MAX");
  }
  // Zero is provisional: successful training publishes the effective count.
  const innobase_vector_metadata definition{
      1,
      VECTOR_INDEX_ALGORITHM_IVF_AUX_TABLE,
      *distance,
      Vector_index_encoding::SQ8,
      static_cast<ulong>(lists),
      0};
  return innobase_vector_set_ivf_key_options(definition, key);
}

bool innobase_vector_ivf_aux_table_backend_impl::fill_metadata_from_key(
    const KEY *key, innobase_vector_metadata *definition) const {
  ut_ad(key != nullptr);
  ut_ad(definition != nullptr);

  ulong lists;
  Vector_index_encoding encoding;
  if (key->algorithm != HA_KEY_ALG_IVF_AUX_TABLE ||
      !innobase_vector_decode_ivf_options(key->vector_options, &lists,
                                          &encoding) ||
      lists > INT_MAX || encoding != Vector_index_encoding::SQ8 ||
      (key->vector_options.distance != VECTOR_INDEX_DISTANCE_EUCLIDEAN &&
       key->vector_options.distance != VECTOR_INDEX_DISTANCE_COSINE &&
       key->vector_options.distance != VECTOR_INDEX_DISTANCE_DOT)) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "IVF_AUX_TABLE vector index metadata");
    return false;
  }
  *definition = {1,
                 VECTOR_INDEX_ALGORITHM_IVF_AUX_TABLE,
                 *key->vector_options.distance,
                 encoding,
                 lists,
                 0};
  return true;
}

const innobase_vector_ivf_aux_table_backend_impl tab_backend;
}  // namespace

namespace ib_vector {
std::shared_ptr<VectorIndexInfo> &tab_index_info(dict_index_t *index) {
  ut_ad(index != nullptr && is_table_index(index));
  ut_ad(index->vector_index != nullptr);
  return static_cast<innobase_vector_ivf_aux_table_index *>(index->vector_index)
      ->info();
}

const std::shared_ptr<VectorIndexInfo> &tab_index_info(
    const dict_index_t *index) {
  ut_ad(index != nullptr && is_table_index(index));
  ut_ad(index->vector_index != nullptr);
  return static_cast<const innobase_vector_ivf_aux_table_index *>(
             index->vector_index)
      ->info();
}
}  // namespace ib_vector

const innobase_vector_backend *innobase_vector_ivf_aux_table_backend() {
  return &tab_backend;
}
#endif
