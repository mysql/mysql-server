// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "vector0tab_types.h"

#include "data0data.h"
#include "db0err.h"
#include "dict0mem.h"
#include "mem0mem.h"
#include "rem0types.h"
#include "univ.i"

namespace ib_vector {
/* Reads primary key from a physical record and serialize it to a buffer.
@param[in]  rec    physical record on index page
@param[in]  index  clustered index handle
@param[in]  heap   heap to allocate memory
@return [own] pointer to the buffer and its length */
std::pair<byte *, uint16_t> write_pk_from_rec(const rec_t *rec,
                                              const dict_index_t *index,
                                              mem_heap_t *heap);
/* Reads primary key from a data tuple and serialize it to a buffer.
@param[in]  tuple  tuple holding row data
@param[in]  index  clustered index handle
@param[in]  heap   heap to allocate memory
@return [own] pointer to the buffer and its length */
std::pair<byte *, uint16_t> write_pk_from_tuple(const dtuple_t *tuple,
                                                const dict_index_t *index,
                                                mem_heap_t *heap);

/** Decode a borrowed IVF_AUX_TABLE PK into caller-owned typed key descriptors.
No allocation or copy of payload bytes. input must outlive all uses of output.
Validates the complete encoding before changing any output field. */
bool pk_bytes_to_tuple_view(std::string_view input, const dict_index_t *index,
                            dtuple_t *output);

/** Returns the fixed length of the primary key iff entire PK consists of only
fixed length fields.
@param[in]    index   clustered index handle
@return the fixed length of the primary key or zero if the key has variable
length fields. */
uint16_t get_pk_fixed_len(const dict_index_t *index);
} /* namespace ib_vector */
