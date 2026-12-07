// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

#include "vector0pk.h"

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

#include "data0data.h"
#include "dict0dict.h"
#include "dict0mem.h"
#include "dict0types.h"
#include "mach0data.h"
#include "mem0mem.h"
#include "my_dbug.h"
#include "rem0cmp.h"
#include "rem0rec.h"
#include "row0sel.h"
#include "sql/item.h"
#include "sql/sql_const.h"
#include "univ.i"
#include "ut0core.h"
#include "ut0dbg.h"
#include "ut0log.h"
#include "ut0new.h"

namespace ib_vector {

/* ==========Serialization of primary key===========

KMeans stores docids in std::string format. We need to store primary key as
docid. This module implements a scheme to serialize a primary key to string.
We have not been very frugal in terms of bytes needed to serialize a primary
key. But we should work fine for most typical cases e.g.: where we have single
column BIGINT primary key, we'll need nine bytes to serialize.

Note that we can have maximum of MAX_REF_PARTS (16) columns in primary key and
the total prefix length of prefixes is limited to MAX_KEY_LENGTH (3072). We
create a byte array from the primary key and then convert it into a base64
string. The format of byte array is:
* First byte stores number of variable length columns
* 2 bytes each for prefix lengths of each variable length column in the same
order as they appear in the index
* prefix data of each field

Note we don't store the length of fixed length columns as we can always get this
from index definition.

Example:
PK = c1 BIGINT, c2(30) VARCHAR, c3(500) VARBINARY, c4 INT
Serialized PK:
byte offset  value
0             2
1 - 2         prefix len of c2
3 - 4         prefix len of c3
5 -           c1, c2, c3, c4 values concatenated */

/** Marker for fixed field lenghts. Note it is safe to use this value
as primary key can have a maximum prefix length of 3072 */
#define FIXED_FIELD_LEN_MARKER std::numeric_limits<uint16_t>::max()

/* Size in bytes needed to serialize primary key
@param[in]    prefix_len    total length of all prefixes in the primary key
@param[in]    var_fields    number of variable length fields
@return number of bytes neeed to serialize */
static uint16_t pk_serialized_size(uint16_t prefix_len, uint8_t var_fields) {
  /* First byte to store number of variable length fields. Two bytes each to
   * store the length of variable length fields and then the field data. */
  ut_ad(prefix_len <= MAX_KEY_LENGTH);
  ut_ad(var_fields <= MAX_REF_PARTS);
  return var_fields * 2 + prefix_len + 1;
}

/* Write first byte and lengths of variable length fields to the buffer
@param[in]        index       clustered index handle
@param[in]        var_fields  number of variable length fields
@param[in]        var_lens    array of holding lengths of variable length fields
@param[in, out]   buf         buffer to write the lengths to
@return pointing to first byte after the writes */
static byte *pk_write_lengths(const dict_index_t *index, uint8_t var_fields,
                              uint16_t *var_lens, byte *buf) {
  ut_ad(var_fields <= MAX_REF_PARTS);
  byte *ptr = buf;
  ulint n_fields = dict_index_get_n_unique_in_tree(index);
  mach_write_to_1(ptr, var_fields);
  ++ptr;
  for (ulint i = 0; i < n_fields; i++) {
    if (var_lens[i] == FIXED_FIELD_LEN_MARKER) {
      ut_ad(index->get_field(i)->fixed_len);
    } else {
      ut_ad(!index->get_field(i)->fixed_len);
      ut_ad(var_lens[i] <= MAX_KEY_LENGTH);
      mach_write_to_2(ptr, var_lens[i]);
      ptr += 2;
    }
  }
  return ptr;
}

/* Reads primary key from a physical record and serialize it to a buffer.
@param[in]  rec    physical record on index page
@param[in]  index  clustered index handle
@param[in]  heap   heap to allocate memory
@return [own] pointer to the buffer and its length */
std::pair<byte *, uint16_t> write_pk_from_rec(const rec_t *rec,
                                              const dict_index_t *index,
                                              mem_heap_t *heap) {
  const byte *lens;

  ut_a(index->is_clustered());
  ut_a(dict_table_is_comp(index->table));
  ut_ad(rec_get_status(rec) == REC_STATUS_ORDINARY);

  ulint n_fields = dict_index_get_n_unique_in_tree(index);
  ut_a(n_fields);

  {
    uint16_t ndf = 0;
    uint16_t n_null = 0;
    row_version_t row_version = MAX_ROW_VERSION;
    const byte *nulls = nullptr;
    /* We are really only interested in lens. This takes us to the location on
    physical record where lengths of variable length fields are stored. Note
    that rec_t pointer grows both ways. Forward is the data while meta data
    including the lengths of variable length fields are backwards.
    Why don't we care about null fields? Because all primary key fields must be
    non-null. We check for that below. */
    rec_init_null_and_len_comp(rec, index, &nulls, &lens, &n_null, ndf,
                               row_version);
  }

  ulint prefix_len = 0;
  uint8_t var_fields = 0;
  uint16_t var_lens[MAX_REF_PARTS];
  ut_a(n_fields <= MAX_REF_PARTS);

  /* read the lengths of fields 0..n */
  for (ulint i = 0; i < n_fields; i++) {
    const dict_field_t *field;
    const dict_col_t *col;

    field = index->get_field(i);
    col = field->col;

    ut_a(col->prtype & DATA_NOT_NULL);
    if (field->fixed_len) {
      prefix_len += field->fixed_len;
      /* We don't store the length of fixed length columns. */
      var_lens[i] = FIXED_FIELD_LEN_MARKER;
    } else {
      ulint len = *lens--;
      /* If the maximum length of the column is up
      to 255 bytes, the actual length is always
      stored in one byte. If the maximum length is
      more than 255 bytes, the actual length is
      stored in one byte for 0..127.  The length
      will be encoded in two bytes when it is 128 or
      more, or when the column is stored externally. */
      if (DATA_BIG_COL(col)) {
        if (len & 0x80) {
          /* 1exxxxxx */
          len &= 0x3f;
          len <<= 8;
          len |= *lens--;
          UNIV_PREFETCH_R(lens);
        }
      }
      ut_ad(len <= MAX_KEY_LENGTH);
      prefix_len += len;
      var_lens[i] = len;
      ++var_fields;
    }
  }

  uint16_t serialized_size = pk_serialized_size(prefix_len, var_fields);
  auto buf = static_cast<byte *>(mem_heap_alloc(heap, serialized_size));
  ut_a(buf);
  auto ptr = pk_write_lengths(index, var_fields, var_lens, buf);
  memcpy(ptr, rec, prefix_len);
  return std::pair<byte *, uint16_t>(buf, serialized_size);
}

/* Reads primary key from a data tuple and serialize it to a buffer.
@param[in]  tuple  tuple holding row data
@param[in]  index  clustered index handle
@param[in]  heap   heap to allocate memory
@return [own] pointer to the buffer and its length */
std::pair<byte *, uint16_t> write_pk_from_tuple(const dtuple_t *tuple,
                                                const dict_index_t *index,
                                                mem_heap_t *heap) {
  ut_a(index->is_clustered());
  ut_a(dict_table_is_comp(index->table));

  ulint n_fields = dict_index_get_n_unique_in_tree(index);
  ut_a(n_fields);

  ulint prefix_len = 0;
  uint8_t var_fields = 0;
  uint16_t var_lens[MAX_REF_PARTS];
  ut_a(n_fields <= MAX_REF_PARTS);

  /* read the lengths of fields 0..n */
  for (ulint i = 0; i < n_fields; i++) {
    const dict_field_t *dict_field = index->get_field(i);
    [[maybe_unused]] const dict_col_t *col = dict_field->col;
    ut_ad(col->prtype & DATA_NOT_NULL);

    const dfield_t *field = &tuple->fields[i];
    ut_ad(!dfield_is_ext(field));
    ut_ad(!dfield_is_null(field));

    if (dict_field->fixed_len) {
      ut_ad(dfield_get_len(field) == dict_field->fixed_len);
      prefix_len += dict_field->fixed_len;
      var_lens[i] = FIXED_FIELD_LEN_MARKER;
    } else {
      ulint len = dfield_get_len(field);
      prefix_len += len;
      var_lens[i] = len;
      ++var_fields;
    }
  }

  uint16_t serialized_size = pk_serialized_size(prefix_len, var_fields);
  auto buf = static_cast<byte *>(mem_heap_alloc(heap, serialized_size));
  ut_a(buf);
  auto ptr = pk_write_lengths(index, var_fields, var_lens, buf);
  /* Write fields 0..n */
  for (ulint i = 0; i < n_fields; i++) {
    const dfield_t *field = &tuple->fields[i];

    ulint len = dfield_get_len(field);
    ut_ad(ptr + len <= buf + serialized_size);
    memcpy(ptr, dfield_get_data(field), len);
    ptr += len;
  }
  return std::pair<byte *, uint16_t>(buf, serialized_size);
}

bool pk_bytes_to_tuple_view(std::string_view input, const dict_index_t *index,
                            dtuple_t *output) {
  if (index == nullptr || !index->is_clustered() || output == nullptr ||
      input.empty()) {
    return false;
  }
  const ulint fields = dict_index_get_n_unique_in_tree(index);
  if (fields == 0 || fields > MAX_REF_PARTS ||
      dtuple_get_n_fields(output) != fields) {
    return false;
  }

  const auto *bytes = reinterpret_cast<const byte *>(input.data());
  const unsigned variable_fields = bytes[0];
  if (variable_fields > fields) {
    return false;
  }
  const size_t header = 1 + 2 * variable_fields;
  if (header > input.size()) {
    return false;
  }

  ulint lengths[MAX_REF_PARTS];
  size_t length_offset = 1;
  size_t payload_size = 0;
  for (ulint i = 0; i < fields; ++i) {
    const auto *field = index->get_field(i);
    const auto *type = dfield_get_type(dtuple_get_nth_field(output, i));
    if (field->col == nullptr || type->mtype != field->col->mtype ||
        type->prtype != field->col->prtype || type->len != field->col->len ||
        type->mbminmaxlen != field->col->mbminmaxlen) {
      return false;
    }
    if (!(field->col->prtype & DATA_NOT_NULL)) {
      return false;
    }
    ulint length = field->fixed_len;
    if (length == 0) {
      if (length_offset + 2 > header) {
        return false;
      }
      length = mach_read_from_2(bytes + length_offset);
      length_offset += 2;
    }
    if (length > MAX_KEY_LENGTH || length > field->col->get_max_size() ||
        length > input.size() - header - payload_size) {
      return false;
    }
    lengths[i] = length;
    payload_size += length;
  }
  if (length_offset != header || header + payload_size != input.size()) {
    return false;
  }

  auto *data = bytes + header;
  for (ulint i = 0; i < fields; ++i) {
    dfield_set_data(dtuple_get_nth_field(output, i), data, lengths[i]);
    data += lengths[i];
  }
  return true;
}

uint16_t get_pk_fixed_len(const dict_index_t *index) {
  ut_a(index->is_clustered());
  ut_a(dict_table_is_comp(index->table));

  ulint n_fields = dict_index_get_n_unique_in_tree(index);
  ut_a(n_fields);
  ut_a(n_fields <= MAX_REF_PARTS);

  uint16_t fixed_len = 0;
  for (ulint i = 0; i < n_fields; i++) {
    const dict_field_t *dict_field = index->get_field(i);
    ut_ad(dict_field->col->prtype & DATA_NOT_NULL);
    if (dict_field->fixed_len) {
      fixed_len += dict_field->fixed_len;
    } else {
      /* If there are any variable length fields, return 0. */
      return 0;
    }
  }
  /* We have only fixed length fields. We add one extra byte for PK header. */
  return fixed_len + 1;
}
} /* namespace ib_vector */
