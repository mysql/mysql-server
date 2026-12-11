// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

#include <memory>
#include <string>
#include <utility>

#include <cstdint>

#include "btr0btr.h"
#include "db0err.h"
#include "dict0dict.h"
#include "dict0mem.h"
#include "kmeans0index.h"
#include "my_dbug.h"
#include "row0mysql.h"
#include "row0pread.h"
#include "scope_guard.h"
#include "sql/key_spec.h"
#include "ut0dbg.h"
#include "ut0log.h"
#include "vector0cfg.h"
#include "vector0dd.h"
#include "vector0pk.h"
#include "vector0tab_types.h"
#include "vector0vector.h"

namespace ib_vector {

bool CreateVectorIndexInfo::validate() const {
  ut_a(m_mysql_table);
  ut_a(m_table);
  ut_a(m_trx);
  ut_a(m_vector_index);
  ut_a(m_key_num > 0);

  ut_a(is_table_index(m_vector_index));
  ut_a(m_vector_index->table == m_table);

  return true;
}

dberr_t get_vector_index_config(const dict_index_t *index, VectorCfg &cfg) {
  if (!is_table_index(index) ||
      index->vector_index->metadata().encoding != Vector_index_encoding::SQ8) {
    return DB_UNSUPPORTED;
  }
  cfg.set_cfg(Options::INDEX_TYPE, IndexType::TREE_SQ);
  cfg.set_cfg(Options::VECTOR_DIMENSION,
              static_cast<int>(get_vector_dim(index)));
  switch (index->vector_index->metadata().distance) {
    case VECTOR_INDEX_DISTANCE_DOT:
      cfg.set_cfg(Options::DIST_MEASURE, DistMeasure::DOT);
      break;
    case VECTOR_INDEX_DISTANCE_EUCLIDEAN:
      cfg.set_cfg(Options::DIST_MEASURE, DistMeasure::L2_SQUARED);
      break;
    case VECTOR_INDEX_DISTANCE_COSINE:
      cfg.set_cfg(Options::DIST_MEASURE, DistMeasure::COSINE);
      break;
    default:
      return DB_UNSUPPORTED;
  }
  // Zero means unspecified: retain Google's size-based training heuristics.
  if (index->vector_index->metadata().lists.value_or(0) != 0) {
    cfg.set_cfg(Options::NUM_PARTITIONS,
                static_cast<int>(*index->vector_index->metadata().lists));
  }
  return DB_SUCCESS;
}

dberr_t CreateVectorIndexInfo::build_index() {
  dberr_t err = DB_SUCCESS;

  std::shared_ptr<KMeansIndex> kmeans_index{nullptr};
  index_err_t index_err;
  VectorCfg cfg;

  auto index = m_vector_index;
  auto table = m_table;
  auto trx = m_trx;
  // This operation owns the training reservation until mark_ready converts it
  // to loaded-index accounting. Cover failures between the individual stages,
  // including interruption and persistence failure, not only training errors.
  auto release_training = create_scope_guard([&] {
    if (kmeans_index && kmeans_index->training_memory_size() != 0) {
      index_registry->release_memory(kmeans_index->training_memory_size());
    }
  });

  /* Step 1: Get a vector config from user provided options */
  ib::info() << "step 1: get_vector_index_config";
  err = get_vector_index_config(index, cfg);
  DBUG_EXECUTE_IF("vector_index_cfg_err", err = DB_UNSUPPORTED;);
  DBUG_EXECUTE_IF("vector_index_cfg_crash", DBUG_SUICIDE(););

  if (err != DB_SUCCESS) {
    err = DB_VEC_INDEX_CONFIG_ERROR;
    goto err_exit;
  }
  ib::info() << "Step 1: Complete: vector_index_config: " << cfg.to_string();

  if (trx_is_interrupted(trx)) {
    err = DB_INTERRUPTED;
    goto err_exit;
  }

  /* Step 2: Create a vector index object */
  ib::info() << "Step 2: Generating vector index object";
  kmeans_index = std::make_shared<KMeansIndex>(
      index->name(), table->name.m_name, std::move(cfg));
  kmeans_index->set_pk_fixed_len(get_pk_fixed_len(table->first_index()));

  /* Initialize vector index info and register the index. */
  ut_a(m_info.sub_table_id() != 0);
  ut_a(m_info.index() == nullptr);
  m_info.set_index(kmeans_index);
  index_registry->register_persistent_index(m_info);
  ib::info() << "Step 2: Complete: Generating vector index object";

  if (trx_is_interrupted(trx)) {
    err = DB_INTERRUPTED;
    goto err_exit;
  }

  /* Step 3: Train the index */
  ib::info() << "Step 3: Training vector index";
  err = kmeans_index->collect_training_data(index, nullptr);
  DBUG_EXECUTE_IF("vector_index_scan_err", err = DB_IO_ERROR;);
  DBUG_EXECUTE_IF("vector_index_scan_crash", DBUG_SUICIDE(););
  if (err != DB_SUCCESS) {
    ib::error() << "Failed to scan table and build index: " << err;
    if (err != DB_INTERRUPTED && err != DB_VEC_INDEX_OUT_OF_MEMORY) {
      err = DB_VEC_INDEX_BUILD_FAILED;
    }
    goto err_exit;
  }

  if (trx_is_interrupted(trx)) {
    err = DB_INTERRUPTED;
    goto err_exit;
  }

  index_err = kmeans_index->train();
  DBUG_EXECUTE_IF("vector_index_train_err",
                  index_err = NOT_ENOUGH_DATA_POINTS;);
  DBUG_EXECUTE_IF("vector_index_train_crash", DBUG_SUICIDE(););
  if (index_err != SUCCESS) {
    ib::error() << "Failed to train vector index: "
                << IndexErrToString(index_err);
    if (index_err == NOT_ENOUGH_DATA_POINTS) {
      err = DB_VEC_INDEX_NOT_ENOUGH_DATA;
    } else {
      err = DB_VEC_INDEX_TRAIN_FAILED;
    }
    goto err_exit;
  }
  ut_a(kmeans_index->state() == INDEX_PENDING_BUILD);
  ib::info() << "Step 3: Complete: Training vector index";

  if (trx_is_interrupted(trx)) {
    err = DB_INTERRUPTED;
    goto err_exit;
  }

  /* Step 4: Persist the index to the sub_table. */
  ib::info() << "Step 4: Persisting vector index";
  m_mem_size = kmeans_index->training_memory_size();
  err = kmeans_index->persist(ib_vector::PersistType::PAGED, nullptr, this);
  if (err != DB_SUCCESS) {
    ib::error() << "Failed to persist vector index: " << index->name();
    goto err_exit;
  }
  ib::info() << "Step 4: Complete: Persisting vector index";

  /* Step 5: Mark the index as ready to use. */
  ib::info() << "Step 5: Marking vector index as ready to use";
  m_info.mark_ready();
  release_training.release();
  ut_a(m_info.is_ready());
  ib::info() << "Step 5: Complete: Marking vector index as ready to use";

  return DB_SUCCESS;

err_exit:
  ut_ad(err != DB_SUCCESS);
  /** We don't have to worry about memory occupied by the index object or it's
  potential entry in the registry. When we fail here the DDL is going to get
  rolled back and the index object will be destroyed. Also, the entry in the
  registry will be removed when the index object is destroyed. */
  return err;
}

bool validate_sub_table_index_btree(VectorIndexInfo &info, trx_t *trx) {
  bool ret = true;
  dict_index_t *index;
  auto sub_table = info.open_sub_table();
  if (sub_table == nullptr) {
    ib::info() << "Check table: sub table is null";
    return false;
  }

  for (index = sub_table->first_index(); index != nullptr;
       index = index->next()) {
    ut_a(!is_table_index(index));

    if (index->is_corrupted()) {
      ib::info() << "Check table: corrupted index: " << index->name();
      ret = false;
      continue;
    }

    if (!btr_validate_index(index, trx, false)) {
      ib::info() << "Check table: validate index failed for index: "
                 << index->name();
      ret = false;
    }

    DBUG_EXECUTE_IF(
        "dict_set_sub_table_clust_index_corrupted",
        if (index->is_clustered()) { ret = false; });

    DBUG_EXECUTE_IF(
        "dict_set_sub_table_index_corrupted",
        if (!index->is_clustered()) { ret = false; });
  }
  info.close_sub_table(sub_table);

  return ret;
}

dberr_t scan_sub_table_recs(VectorIndexInfo &info, trx_t *trx,
                            size_t max_threads, ulint *n_rows) {
  dberr_t ret = DB_SUCCESS;
  auto sub_table = info.open_sub_table();
  if (sub_table == nullptr) {
    ib::info() << "Check table: sub table is null";
    return DB_INDEX_CORRUPT;
  }

  // TODO: To include non-clustered indexes as well.
  dict_index_t *index = sub_table->first_index();
  ut_a(index != nullptr);
  ut_a(index->is_clustered());

  DBUG_EXECUTE_IF("dict_set_sub_table_corrupted_clust_index", ret = DB_ERROR;
                  goto close_sub_table_and_exit;);

  if (index->is_corrupted()) {
    ib::info() << "Check table: corrupted index: " << index->name();
    ret = DB_ERROR;
    goto close_sub_table_and_exit;
  }

  DBUG_EXECUTE_IF(
      "dict_set_sub_table_clust_index_row_scan_corrupted",
      if (index->is_clustered()) {
        ret = DB_ERROR;
        goto close_sub_table_and_exit;
      });

  DBUG_EXECUTE_IF("ib_disable_parallel_read", max_threads = 0;);
  ret = parallel_check_table(trx, index, max_threads, n_rows);

  DBUG_EXECUTE_IF("dict_set_sub_table_mismatch_rows_count", *n_rows = 103;);

  if (ret != DB_SUCCESS) {
    ib::info() << "Check table: Parallel check table failed for index: "
               << index->name();
    goto close_sub_table_and_exit;
  }
close_sub_table_and_exit:
  // close sub_table
  info.close_sub_table(sub_table);
  return ret;
}

} /* namespace ib_vector */
