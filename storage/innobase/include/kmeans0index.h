// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

/** @file include/kmeans0index.h
 KMeans index object type in MySQL */

#pragma once

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>

#include <kmeans0partitioner.h>
#include <kmeans0types.h>
#include <trx0rec.h>
#include <ut0dbg.h>
#include <vector0cfg.h>
#include <vector0persist.h>
#include <vector0quantizer.h>
#include <atomic>
#include <utility>
#include "absl/synchronization/mutex.h"
#include "vector0tab_types.h"

#include <db0err.h>
#include <dict0mem.h>
#include <que0que.h>
#include <trx0trx.h>

#include "absl/status/status.h"

namespace ib_vector {

class VectorIndexInfo;

#ifdef UNIV_DEBUG
// Parallel scan callbacks should use only the searcher's prepared values and
// page-protected records, not reach back into the shared runtime. Posting
// scans run after the caller has released the runtime latch.
extern thread_local bool vector_runtime_scan_worker;
class VectorScanWorkerAudit {
 public:
  VectorScanWorkerAudit() : m_previous(vector_runtime_scan_worker) {
    vector_runtime_scan_worker = true;
  }
  ~VectorScanWorkerAudit() { vector_runtime_scan_worker = m_previous; }

 private:
  bool m_previous;
};
#endif

/* Forward declaration */
struct CreateVectorIndexInfo;
struct KMeansSearchParameters;

/** IVF_AUX_TABLE's K-means runtime: model, quantizer, configuration and
diagnostics. VectorIndexInfo protects its evictable model with a runtime latch.
Scans copy the inputs they need before releasing that latch. Other vector
backends use innobase_vector_index, not this implementation-specific class. */
class KMeansIndex {
 public:
  KMeansIndex(const KMeansIndex &) = delete;
  KMeansIndex &operator=(const KMeansIndex &) = delete;
#ifdef UNIV_DEBUG
  // Audit the existing ownership contract; these checks do not acquire locks.
  void debug_bind_owner(VectorIndexInfo *owner) { m_debug_owner = owner; }
  void debug_assert_runtime_readable() const;
  void debug_assert_runtime_writable() const;
  void debug_assert_no_scan() const;
  void debug_assert_scan() const;
  void debug_enter_scan() const;
  void debug_leave_scan() const;
#endif
  /** Constructor
  @param[in]    name            the index name
  @param[in]    base_table      base table name in 'db_name/table_name' format
  @param[in]    cfg             the index configuration */
  KMeansIndex(const std::string &name, const std::string &base_table,
              VectorCfg &&cfg);

  // getters & setters (for index metadata)

  /** Get the vector dimension
  @return dimension that is configured by the customer */
  int dims() const {
    ut_ad(!vector_runtime_scan_worker);
    return m_config[Options::VECTOR_DIMENSION];
  }

  /** Get the number of partitions
  @return partitions that is configured by the customer */
  int num_partitions() const {
    ut_ad(!vector_runtime_scan_worker);
    return m_config[Options::NUM_PARTITIONS];
  }

  /** Get the index type
  @return the type enum */
  IndexType type() const {
    ut_ad(!vector_runtime_scan_worker);
    return m_config[Options::INDEX_TYPE];
  }

  /** Get the distance measure
  @return the distance measure algorithm enum */
  DistMeasure dist_measure() const {
    ut_ad(!vector_runtime_scan_worker);
    return m_config[Options::DIST_MEASURE];
  }

  // getters (for object internal data)

  /** Copy full configuration for diagnostics, or only physical settings for DD.
  Training can still be generating defaults after registry publication. Do not
  expose a reference which outlives the metadata lock. */
  std::string config_json(bool physical_only = false) const {
    ut_ad(!vector_runtime_scan_worker);
    absl::ReaderMutexLock lock(&m_metadata_mutex);
    return m_config.to_json_string(physical_only);
  }

  /** Initial size of index when it was built
  @return initial size */
  uint32_t initial_size() const { return m_base_table_size_at_build.load(); }

  /** Set initial index size during reload */
  void set_initial_size(uint32_t size) {
    ut_ad(m_state.load() == INDEX_PENDING_TRAIN);
    ut_ad(m_base_table_size_at_build.load() == 0);
    m_base_table_size_at_build.store(size);
  }

  /** Get the current count of vectors in the index
  @return the count */
  int size() const { return m_current_size.load(); }

  // getters (for object internal data)

  /** Get the index name
  @return a copy of the name */
  std::string name() const {
    absl::ReaderMutexLock lock(&m_metadata_mutex);
    return m_name;
  }
  void set_name(const std::string &name) {
    absl::WriterMutexLock lock(&m_metadata_mutex);
    m_name = name;
  }

  /** Get the base table name
  @return a copy of the base table name */
  std::string base_table() const {
    absl::ReaderMutexLock lock(&m_metadata_mutex);
    return m_base_table;
  }
  void set_base_table_name(const std::string &name) {
    absl::WriterMutexLock lock(&m_metadata_mutex);
    m_base_table = name;
  }

  /** Get PK fixed length
  @return the fixed length of the primary key or zero if the key has variable
  length fields. */
  uint16_t pk_fixed_len() const {
    ut_ad(!vector_runtime_scan_worker);
    return m_pk_fixed_len;
  }
  void set_pk_fixed_len(uint16_t len) { m_pk_fixed_len = len; }

  /** Increment base table size counter atomically */
  void inc_base_table_size() {
    ut_ad(m_state.load() == INDEX_PENDING_BUILD ||
          m_state.load() == INDEX_PENDING_TRAIN);
    m_base_table_size_at_build.fetch_add(1, std::memory_order_relaxed);
  }

  /** Reset base table size to zero. Needed if we are doing two passes. */
  void reset_base_table_size() {
    ut_ad(m_state.load() == INDEX_PENDING_BUILD ||
          m_state.load() == INDEX_PENDING_TRAIN);
    m_base_table_size_at_build.store(0);
  }

  /** Get the state of index
  @return the state (INDEX_READY_TO_USE, INDEX_PENDING_BUILD, etc) of the
  underlying vector index object */
  IndexState state() const { return m_state.load(); }

  /** Set the state of index. Know what you are doing. Externally, the state
  should be set only to INDEX_READY_TO_USE or INDEX_NOT_USABLE. Though for now
  we allow setting it to INDEX_PENDING_LOAD.
  @param[in]    state   the new state */
  void set_state(IndexState state) {
    // can't move to, or away from INDEX_NOT_USABLE state
    ut_a(m_state != INDEX_NOT_USABLE || state != INDEX_NOT_USABLE);

    switch (state) {
      case INDEX_READY_TO_USE:
        set_status("Ready");
        break;
      case INDEX_PENDING_TRAIN:
      case INDEX_PENDING_BUILD:
        /* Not allowed */
        ut_error;
        break;
      case INDEX_PENDING_LOAD:
        release_memory();
        set_status("Pending Load");
        break;
      default:
        // just to please the compiler, actual check was the ut_a() above
        break;
    }
    m_state.store(state);
  }

  /** Mark the index as unusable. Once marked there is no turning back */
  void set_unusable() {
    if (releasable()) {
      release_memory();
    }
    m_state.store(INDEX_NOT_USABLE);
    set_status("Not usable");
  }

  void set_status(const std::string &status) {
    absl::WriterMutexLock lock(&m_metadata_mutex);
    m_status = status;
  }

  /** Fill in the static information for innodb_vector_indexes
  @param[in]    info    the structure to fill in the information */
  void fill_i_s_info(VectorIndexStats &info) const {
    absl::ReaderMutexLock lock(&m_metadata_mutex);
    IndexType type = m_config[Options::INDEX_TYPE];
    info.name_ = m_name;
    info.table_name_ = m_base_table;
    std::replace(info.table_name_.begin(), info.table_name_.end(), '/', '.');
    info.type_ = IndexTypeToString(type);
    info.dimension_ = dims();
    info.dist_measure_ =
        DistMeasureToUserString(m_config[Options::DIST_MEASURE]);
    info.index_state_ = IndexStateToString(m_state.load());
    set_partition_info(info);
    info.status_ = m_status;
  }

  // getters & setters (for index metadata)

  /** Get a serialized paritioner for persistence
  @param[in]    buf               the buffer to hold the serialized content
  @return true if it succeeded */
  void serialized_partitioner(std::string &buf) const {
    ut_d(debug_assert_no_scan());
    ut_d(debug_assert_runtime_readable());
    if (m_query_partitioner) {
      m_query_partitioner->SerializeToString(&buf);
    } else {
      buf.clear();
    }
  }

  /** Get multipliers
  @return the multipliers */
  ConstVectorSpan multipliers() const {
    ut_d(debug_assert_no_scan());
    ut_d(debug_assert_runtime_readable());
    return m_quantizer.multipliers();
  }

  /** Get inverse multipliers
  @return the inverse multipliers */
  ConstVectorSpan inverse_multipliers() const {
    ut_d(debug_assert_no_scan());
    ut_d(debug_assert_runtime_readable());
    return m_quantizer.inverse_multipliers();
  }

  /** Set the parititioner */
  bool set_partitioner(const char *buf, size_t len);

  /** Restore the mutate partitioner based on query partitioner */
  void restore_mutate_partitioner();

  /** Set the multipliers */
  bool set_multipliers(ConstVectorSpan mult);

  // query interface

  /** Prepare cursor-owned scoring inputs and ordered centroid IDs.
  Caller holds a runtime scan pin. Both query arrays own their float storage;
  only the scoring copy is scaled. No pointer into the runtime escapes.
  With cache_next_group, request up to two probe groups of IDs, bounded by the
  index's centroid count. This does not enlarge the group of posting lists
  scanned at a time or authorize expansion. Hierarchical routing may return
  fewer IDs than requested. */
  index_err_t prepare_search(VectorDatapoint &query,
                             VectorDatapoint &scoring_query,
                             KMeansSearchParameters &parameters, int &probes,
                             uint32_t max_probes, Partitions &parts,
                             bool cache_next_group);

  /** Select ordered centroid IDs for an already normalized query.
  Caller holds a runtime scan pin, reloading the persisted partitioner if it
  was evicted. The returned IDs own their storage; no runtime buffers escape.
  Hierarchical routing may return fewer than count IDs. */
  index_err_t search_partitions(VectorDatapointPtr query, Partitions &parts,
                                int count);

  // index modifiers

  index_err_t append_to_dataset(Vector &vector);
  index_err_t train();

  /** Sample the selected logical index column from its clustered base table. */
  dberr_t collect_training_data(dict_index_t *vector_index, trx_t *trx);

  /** Persist the KMeans index
  @param[in]    type            type of the persistence
  @param[in]    ...             variadic arguments for the detailed impl
  @return error code or DB_SUCCESS
  @remarks The index is only persisted if persistence is supported for the
           corresponding IndexType and the index is in READY_TO_USE state.*/
  dberr_t persist(PersistType type, ...);

  /** Reload a KMeans index from a file.
  @param[in]    type            type of the persistence
  @param[in]    ...             variadic arguments for the detailed impl
  @return error code or DB_SUCCESS */
  dberr_t reload(PersistType type, ...);

  /** Release the memory */
  void release_memory() {
    ut_d(debug_assert_runtime_writable());
    // Reconstruction can fail after creating only the query partitioner.
    // Such partial runtime state must also be discarded on reload failure.
    if (m_mutate_partitioner || m_query_partitioner) {
      m_mutate_partitioner.release();
      m_query_partitioner.release();
      MONITOR_INC(MONITOR_VECTOR_INDEXES_NUM_TREE_UNLOAD);
    }
  }

  /* Return the size of the memory used in training */
  size_t training_memory_size() {
    ut_d(debug_assert_no_scan());
    return m_training_mem_size;
  }

  bool releasable() const {
    ut_d(debug_assert_no_scan());
    return m_mutate_partitioner;
  }

  /** Tokenize a vector
  @param[in]    vector          the vector to tokenize
  @param[out]   result          the partition(s) the vector is mapped to
  @param[in]    num_results     Override of the number of results, or -1
                                if no overriding
  @return error code if any */
  index_err_t tokenize(const Vector &vector, Partitions *result,
                       int32_t num_results = -1) {
    ut_d(debug_assert_no_scan());
    ut_d(debug_assert_runtime_readable());
    auto d =
        kmeans_wrapper::CreateDatapointFromPtr(vector.data(), vector.size());
    auto dp = normalize_data(d.get());
    return m_mutate_partitioner.tokenize(dp, result, num_results);
  }

  /** Quantize a vector
  @param[in]    src             the vector to quantize
  @param[out]   ret             the quantized vector */
  void quantize(ConstVectorSpan src, QuantizedSpan ret) {
    ut_d(debug_assert_no_scan());
    ut_d(debug_assert_runtime_readable());
    m_quantizer.quantize(src, ret);
  }

  /** Inverse quantize a vector
  @param[in,out]    vector        the vector to be inverse quantized */
  void inverse_quantize(VectorSpan &vector) const {
    ut_d(debug_assert_scan());
    m_quantizer.inverse_quantize(vector);
  }

  /** Normalize datapoint before using in KMeans
  @param[in]    dp              the datapoint to be normalized
  @return a DatapointPtr object attached to the normalized data point
  @remarks Query input requires normalization only for COSINE distance. */
  VectorDatapointPtr normalize_data(VectorDatapointPtr dp);

  // configuration & stats

  /** Set partition information */
  void set_partition_info(VectorIndexStats &info) const;

  /** Generate a KMeans configuration based on the provided customizations.
  @return true if succeeded. */
  bool generate_kmeans_native_cfg();

  /** Get the native kmeans config */
  const KMeansConfig &native_kmeans_config() const {
    ut_d(debug_assert_no_scan());
    return m_native_kmeans_config;
  }

  /** Reset kmeans index object. */
  void reset();

  static constexpr uint32_t max_sample_size =
      std::numeric_limits<uint32_t>::max();

 private:
  /** Persist index depending on the persistence type
  @param[in]    type            the type of persistence
  @param[in]    args            variadic arguments for the detailed impl
  @return error code if any or DB_SUCCESS */
  dberr_t persist_impl(PersistType type, va_list args);

  /** Persist the index to a table
  @param[in]    thr             the thread context (not NULL when doing DML)
  @param[in]    create_info     the create vector index info (not NULL when
                                doing backfill)
  @return error code if any or DB_SUCCESS */
  dberr_t persist_to_table(que_thr_t *thr, CreateVectorIndexInfo *create_info);

  /** Reload index depending on the persistence type
  @param[in]    type            the type of persistence
  @param[in]    args            variadic arguments for the detailed impl
  @return error code if any or DB_SUCCESS */
  dberr_t reload_impl(PersistType type, va_list args);

  /** Reload the selected index from its auxiliary table.
  @param[in]    vector_index    exact logical index whose auxiliary data to load
  @return error code if any or DB_SUCCESS */
  dberr_t reload_from_table(dict_index_t *vector_index);

  /** Compuate the K-Means partitions based on the given training data
  @return the pointer to a Partitioner (the actual object is of type
          KMeansTreeLikePartitioner) object, or nullptr if error */
  std::unique_ptr<Partitioner> compute_partitions();

  /** Create query & mutate partitioners
  @param[in]    part            raw partitions computed from training data
  @return true if succeeded */
  bool create_partitioners(std::unique_ptr<Partitioner> part);

  /** Normalize the dataset before sending to KMeans index
  @param[in]    dataset         the dataset to normalize
  @remarks Only COSINE distance requires normalization. Normalize the whole
  dataset here so append_to_dataset() need not normalize individual points. */
  void normalize_data(std::shared_ptr<Dataset> dataset);

  /** Generate the partitioning section of the KMeans configuration.
  @remarks This is to be called after scanning the base table. */
  void generate_kmeans_partitioning_cfg();

  /** Compute the K partitioning based on the total # of embeddings
  @param[in]    data_size       the total # of embeddings
  @return the number of partitions to use for K-Means partitioning
  @remarks This function is a no-op if num_leaves is already configured by the
           customer. It returns 0 in that case. */
  int compute_num_partitions(size_t data_size) const;

  index_err_t log_and_get_kmeans_error(const absl::Status &st) const;

 private:
  /** Diagnostic names, protected by m_metadata_mutex. */
  std::string m_name;
  std::string m_base_table;

#ifdef UNIV_DEBUG
  // Non-owning: the descriptor owns the runtime and scan callers retain both.
  // Objects under construction may not yet have a descriptor owner.
  VectorIndexInfo *m_debug_owner{nullptr};
#endif
  // The registry publishes an index before training finishes. Its latch
  // protects membership, not changes to status, names or generated options.
  // Protect those diagnostic values independently of the runtime/eviction
  // latch. Keep this lock short: never load/train/evict, acquire registry or
  // runtime latches, or call into SQL while holding it. ANN candidate
  // processing does not take this lock; its configuration is finalized before
  // use.
  mutable absl::Mutex m_metadata_mutex;

  /** This contains the size on non-NULL rows in the base table.  It is updated
  during the index build time. */
  std::atomic<uint32_t> m_base_table_size_at_build{0};

  /** Current size of the index */
  std::atomic<uint32_t> m_current_size{0};

  /** Index state, barrier fended for concurrent access */
  std::atomic<IndexState> m_state;

  /** Primary key length in bytes. This is set iff PK consists of only fixed
  size fields. */
  uint16_t m_pk_fixed_len{0};

  /** Mutex for index write access */
  mutable absl::Mutex m_mutex;

  /** Vector configurations with edit tracking & prioritizing */
  VectorCfg m_config;

  /** An informative string about the current status of the index. This is
  more for informational purpose and should not be confused with m_state which
  represents internal state of the index. */
  std::string m_status{"UNKNOWN"};

  /* Stats */
  std::atomic<uint64_t> m_queries{0};
  std::atomic<uint64_t> m_mutations{0};
  std::atomic<uint64_t> m_appends{0};
  // Configuration constants

  /** Minimal number of data points for a supported index */
  static constexpr size_t m_min_data_size = 1000;

  /** Minimal number of data points for a meaningful KMeans index */
  static constexpr size_t m_min_meaningful_data_size = 100 * 1000;

  /** Minimal number of partitions to apply TLP */
  static constexpr int m_min_tlp_threshold = 10000;

  /** Number of centroids to bias on balanced TLP partitioning */
  static constexpr int m_balanced_tlp_threshold = 10 * 1000 * 1000;

  /** TLP fan-out ratio */
  static constexpr int m_tlp_fanout_ratio = 10;

  /** Scale down the num_search_tlp by this factor, when a TLP is used in
  index building */
  static constexpr int m_tlp_scale_down_ratio = 10;

  /** Minimal sampling ratio */
  static constexpr float m_min_sample_ratio = 0.1f;

  /** Minimal number of data point to form a meaningful partition */
  static constexpr int m_stable_kmeans_partition_size = 100;

  /** Suggested samples per partition to make the computation stable */
  static constexpr int m_stable_kmeans_sample_size = 50;

  /** Ideal number of data point in a partition */
  static constexpr int m_ideal_partition_size = 200;

  /** Incremental # of vectors requested for training purpose */
  static constexpr int m_dataset_chunk_size = 1000;

  /** Default number of query partitions */
  static constexpr int m_query_spilling_size = 100;

  /** Size of the memory (provided from outside) used for training */
  size_t m_training_mem_size{0};

  /** If we encountered an error during training */
  index_err_t m_training_err{SUCCESS};

  // KMeans related data

  /** Partitioner that select A(1) suitable partition for a new data point  */
  KMeansPartitioner m_mutate_partitioner;

  /** Partitioner that select suitable partitions for queries */
  KMeansPartitioner m_query_partitioner;

  /** Quantizer */
  VectorQuantizer m_quantizer;

  /** Native KMeans configuration object */
  KMeansConfig m_native_kmeans_config;

  /** Dataset that the index works with */
  std::shared_ptr<Dataset> m_dataset;
};

} /* namespace ib_vector */
