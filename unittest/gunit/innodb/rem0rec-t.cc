/* Copyright (c) 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is designed to work with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have either included with
   the program or referenced in the documentation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software Foundation,
   Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <string>
#include <vector>

#include "data0data.h"
#include "dict0dict.h"
#include "dict0mem.h"
#include "mem0mem.h"
#include "os0event.h"
#include "page0page.h"
#include "rem0rec.h"
#include "rem0wrec.h"
#include "row0mysql.h"
#include "row0sel.h"
#include "srv0srv.h"
#include "sync0debug.h"
#include "unittest/gunit/benchmark.h"
#include "ut0new.h"

namespace innodb_rem0rec_unittest {

TEST(Rem0rec, CompactNextDisplacementBoundaries) {
  struct Test_case {
    uint16_t field_value;
    bool valid;
  };

  constexpr auto first_valid_positive = REC_N_NEW_EXTRA_BYTES + 1;
  constexpr auto last_valid_negative =
      static_cast<uint16_t>(-REC_N_NEW_EXTRA_BYTES - 1);
  constexpr auto first_invalid_negative =
      static_cast<uint16_t>(-REC_N_NEW_EXTRA_BYTES);

  constexpr Test_case test_cases[] = {
      {0, false},
      {REC_N_NEW_EXTRA_BYTES, false},
      {first_valid_positive, true},
      {(1U << 15) - 1, true},
      {1U << 15, true},
      {last_valid_negative, true},
      {first_invalid_negative, false},
      {UINT16_MAX, false},
  };

  for (const auto &test_case : test_cases) {
    EXPECT_EQ(test_case.valid,
              rec_is_valid_next_displacement(test_case.field_value))
        << test_case.field_value;
  }
}

class Rem0recPageTest : public ::testing::Test {
 protected:
  void SetUp() override {
    m_page = static_cast<page_t *>(
        ut::aligned_zalloc(UNIV_PAGE_SIZE, UNIV_PAGE_SIZE));
    ASSERT_NE(m_page, nullptr);
  }

  void TearDown() override { ut::aligned_free(m_page); }

  page_t *m_page{};
};

TEST_F(Rem0recPageTest, TryGetNextOffsRejectsShortDisplacements) {
  constexpr uint16_t rec_offset = 1024;
  constexpr auto last_valid_negative =
      static_cast<uint16_t>(-REC_N_NEW_EXTRA_BYTES - 1);
  constexpr auto first_invalid_negative =
      static_cast<uint16_t>(-REC_N_NEW_EXTRA_BYTES);
  auto *rec = m_page + rec_offset;

  mach_write_to_2(rec - REC_NEXT, 1);
  EXPECT_FALSE(rec_try_get_next_offs(rec, true).has_value());

  mach_write_to_2(rec - REC_NEXT, REC_N_NEW_EXTRA_BYTES);
  EXPECT_FALSE(rec_try_get_next_offs(rec, true).has_value());

  mach_write_to_2(rec - REC_NEXT, REC_N_NEW_EXTRA_BYTES + 1);
  EXPECT_TRUE(rec_try_get_next_offs(rec, true).has_value());

  mach_write_to_2(rec - REC_NEXT, last_valid_negative);
  EXPECT_TRUE(rec_try_get_next_offs(rec, true).has_value());

  mach_write_to_2(rec - REC_NEXT, first_invalid_negative);
  EXPECT_FALSE(rec_try_get_next_offs(rec, true).has_value());

  mach_write_to_2(rec - REC_NEXT, UINT16_MAX);
  EXPECT_FALSE(rec_try_get_next_offs(rec, true).has_value());
}

TEST_F(Rem0recPageTest, NextOffsetMustNotExceedHeapTop) {
  constexpr uint16_t rec_offset = 512;
  constexpr uint16_t heap_top = 1024;
  auto *rec = m_page + rec_offset;

  page_header_set_field(m_page, nullptr, PAGE_HEAP_TOP, heap_top);

  for (const bool comp : {false, true}) {
    SCOPED_TRACE(comp);
    const auto encode_target = [=](uint16_t target) {
      return comp ? target - rec_offset : target;
    };

    mach_write_to_2(rec - REC_NEXT, encode_target(heap_top - 1));
    EXPECT_TRUE(page_rec_try_get_next_offs(rec, comp).has_value());

    mach_write_to_2(rec - REC_NEXT, encode_target(heap_top));
    EXPECT_TRUE(page_rec_try_get_next_offs(rec, comp).has_value());

    mach_write_to_2(rec - REC_NEXT, encode_target(heap_top + 1));
    EXPECT_FALSE(page_rec_try_get_next_offs(rec, comp).has_value());
  }
}

/* rec_init_offsets_comp_ordinary(): field offsets of COMPACT index records
and of temporary (index build) records. */

struct Column {
  ulint mtype;
  ulint prtype;
  ulint len;
};

/* Value of one field: nullptr for SQL NULL. */
using Value = const char *;

using Offsets = std::array<ulint, REC_OFFS_HEADER_SIZE + 1 + 16>;

/* The latch and event subsystems that dict_mem_*() needs. */
struct Sync_init {
  Sync_init() {
    srv_max_n_threads = srv_sync_array_size + 1;
    os_event_global_init();
    sync_check_init(srv_max_n_threads);
  }
  ~Sync_init() {
    sync_check_close();
    os_event_global_destroy();
  }
};

/* A table with one index over all its columns, and one record built from a
tuple of values. With instant_col >= 0 that column was added by an instant
ADD COLUMN: it is stored last in the record and the record has a version. */
class Record {
 public:
  Record(uint32_t table_flags, const std::vector<Column> &cols,
         const std::vector<Value> &values, bool temp, int instant_col = -1,
         int ext_col = -1)
      : m_values(values), m_temp(temp), m_ext_col(ext_col) {
    const ulint n = cols.size();
    m_table = dict_mem_table_create("test/t", 0, n, 0, 0, table_flags, 0, 0);
    for (ulint i = 0; i < n; i++) {
      m_names.push_back("c" + std::to_string(i));
    }
    for (ulint i = 0; i < n; i++) {
      const int col = static_cast<int>(i);
      uint32_t phy_pos = UINT32_UNDEFINED;
      if (instant_col >= 0) {
        phy_pos = col < instant_col ? i : (col == instant_col ? n - 1 : i - 1);
      }
      dict_mem_table_add_col(m_table, m_table->heap, m_names[i].c_str(),
                             cols[i].mtype, cols[i].prtype, cols[i].len, true,
                             phy_pos,
                             col == instant_col ? 1 : INVALID_ROW_VERSION);
    }
    m_index = dict_mem_index_create(
        "test/t", "i", 0, instant_col >= 0 || ext_col >= 0 ? DICT_CLUSTERED : 0,
        n);
    m_index->table = m_table;
    for (ulint i = 0; i < n; i++) {
      dict_index_add_col(m_index, m_table, m_table->get_col(i), 0, true);
    }
    if (m_index->is_clustered()) {
      m_index->n_uniq = 1;
    }
    if (instant_col >= 0) {
      m_table->current_row_version = 1;
      m_table->initial_col_count = n - 1;
      m_table->current_col_count = n;
      m_table->total_col_count = n;
      m_index->row_versions = true;
      m_index->create_fields_array();
      m_index->create_nullables(1);
    }

    m_heap = mem_heap_create(1024, UT_LOCATION_HERE);
    m_tuple = dtuple_create(m_heap, n);
    for (ulint i = 0; i < n; i++) {
      dfield_t *field = dtuple_get_nth_field(m_tuple, i);
      m_table->get_col(i)->copy_type(dfield_get_type(field));
      if (values[i] == nullptr) {
        dfield_set_null(field);
      } else {
        dfield_set_data(field, values[i], strlen(values[i]));
      }
      if (static_cast<int>(i) == ext_col) {
        dfield_set_ext(field);
      }
    }

    if (temp) {
      ulint extra;
      const ulint size = rec_get_serialize_size(
          m_index, m_tuple->fields, n, nullptr, &extra, MAX_ROW_VERSION);
      m_buf.assign(size, 0);
      m_rec = &m_buf[extra];
      rec_serialize_dtuple(m_rec, m_index, m_tuple->fields, n, nullptr,
                           MAX_ROW_VERSION);
    } else {
      m_buf.assign(rec_get_converted_size(m_index, m_tuple), 0);
      m_rec = rec_convert_dtuple_to_rec(m_buf.data(), m_index, m_tuple);
    }

    rec_offs_set_n_alloc(m_offsets.data(), m_offsets.size());
    rec_offs_set_n_fields(m_offsets.data(), n);
  }

  ~Record() {
    mem_heap_free(m_heap);
    dict_mem_index_free(m_index);
    dict_mem_table_free(m_table);
  }

  void init_offsets() {
    if (m_temp) {
      rec_deserialize_init_offsets(m_rec, m_index, m_offsets.data());
    } else {
      rec_init_offsets_comp_ordinary(m_rec, false, m_index, m_offsets.data());
    }
  }

  void check() {
    init_offsets();
    for (ulint i = 0; i < m_values.size(); i++) {
      ulint len;
      const byte *data =
          rec_get_nth_field(m_index, m_rec, m_offsets.data(), i, &len);
      if (m_values[i] == nullptr) {
        EXPECT_EQ(UNIV_SQL_NULL, len) << "field " << i;
      } else {
        ASSERT_EQ(strlen(m_values[i]), len) << "field " << i;
        EXPECT_EQ(0, memcmp(data, m_values[i], len)) << "field " << i;
      }
      EXPECT_EQ(static_cast<int>(i) == m_ext_col,
                rec_offs_nth_extern(m_index, m_offsets.data(), i) != 0)
          << "field " << i;
    }
  }

  const ulint *offsets() const { return m_offsets.data(); }
  const rec_t *rec() const { return m_rec; }
  dict_table_t *table() const { return m_table; }
  const dict_index_t *index() const { return m_index; }

 private:
  std::vector<Value> m_values;
  bool m_temp;
  int m_ext_col;
  std::vector<std::string> m_names;
  dict_table_t *m_table{};
  dict_index_t *m_index{};
  mem_heap_t *m_heap{};
  dtuple_t *m_tuple{};
  std::vector<byte> m_buf;
  rec_t *m_rec{};
  Offsets m_offsets{};
};

constexpr ulint NOT_NULL = DATA_NOT_NULL;
constexpr uint32_t COMPACT = DICT_TF_COMPACT;
constexpr uint32_t REDUNDANT = 0;

/* Fixed-length NOT NULL columns and one short VARCHAR, like TPC-H lineitem. */
static const std::vector<Column> fixed_cols = {
    {DATA_FIXBINARY, NOT_NULL, 4}, {DATA_FIXBINARY, NOT_NULL, 4},
    {DATA_FIXBINARY, NOT_NULL, 4}, {DATA_FIXBINARY, NOT_NULL, 8},
    {DATA_FIXBINARY, NOT_NULL, 8}, {DATA_FIXBINARY, NOT_NULL, 3},
    {DATA_FIXBINARY, NOT_NULL, 1}, {DATA_VARCHAR, NOT_NULL, 44}};
static const std::vector<Value> fixed_values = {
    "abcd", "efgh", "ijkl", "01234567", "89abcdef", "xyz", "N", "a comment"};

/* Nullable and variable-length columns, including a length stored in two
bytes. */
static const std::vector<Column> mixed_cols = {
    {DATA_FIXBINARY, NOT_NULL, 4}, {DATA_FIXBINARY, 0, 4},
    {DATA_VARCHAR, 0, 20},         {DATA_VARCHAR, NOT_NULL, 300},
    {DATA_FIXBINARY, 0, 8},        {DATA_VARCHAR, 0, 20}};
static const std::string long_value(200, 'v');
static const std::vector<Value> mixed_values = {
    "abcd", nullptr, "short", long_value.c_str(), "01234567", nullptr};

class Rem0recOffsets : public ::testing::Test {
 protected:
  static void SetUpTestCase() { s_sync = new Sync_init; }
  static void TearDownTestCase() { delete s_sync; }
  static Sync_init *s_sync;
};
Sync_init *Rem0recOffsets::s_sync = nullptr;

TEST_F(Rem0recOffsets, CompactFixedNotNull) {
  Record(COMPACT, fixed_cols, fixed_values, false).check();
}

TEST_F(Rem0recOffsets, CompactNullableVariable) {
  Record(COMPACT, mixed_cols, mixed_values, false).check();
}

TEST_F(Rem0recOffsets, CompactNullBitmapOverTwoBytes) {
  const std::vector<Column> cols(10, {DATA_FIXBINARY, 0, 2});
  const std::vector<Value> values = {"a1", nullptr, "a3",    "a4", nullptr,
                                     "a6", "a7",    nullptr, "a9", "b0"};
  Record(COMPACT, cols, values, false).check();
}

TEST_F(Rem0recOffsets, CompactExternalField) {
  const std::vector<Column> cols = {{DATA_FIXBINARY, NOT_NULL, 4},
                                    {DATA_VARCHAR, NOT_NULL, 1000}};
  const std::string ref(BTR_EXTERN_FIELD_REF_SIZE, 'e');
  const std::vector<Value> values = {"abcd", ref.c_str()};
  Record(COMPACT, cols, values, false, -1, 1).check();
}

/* Column 1 was added instantly, so it is stored after column 2. */
TEST_F(Rem0recOffsets, CompactInstantAddedColumn) {
  Record(COMPACT, mixed_cols, mixed_values, false, 1).check();
}

/* A record written before column 1 was added instantly has no value for it:
its offset must point to the column's instant default. */
TEST_F(Rem0recOffsets, CompactRecordBeforeInstantAdd) {
  Record current(COMPACT, mixed_cols, mixed_values, false, 1);
  current.table()->get_col(1)->set_default(
      reinterpret_cast<const byte *>("dflt"), 4, current.table()->heap);

  std::vector<Column> old_cols = mixed_cols;
  std::vector<Value> old_values = mixed_values;
  old_cols.erase(old_cols.begin() + 1);
  old_values.erase(old_values.begin() + 1);
  const Record old(COMPACT, old_cols, old_values, false);

  Offsets offsets{};
  rec_offs_set_n_alloc(offsets.data(), offsets.size());
  rec_offs_set_n_fields(offsets.data(), mixed_cols.size());
  rec_init_offsets_comp_ordinary(old.rec(), false, current.index(),
                                 offsets.data());
  for (ulint i = 0; i < mixed_cols.size(); i++) {
    const Value expected = i == 1 ? "dflt" : mixed_values[i];
    ulint len;
    const byte *data = rec_get_nth_field_instant(old.rec(), offsets.data(), i,
                                                 current.index(), &len);
    if (expected == nullptr) {
      EXPECT_EQ(UNIV_SQL_NULL, len) << "field " << i;
    } else {
      ASSERT_EQ(strlen(expected), len) << "field " << i;
      EXPECT_EQ(0, memcmp(data, expected, len)) << "field " << i;
    }
  }
}

TEST_F(Rem0recOffsets, TempCompact) {
  Record(COMPACT, mixed_cols, mixed_values, true).check();
}

/* A multi-byte CHAR(10) is fixed-length in REDUNDANT but variable-length in
the temporary record format, so a shorter value must keep its own length. */
TEST_F(Rem0recOffsets, TempRedundant) {
  Record(REDUNDANT, mixed_cols, mixed_values, true).check();
  Record(REDUNDANT, fixed_cols, fixed_values, true).check();
  const std::vector<Column> cols = {
      {DATA_FIXBINARY, NOT_NULL, 4},
      {DATA_MYSQL, dtype_form_prtype(MYSQL_TYPE_STRING | DATA_NOT_NULL, 255),
       40},
      {DATA_VARCHAR, NOT_NULL, 20}};
  const std::vector<Value> values = {"abcd", "cccccccccc", "after"};
  Record(REDUNDANT, cols, values, true).check();
}

/* row_sel_field_store_in_mysql_format(): DATA_INT is stored big-endian with
the sign bit flipped, and MySQL expects little-endian. */
TEST_F(Rem0recOffsets, StoreIntInMysqlFormat) {
  const std::vector<Column> cols = {{DATA_INT, NOT_NULL, 8}};
  Record record(COMPACT, cols, {"01234567"}, false);
  for (const ulint len : {1, 2, 3, 4, 5, 6, 7, 8}) {
    for (const bool is_unsigned : {false, true}) {
      for (const int64_t value : {int64_t{-2}, int64_t{1}, int64_t{0x1234}}) {
        const auto u = static_cast<uint64_t>(value);
        std::array<byte, 8> src{}, dest{}, expected{};
        for (ulint k = 0; k < len; k++) {
          src[k] = static_cast<byte>(u >> (8 * (len - 1 - k)));
          expected[k] = static_cast<byte>(u >> (8 * k));
        }
        if (!is_unsigned) {
          src[0] ^= 0x80;
        }
        mysql_row_templ_t templ{};
        templ.type = DATA_INT;
        templ.mysql_col_len = len;
        templ.is_unsigned = is_unsigned;
        row_sel_field_store_in_mysql_format(dest.data(), &templ, record.index(),
                                            0, src.data(), len,
                                            ULINT_UNDEFINED);
        EXPECT_EQ(0, memcmp(dest.data(), expected.data(), len))
            << "len " << len << " unsigned " << is_unsigned << " value "
            << value;
      }
    }
  }
}

static void run_init_offsets(size_t num_iterations,
                             const std::vector<Column> &cols,
                             const std::vector<Value> &values) {
  StopBenchmarkTiming();
  Sync_init sync;
  Record record(COMPACT, cols, values, false);
  ulint sum = 0;
  StartBenchmarkTiming();
  for (size_t i = 0; i < num_iterations; i++) {
    record.init_offsets();
    sum += record.offsets()[REC_OFFS_HEADER_SIZE + cols.size()];
  }
  StopBenchmarkTiming();
  EXPECT_NE(0U, sum);
  /* Reported as record bytes per second, which has a finer resolution than
  the whole nanoseconds per iteration. */
  SetBytesProcessed(num_iterations * rec_offs_size(record.offsets()));
}

static void BM_RecInitOffsetsFixedNotNull(size_t num_iterations) {
  run_init_offsets(num_iterations, fixed_cols, fixed_values);
}
BENCHMARK(BM_RecInitOffsetsFixedNotNull)

static void BM_RecInitOffsetsNullableVariable(size_t num_iterations) {
  run_init_offsets(num_iterations, mixed_cols, mixed_values);
}
BENCHMARK(BM_RecInitOffsetsNullableVariable)

}  // namespace innodb_rem0rec_unittest
