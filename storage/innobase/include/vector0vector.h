// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

#pragma once

#include <sys/stat.h>

#include <cstdint>
#include <string_view>

#include "dict0mem.h"
#include "vector0tab_service.h"

extern bool opt_initialize;

namespace ib_vector {

/* Forward declaration */
class VectorIndexInfo;

class VectorCfg;

/** Reconstruct public configuration from the already validated DD definition.
The destination may also contain internal model settings from private data. */
dberr_t get_vector_index_config(const dict_index_t *index, VectorCfg &cfg);

/** Build context for an IVF_AUX_TABLE index. */
struct CreateVectorIndexInfo {
  CreateVectorIndexInfo(trx_t *trx, TABLE *mysql_table, ulint key_num,
                        dict_index_t *index, VectorIndexInfo &info,
                        Alter_stage *stage)
      : m_trx(trx),
        m_mysql_table(mysql_table),
        m_key_num(key_num),
        m_table(index->table),
        m_vector_index(index),
        m_info(info),
        m_stage(stage) {
    ut_a(validate());
  }

  bool validate() const;

  /** Build the IVF_AUX_TABLE index during CREATE VECTOR INDEX.

  1. Derive the training configuration from the logical index definition.
  2. Create the KMeansIndex and register its runtime.
  3. Collect training samples from the base table and train the index.
  4. Persist the trained index in the auxiliary table.
  5. Mark the runtime ready for use after persistence succeeds.

  @return DB_SUCCESS on success, or the InnoDB error for the failed build. */
  dberr_t build_index();

  /* Transaction handle */
  trx_t *m_trx{nullptr};

  /* SQL layer TABLE structure to the base table */
  TABLE *m_mysql_table{nullptr};

  /* Key number of vector index in SQL layer */
  ulint m_key_num{0};

  /* InnoDB table handle */
  dict_table_t *m_table{nullptr};

  /* InnoDB index handle for vector index */
  dict_index_t *m_vector_index{nullptr};

  /** Runtime owned by the logical index for the duration of this build. */
  VectorIndexInfo &m_info;

  /* Alter stage */
  Alter_stage *m_stage{nullptr};

  /* Availalbe memory size */
  size_t m_mem_size{0};

  /* Set to true if we encounter an error during sub_talbe build */
  bool m_build_error{false};
};

/** Check the structure of every B-tree in the auxiliary table.
Used by CHECK TABLE and by Debug index validation.
@param[in] info  Runtime of the IVF_AUX_TABLE index being checked.
@param[in] trx   Transaction performing the check.
@return true if the table opens and all its indexes pass validation,
false if the table cannot be opened or any index is corrupt. */
bool validate_sub_table_index_btree(VectorIndexInfo &info, trx_t *trx);

/** Scan the auxiliary table's clustered index for CHECK TABLE.
@param[in]  info         Runtime of the IVF_AUX_TABLE index being checked.
@param[in]  trx          Transaction whose read view is used for the scan.
@param[in]  max_threads  Maximum number of scan workers. Zero runs the scan
                         synchronously in the calling thread.
@param[out] n_rows       Number of visible auxiliary rows on success.
@return DB_SUCCESS on success, or an InnoDB error if the check fails. */
dberr_t scan_sub_table_recs(VectorIndexInfo &info, trx_t *trx,
                            size_t max_threads, ulint *n_rows);

} /* namespace ib_vector */
