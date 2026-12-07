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
class KMeansIndex;

class VectorCfg;

/** Reconstruct public configuration from the already validated DD definition.
The destination may also contain internal model settings from private data. */
dberr_t get_vector_index_config(const dict_index_t *index, VectorCfg &cfg);

/** Struct to carray information CREATE VECTOR INDEX */
struct CreateVectorIndexInfo {
  CreateVectorIndexInfo(trx_t *trx, TABLE *mysql_table, ulint key_num,
                        dict_table_t *table, dict_index_t *index,
                        Alter_stage *stage)
      : m_trx(trx),
        m_mysql_table(mysql_table),
        m_key_num(key_num),
        m_table(table),
        m_vector_index(index),
        m_stage(stage) {
    ut_a(validate());
  }

  bool validate() const;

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

  /* Alter stage */
  Alter_stage *m_stage{nullptr};

  /* Availalbe memory size */
  size_t m_mem_size{0};

  /* Set to true if we encounter an error during sub_talbe build */
  bool m_build_error{false};
};

/** This is called during CREATE VECTOR INDEX path. This function is responsible
for creating the vector index object, training the index and persisting the
index into the sub_table. Specifically, this function does the following:
1. Generate vector index config
2. Create vector index object
3. Train the index
4. Persist the index to the sub_table
5. Mark the index as ready to use.
@param[in]    cr_info        struct containing information about the CREATE
                             VECTOR INDEX operation
@return DB_SUCCESS on success or error code on failure */
dberr_t create_persistent_vector_index(CreateVectorIndexInfo *cr_info);

/** This is called during CHECK TABLE path. This function is responsible
for validating consistency of the btree of the indexes in the sub_table
corresponding to the vector index.
@param[in]    index    exact logical vector index
@param[in]    trx      the transaction handle
@return true if validation succeeds, false on error */
bool validate_sub_table_index_btree(dict_index_t *index, trx_t *trx);

/** This is called during CHECK TABLE path. This function is responsible
for validating consistency of the  indexes in the sub_table corresponding to the
vector index.

@param[in]     index               exact logical vector index
@param[in]     trx                 the transaction handle
@param[in]     max_threads         Number of threads to use for the scan
@param[in]     check_keys          True if called form check table.
@param[out]    n_rows              Number of entries seen in consistent read.
@return DB_SUCCESS or other error */
dberr_t scan_sub_table_recs(dict_index_t *index, trx_t *trx, size_t max_threads,
                            bool check_keys, ulint *n_rows);

/** This is called during CHECK TABLE path. This function mark a vector index as
unusable if needed..
@param[in]     index               exact logical vector index
*/
void mark_unusable_if_needed(dict_index_t *index);

} /* namespace ib_vector */
