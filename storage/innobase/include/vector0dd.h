// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

#pragma once

#include <stdbool.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "kmeans0index.h"
#include "vector-common/vector_constants.h"
#include "vector0persist.h"
#include "vector0tab_service.h"
#include "vector0vector.h"

#include "my_config.h"
#include "univ.i"

#include "db0err.h"
#include "dict0mem.h"
#include "dict0types.h"
#include "sql/dd/types/column.h"
#include "sync0debug.h"
#include "sync0rw.h"
#include "sync0sync.h"
#include "ut0dbg.h"
#include "ut0log.h"
#include "ut0new.h"
#include "vector0interface.h"

namespace ib_vector {

/** IVF_AUX_TABLE shares DICT_VECTOR with every vector backend. */
inline bool is_table_index(const dict_index_t *index) {
  return index->is_vector() && index->vector_index != nullptr &&
         index->vector_index->metadata().algorithm ==
             VECTOR_INDEX_ALGORITHM_IVF_AUX_TABLE;
}

/** Backend-private access to descriptor-owned IVF_AUX_TABLE state. The
reference remains valid while this dictionary descriptor is alive; a query which
needs shared runtime ownership copies the shared_ptr explicitly. */
class VectorIndexInfo;
std::shared_ptr<VectorIndexInfo> &tab_index_info(dict_index_t *index);
const std::shared_ptr<VectorIndexInfo> &tab_index_info(
    const dict_index_t *index);

static inline bool valid_dimensions(uint32_t dim) {
  return dim >= 1 && dim <= vector_constants::max_dimensions;
}

/** This class holds all the information needed to perform operations on a
vector index. The main operations are DML and ANN. We hold the sub_table_id to
be able to open it. We also hold the pointer to the actual vector index. */
class VectorIndexInfo : private ut::Non_copyable {
  // IndexRegistry needs to access the per-index latch, but we don't want to
  // expose this latch to the general public.
  friend class IndexRegistry;
  friend class KMeansIndex;

 public:
  /** Default constructor */
  VectorIndexInfo() {
    rw_lock_create(vector_index_key, &m_latch, LATCH_ID_VECTOR_INDEX);
  }

  /** Destructor */
  virtual ~VectorIndexInfo() { rw_lock_free(&m_latch); }

  table_id_t sub_table_id() const { return m_sub_table_id; }
  std::shared_ptr<KMeansIndex> index() const { return m_index; }
  uint64_t tree_size() const { return m_tree_size; }

  /** Set the sub table id. When creating an index the sub_table id is known
  before the index is created.
  @param[in]    sub_table_id    sub table id */
  void set_sub_table_id(table_id_t sub_table_id) {
    ut_ad(m_sub_table_id == 0);
    ut_ad(m_index == nullptr);

    m_sub_table_id = sub_table_id;
  }

  /** Set the vector index pointer. This is set when the index is created. At
  this point the sub_table is not populated yet.
  @param[in]    index   vector index pointer */
  void set_index(std::shared_ptr<KMeansIndex> index) {
    ut_ad(m_sub_table_id != 0);
    ut_ad(m_index == nullptr);
    m_index = index;
    ut_d(m_index->debug_bind_owner(this));
  }

  /** Set the tree size. This is set after the sub_table has been populated.
  @param[in]    tree_size   size of the tree */
  void set_tree_size(uint64_t tree_size) {
    ut_ad(m_index != nullptr);
    m_tree_size = tree_size;
  }

  /** Write the information to DD mysql.indexes.se_private_data
  @param[in]    p        DD properties object
  @param[in]    index    vector index handle */
  void write_to_dd(dd::Properties &p, const dict_index_t *index);

  /** Read the information from DD mysql.indexes.se_private_data. We'll perform
  following steps:
  1) Read the vector index information from DD.
  2) Open the sub table.
  3) Pin the sub table.
  4) Create the vector index object based on config read from DD.
  5) Set the index state to INDEX_PENDING_LOAD.
  6) After this point any DML or ANN will force a load of the index tree.
  @param[in]    p        DD properties object
  @param[in]    index    vector index handle
  @remark In case of error index is marked as corrupt. */
  void read_from_dd(const dd::Properties &p, const dict_index_t *index);

  /** There are multiple reasons we can potentially mark the KMeansIndex object
  as unusable.
  1) We are unable to read the index metadata from DD.
  2) We are unable to load the index tree.
  3) CHECK TABLE marks the index corrupt.
  4) ...
  This function should be called when the intention is to synchronize
  dict_index_t for vector index and the KMeansIndex object. This will ensure
  that if either dict_index_t is marked as corrupt or KMeansIndex object is
  null, we come out it with these flags set to corrupt and INDEX_NOT_USABLE.
  @param[in]    index    vector index handle
  @param[in]    dictionary_ready  false during unpublished DD open: only
  allocate a missing runtime placeholder; defer corruption marking until the
  table is cached and recovered dynamic metadata has been applied */
  void mark_unusable_if_needed(dict_index_t *index,
                               bool dictionary_ready = true);

  /** Mark the index ready explicitly after the building process is done */
  void mark_ready();

  bool is_ready() const {
    if (m_index == nullptr) {
      return false;
    }

    return m_index->state() == INDEX_READY_TO_USE;
  }

  bool is_available() const {
    if (m_index == nullptr) {
      return false;
    }
    return m_index->state() == INDEX_READY_TO_USE ||
           m_index->state() == INDEX_PENDING_LOAD;
  }

  /** Load the sub_table (without any MDL lock)
  @return handle to the sub table or nullptr */
  dict_table_t *open_sub_table() const;

  /** Load the vector index and open sub_table.
  @param[in]    index   selected logical IVF_AUX_TABLE index
  @return handle to the sub table or nullptr
  @remarks This function can (and usually will) be called without knowing the
           state of the index. The only requirement is that the index must
           exists. The function returns with 2 possible outcomes:
             1. The index is S-latched and ready to use. sub_table is opened
                and its handle is returned
             2. The index is found unusable, in which case the KMeansIndex
                aspect of it is marked as `INDEX_NOT_USABLE` while the
                dict_index_t part is marked corrupt in DD. A nullptr is
                returned, no latch on the VecIndexInfo structure. */
  dict_table_t *load_index_and_open_sub_table(dict_index_t *index);

  /** Load and acquire runtime protection without opening another auxiliary
  handle. Returns false with no pin on failure; release_index_lock balances
  a successful call on the same thread. Does not protect dictionary lifetime.
  Runtime acquisitions must not nest, even for different indexes. Release the
  latch after copying/preparing search or mutation inputs, before scanning
  postings, executing SQL or modifying auxiliary rows. */
  bool acquire_runtime(dict_index_t *index);

  /** Release the nonrecursive runtime S-latch on the acquiring thread. */
  void release_index_lock();

  /** Close the sub table.
  @param[in]    sub_table   sub table handle */
  void close_sub_table(dict_table_t *sub_table) const;

  /** Fill i_s table innodb_vector_indexes stats */
  VectorIndexStats fill_i_s_info() const;
  void inc_queries() { m_queries.fetch_add(1, std::memory_order_relaxed); }
  void inc_mutations() { m_mutations.fetch_add(1, std::memory_order_relaxed); }

 protected:
  /** Load the index if necessary and lock it in S-mode
  @param[in]    index   selected logical IVF_AUX_TABLE index
  @return DB_SUCCESS or error code */
  dberr_t load_and_lock_index(dict_index_t *index);

 private:
  bool ready_for_write_to_dd() const {
    return m_sub_table_id != 0 && m_index != nullptr && m_tree_size != 0;
  }

  /** id of the sub table that we'll use to open the sub table. */
  table_id_t m_sub_table_id{0};

  /** This is the size of the non-leaf tree which is set the first time
  we create the index and persist the tree (during CREATE VECTOR INDEX).
  We need this information to confirm that we have enough memory to load the
  tree. Note that this is the size of the BLOB field we stored when writing
  the tree to disk. We should add some slack for other memory overhead. */
  uint64_t m_tree_size{0};

  /** Latch to protect the access of m_index */
  // rw_lock_create/free explicitly construct and destroy the latch (including
  // Performance Schema instrumentation). Union storage prevents an additional
  // automatic rw_lock_t destruction when this owner is destroyed.
  union {
    rw_lock_t m_latch;
  };

  /** Pointer to the vector index object. */
  std::shared_ptr<KMeansIndex> m_index{nullptr};

  /** Stats */
  std::atomic<uint64_t> m_queries{0};
  std::atomic<uint64_t> m_mutations{0};

  /** Thrashing retry threshold */
  static constexpr size_t m_thrashing_retry_limit = 1000;
};

/** Dimension of the selected logical IVF_AUX_TABLE index. */
inline uint32_t get_vector_dim(const dict_index_t *index) {
  ut_ad(index != nullptr && is_table_index(index));
  return index->vector_index->metadata().dimensions;
}

/** Position of this index's vector column in its base clustered record.
The table column ordinal is not the clustered field position, especially after
instant column operations. Preserve the physical-to-logical mapping. */
inline uint32_t get_vector_col_pos(const dict_index_t *index) {
  ut_ad(index != nullptr && is_table_index(index));
  const auto *clustered = index->table->first_index();
  return clustered->get_logical_pos(
      index->get_field(0)->col->get_col_phy_pos());
}

/* A repository of vector indexes loaded in memory. Also tracks memory usage. */
class IndexRegistry {
 public:
  /* Constructor
  @param[in]    total_mem     toal size of dedicated vector index memroy */
  IndexRegistry(size_t total_mem);
  ~IndexRegistry();

  /* No copying or move */
  IndexRegistry() = delete;
  IndexRegistry(IndexRegistry &&) = delete;
  IndexRegistry &operator=(IndexRegistry &&) = delete;
  IndexRegistry(const IndexRegistry &) = delete;
  IndexRegistry &operator=(const IndexRegistry &) = delete;

  void i_s_info(std::vector<VectorIndexStats> &vector_info);
  void i_s_memory_info(VectorIndexMemoryInfo &info);

  /** Register a persistent index
  @param[in]    index_id     dict_index_t::id of vector index
  @param[in]    info         vector index info
  @return true on success */
  bool register_persistent_index(space_index_t index_id,
                                 std::shared_ptr<VectorIndexInfo> info) {
    rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);
    auto ret = m_persistent_index_map.insert({index_id, info});
    m_index_lrd.push_back(index_id);
    if (info->is_ready()) {
      auto size = info->tree_size();
      DBUG_EXECUTE_IF("vector_mem_mgmt_test", size = m_fake_index_size;);
      m_index_memory.fetch_add(size);
    }
    rw_lock_x_unlock(&m_latch);
    return ret.second;
  }

  /** Unregister a persistent index
  @param[in]    index_id     dict_index_t::id of vector index
  @return true on success */
  bool unregister_persistent_index(space_index_t index_id) {
    rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);

    size_t freed = 0;

    {
      auto to_remove = m_persistent_index_map.find(index_id);

      if (to_remove == m_persistent_index_map.end()) {
        rw_lock_x_unlock(&m_latch);
        ib::warn() << "Vector index already unregistered";
        return true;
      }

      // must obtain an X-latch to delete an index, or else we may race with
      // another thread that is using this index.
      rw_lock_x_lock(&to_remove->second->m_latch, UT_LOCATION_HERE);
      rw_lock_x_unlock(&to_remove->second->m_latch);

      // since index_registry is still under X-latch, nobody can visit this
      // to_remove index, even it is unlocked from index level

      if (to_remove->second->is_ready() &&
          to_remove->second->index()->releasable()) {
        freed = to_remove->second->tree_size();
        DBUG_EXECUTE_IF("vector_mem_mgmt_test", freed = m_fake_index_size;);
      }
    }

    // by now the to_remove is already out-of-scope

    auto ret = m_persistent_index_map.erase(index_id);
    auto itr = std::find(m_index_lrd.begin(), m_index_lrd.end(), index_id);
    ut_a(itr != m_index_lrd.end());
    m_index_lrd.erase(itr);
    m_index_memory.fetch_sub(freed);

    // by now, there are no traces for that index left, even phantom ones

    rw_lock_x_unlock(&m_latch);

    return ret == 1;
  }

  /** Check if a persistent index is registered
  @param[in]    index_id     dict_index_t::id of vector index
  @return true if index is registered */
  bool persistent_index_registered(space_index_t index_id) {
    rw_lock_s_lock(&m_latch, UT_LOCATION_HERE);
    auto ret = m_persistent_index_map.contains(index_id);
    rw_lock_s_unlock(&m_latch);
    return ret;
  }

  /** Request some index memory to inflate a vector index
  @param[in]    requester    the index that is requesting memory
  @return true if memory is made available
  @remarks This call does not have prerequesite for index regristry latch, but
           the requester must have been X-latched.*/
  bool request_memory(const VectorIndexInfo &requester);

  /** Request index training memory
  @param[in]    size        size of memory to request
  @return true if memory is made available
  @remarks This call does not have prerequesite for index regristry latch. */
  bool request_memory(size_t size);

  /** Release the index memory
  @param[in]    donor       index whose runtime memory reservation is released
  @remarks This call does not have prerequesite for index regristry latch. */
  void release_memory(const VectorIndexInfo &donor);

  /** Release the index training memory
  @param[in]    size        size of memory to release
  @remarks This call does not have prerequesite for index regristry latch. */
  void release_memory(size_t size);

  std::ostream &print_mem_info(std::ostream &os) const {
    os << "IndexRegistry::MemoryInfo: total_memory: " << m_total_memory
       << ", max_training_memory: "
       << (size_t)(m_total_memory * m_training_memory_ratio)
       << ", reserved_index_memory: " << m_index_memory.load()
       << ", reserved_training_memory: " << m_training_memory.load();
    return os;
  }

  /** Update the max memory size
  @remarks This call does not have prerequesite for index regristry latch. */
  void update_max_mem_size();

  /** Disable the memory regulator */
  void disable_memory_regulator() {
    rw_lock_x_lock(&m_latch, UT_LOCATION_HERE);
    m_disabled = true;
    rw_lock_x_unlock(&m_latch);
  }

 protected:
  /** Try free up the vector index memory
  @return true if the requested memory is reserved
  @remarks The caller must have acquired the X-latch on the index registry.
           The caller should try to do some calculation first to  ensure
           (best-effort) that there is enough memory left to satisfy the
           request. This function involves locking individual indexes so
           efficiency is vital. */
  bool free_up_memory(size_t requested);

 private:
  /* Latch protecting all fields. */
  // rw_lock_create/free explicitly construct and destroy the latch (including
  // Performance Schema instrumentation). Union storage prevents an additional
  // automatic rw_lock_t destruction when this owner is destroyed.
  union {
    rw_lock_t m_latch;
  };

  /** Map of persistent vector indexes */
  std::unordered_map<space_index_t, std::shared_ptr<VectorIndexInfo>>
      m_persistent_index_map;

  /** List of all vector indexes roughly in the recently deflated order */
  std::list<space_index_t> m_index_lrd;

  /** A backdoor flag to allow disabling memory regulator. This can only be set
  to true once. Once it is set, it cannot be reset. This imples that we can read
  it safely without locking. */
  bool m_disabled{false};

  /** Size of memory currently used by vector indexes */
  std::atomic<size_t> m_index_memory;

  /** Size of memory currently used by training vector indexes */
  std::atomic<size_t> m_training_memory;

  /** Size of the memory allocated for vector indexes */
  size_t m_total_memory;

  /** Portion of the vector index memory dedicated for training purpose */
  static constexpr float m_training_memory_ratio{0.8f};

  /** Test Setup for Memory Management
  We fake the sizes used in index memory manament system, and its function
  calls, in test mode (+d,vector_mem_mgmt_test).
    total : 100
    build : 80
    index : 20
  We will also hard-code the requested & released value, right before the
  call reaches request_memory(), release_memory() and free_up_memory(),
  regardless of the real tree_size() value.

  This way, the memory management operates based on a mocked index size but the
  actual indexes are intact.

  With that mocked memory size, we also mock the index traiing & tree sizes
    tree_size : 15
    training  : 30
  Note we do not have time to engineer a sophisticated test harnness just for
  this, so please use a small dataset for training. Big dataset will likely
  call `requrest_memory()` multiple times, therefore screw up the calculation.

  Together with the total memory size, we are able to easily test below
  scenarios:
    - 6 indexes can co-exist but the 7th will have to deflate others
    - 2 builds can co-exist but the 3rd cannot, build will fail
    - when there are 5 indexes, a build will need to deflate
    - when there are 4 indexes, the 2nd build  will deflate indexes
    - when there are 2 build sessions, 3rd index has to inflate others
    - combinations of above,
    - etc, etc,
    - sky is the limit */
 public:
  /** Fake vector index memory region size, for test only */
  static constexpr size_t m_fake_total_memory = 100;

  /** Fake vector index size, for test only */
  static constexpr size_t m_fake_index_size = 15;

  /** Fake training dataset size, for test only */
  static constexpr size_t m_fake_training_size = 30;
};

inline std::ostream &operator<<(std::ostream &os,
                                const IndexRegistry &registry) {
  return registry.print_mem_info(os);
}

extern std::unique_ptr<IndexRegistry> index_registry;

/** Cleanup vector index when the index is removed from the dictionary cache.
@param[in]    index        dict_index_t of the vector index */
void index_vector_cleanup(dict_index_t *index);

} /* namespace ib_vector */
