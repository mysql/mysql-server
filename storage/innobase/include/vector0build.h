// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

#pragma once
#include "data0data.h"

#include "kmeans0index.h"
#include "row0undo.h"
#include "row0upd.h"
#include "trx0rec.h"
#include "univ.i"
#include "vector0dd.h"

namespace ib_vector {
/* Checks if embedding is NULL
@param[in]  index       clustered index
@param[in]  rec         record on index page
@param[in]  offsets     offsets into the rec
@param[in]  vector_pos  position of the vector column in the row
@return true if embedding is NULL */
bool embedding_is_null(const dict_index_t *index, const rec_t *rec,
                       ulint *offsets, ulint vector_pos);

/* Copies embedding from a record on the page.
@param[in]  index       clustered index
@param[in]  rec         record on index page
@param[in]  offsets     offsets into the rec
@param[in]  vector_pos  position of the vector column in the row
@param[in]  dimensions  expected dimension of the selected logical index
@param[in]  heap        heap from where memory is allocated
@param[out] embedding   populated only when the value matches the index
dimension
@return actual byte length, or UNIV_SQL_NULL if vector data was not present.
The caller must validate the returned length before using embedding. */
ulint copy_embedding_from_rec(const dict_index_t *index, const rec_t *rec,
                              ulint *offsets, ulint vector_pos,
                              uint32_t dimensions, mem_heap_t *heap,
                              Vector &embedding);

/* Copies embedding from a record on the page.
@param[in]  index       clustered index
@param[in]  rec         record on index page
@param[in]  offsets     offsets into the rec
@param[in]  vector_pos  position of the vector column in the row
@param[in]  heap        heap from where memory is allocated
@return pair of data and len. UNIV_SQL_NULL if embedding is NULL. */
std::pair<byte *, ulint> get_embedding_from_rec(const dict_index_t *index,
                                                const rec_t *rec,
                                                ulint *offsets,
                                                ulint vector_pos,
                                                mem_heap_t *heap);

} /* namespace ib_vector */
