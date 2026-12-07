// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

/** @file vector/vector0persist.cc
 KMeans persist interface and factory function */

#include <memory>
#include <string>
#include <utility>

#include <kmeans0index.h>
#include <kmeans0table.h>
#include <kmeans0types.h>
#include <vector0persist.h>
#include "vector0tab_types.h"

namespace ib_vector {

/** Factory method to create a PAGED Persister object
@param[in]      index           the index to be persisted
@param[in]      thr             query thread (Not null when doing DML)
@param[in]      info            DDL info (Not null when doing backfill)
@return a table persister, or nullptr if the index type is unsupported */
template <>
std::shared_ptr<VectorPersist> VectorPersist::create<PersistType::PAGED>(
    KMeansIndex *index, que_thr_t *thr, CreateVectorIndexInfo *info) {
  IndexType idx_type = index->type();
  if (idx_type == IndexType::TREE_SQ) {
    return std::shared_ptr<VectorPersist>(new KMeansTable(index, thr, info));
  } else {
    // persisting other index types to table is not supported yet
    return nullptr;
  }
}

/** Factory method to create a PAGED Persister object
@param[in]      index           the index to be persisted
@param[in]      vector_index    exact logical index whose auxiliary data to load
@return a table persister, or nullptr if the index type is unsupported */
template <>
std::shared_ptr<VectorPersist> VectorPersist::create<PersistType::PAGED>(
    KMeansIndex *index, dict_index_t *vector_index) {
  IndexType idx_type = index->type();
  if (idx_type == IndexType::TREE_SQ) {
    return std::shared_ptr<VectorPersist>(new KMeansTable(index, vector_index));
  } else {
    // persisting other index types to table is not supported yet
    return nullptr;
  }
}

} /* namespace ib_vector */
