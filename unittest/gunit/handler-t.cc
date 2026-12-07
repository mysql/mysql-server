/* Copyright (c) 2012, 2026, Oracle and/or its affiliates.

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
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#include "unittest/gunit/handler-t.h"

#include <stddef.h>
#include <sys/types.h>

#include <limits>

#include "scope_guard.h"
#include "sql/dd/impl/properties_impl.h"
#include "sql/dd/impl/types/index_impl.h"
#include "sql/dd/impl/types/table_impl.h"
#include "sql/item_func.h"
#include "sql/key_spec.h"
#include "sql/sql_class.h"
#include "sql/sql_executor.h"
#include "sql_string.h"
#include "unittest/gunit/fake_table.h"
#include "unittest/gunit/mock_field_datetime.h"
#include "unittest/gunit/test_utils.h"

namespace {

TEST(VectorIndexOptions, DdCodecPreservesTypesAndPresence) {
  dd::Index_impl index;
  // The DD property schema is shared by all index types.
  EXPECT_TRUE(index.options().valid_key("distance"));
  index.set_type(dd::Index::IT_VECTOR);
  EXPECT_TRUE(index.options().valid_key("distance"));
  EXPECT_TRUE(index.options().valid_key("lists"));
  EXPECT_TRUE(index.options().valid_key("encoding"));
  EXPECT_FALSE(index.options().valid_key("metric"));
  EXPECT_FALSE(index.options().valid_key("probes"));
  EXPECT_FALSE(index.options().valid_key("unknown_option"));
  index.options().set("flags", uint64_t{17});
  for (auto distance :
       {VECTOR_INDEX_DISTANCE_EUCLIDEAN, VECTOR_INDEX_DISTANCE_COSINE,
        VECTOR_INDEX_DISTANCE_DOT, VECTOR_INDEX_DISTANCE_MANHATTAN,
        VECTOR_INDEX_DISTANCE_EUCLIDEAN_SQUARED}) {
    for (auto encoding :
         {Vector_index_encoding::FLAT, Vector_index_encoding::SQ8}) {
      for (uint64_t lists :
           {uint64_t{0}, std::numeric_limits<uint64_t>::max()}) {
        Vector_index_options original;
        original.distance = distance;
        original.encoding = encoding;
        original.lists = lists;
        ASSERT_FALSE(original.store(&index.options()));
        Vector_index_options decoded;
        ASSERT_FALSE(decoded.load(index.options()));
        EXPECT_EQ(original, decoded);
      }
    }
  }
  // An algorithm need not use every common field. Absence is preserved and
  // the backend, not the codec, decides whether this definition makes sense.
  Vector_index_options absent;
  ASSERT_FALSE(absent.store(&index.options()));
  EXPECT_EQ(1U, index.options().size());
  EXPECT_TRUE(index.options().exists("flags"));
  Vector_index_options decoded;
  decoded.lists = 42;
  ASSERT_FALSE(decoded.load(index.options()));
  EXPECT_EQ(absent, decoded);
}

TEST(VectorIndexOptions, MalformedDdDoesNotPublishPartialOptions) {
  my_testing::Server_initializer server;
  server.SetUp();
  const auto cleanup = create_scope_guard([&] { server.TearDown(); });
  const auto saved_error_hook = error_handler_hook.load();
  error_handler_hook = my_message_sql;
  const auto restore =
      create_scope_guard([&] { error_handler_hook = saved_error_hook; });
  for (const auto &raw :
       {"lists=-1", "lists=18446744073709551616", "lists=", "lists=4.5",
        "lists= 4", "distance=L2", "distance=unknown", "encoding=PQ8",
        "metric=EUCLIDEAN", "unknown_option=1", "probes=4"}) {
    SCOPED_TRACE(raw);
    dd::Properties_impl properties;
    ASSERT_FALSE(properties.insert_values(raw));
    Vector_index_options decoded;
    decoded.lists = 42;
    const auto before = decoded;
    my_testing::Mock_error_handler error(server.thd(), ER_INVALID_DD_OBJECT);
    EXPECT_TRUE(decoded.load(properties));
    EXPECT_EQ(1, error.handle_called());
    EXPECT_EQ(before, decoded);
  }
}

TEST(VectorIndexOptions, CommonMetricVocabulary) {
  my_testing::Server_initializer server;
  server.SetUp();
  const auto cleanup = create_scope_guard([&] { server.TearDown(); });
  struct Metric {
    const char *name;
    enum_vector_index_distance value;
  };
  for (const auto &metric :
       {Metric{"EUCLIDEAN", VECTOR_INDEX_DISTANCE_EUCLIDEAN},
        Metric{"MANHATTAN", VECTOR_INDEX_DISTANCE_MANHATTAN},
        Metric{"EUCLIDEAN_SQUARED", VECTOR_INDEX_DISTANCE_EUCLIDEAN_SQUARED},
        Metric{"COSINE", VECTOR_INDEX_DISTANCE_COSINE},
        Metric{"DOT", VECTOR_INDEX_DISTANCE_DOT}}) {
    Vector_index_options options;
    ASSERT_FALSE(options.set_option({STRING_WITH_LEN("distance")}, std::nullopt,
                                    {metric.name, strlen(metric.name)}));
    EXPECT_EQ(metric.value, options.distance);
    String input(metric.name, strlen(metric.name), &my_charset_latin1);
    String output;
    ASSERT_FALSE(options.append_sql(&output, HA_KEY_ALG_IVF_AUX_TABLE));
    EXPECT_EQ(
        std::string(" USING IVF_AUX_TABLE (distance=") + metric.name + ")",
        std::string(output.ptr(), output.length()));
  }
}

TEST(VectorIndexOptions, CanonicalSqlKeepsExistingSpellings) {
  Vector_index_options definition;
  definition.distance = VECTOR_INDEX_DISTANCE_DOT;
  definition.lists = 37;
  definition.encoding = Vector_index_encoding::SQ8;
  String output;
  ASSERT_FALSE(definition.append_sql(&output, HA_KEY_ALG_IVF_AUX_TABLE));
  EXPECT_STREQ(" USING IVF_AUX_TABLE (distance=DOT, lists=37, encoding=sq8)",
               output.c_ptr_safe());
}

TEST(VectorIndexOptions, ShowRejectsInvalidEncoding) {
  Vector_index_options options;
  options.distance = VECTOR_INDEX_DISTANCE_EUCLIDEAN;
  options.encoding = static_cast<Vector_index_encoding>(255);
  String output;
  EXPECT_TRUE(options.append_sql(&output, HA_KEY_ALG_IVF_AUX_TABLE));
  EXPECT_EQ(0, output.length());
}

TEST(VectorIndexOptions, TypedValuesDoNotBorrowInputStorage) {
  Vector_index_options definition;
  {
    char value[] = " EuClIdEaN ";
    ASSERT_FALSE(definition.set_option({STRING_WITH_LEN("DiStAnCe")},
                                       std::nullopt,
                                       {value, sizeof(value) - 1}));
    value[0] = 'x';
    ASSERT_FALSE(definition.set_option({STRING_WITH_LEN("encoding")},
                                       std::nullopt, {STRING_WITH_LEN("Sq8")}));
    ASSERT_FALSE(
        definition.set_option({STRING_WITH_LEN("LISTS")}, 37, {nullptr, 0}));
  }
  EXPECT_EQ(VECTOR_INDEX_DISTANCE_EUCLIDEAN, definition.distance);
  EXPECT_EQ(Vector_index_encoding::SQ8, definition.encoding);
  EXPECT_EQ(37U, definition.lists);
  auto copy = definition;
  definition.lists = 38;
  EXPECT_EQ(37U, copy.lists);
  EXPECT_NE(definition, copy);
  definition = copy;
  EXPECT_EQ(definition, copy);
}

TEST(VectorIndexOptions, OmittedOptionsDifferFromExplicitZero) {
  Vector_index_options definition;
  EXPECT_FALSE(definition.distance.has_value());
  EXPECT_FALSE(definition.encoding.has_value());
  EXPECT_FALSE(definition.lists.has_value());
  const auto absent = definition;
  ASSERT_FALSE(
      definition.set_option({STRING_WITH_LEN("lists")}, 0, {nullptr, 0}));
  EXPECT_TRUE(definition.lists.has_value());
  EXPECT_EQ(0U, *definition.lists);
  EXPECT_NE(absent, definition);
}

TEST(VectorIndexOptions, PreservesUnsigned64BitOptions) {
  Vector_index_options options;
  ASSERT_FALSE(options.set_option({STRING_WITH_LEN("lists")},
                                  std::numeric_limits<uint64_t>::max(),
                                  {nullptr, 0}));
  EXPECT_EQ(std::numeric_limits<uint64_t>::max(), options.lists);
  options.distance = VECTOR_INDEX_DISTANCE_EUCLIDEAN;
  String output;
  ASSERT_FALSE(options.append_sql(&output, HA_KEY_ALG_IVF_AUX_TABLE));
  EXPECT_STREQ(
      " USING IVF_AUX_TABLE (distance=EUCLIDEAN, lists=18446744073709551615)",
      output.c_ptr_safe());
}

TEST(VectorIndexOptions, RejectsInvalidOptionsWithoutChangingTheValue) {
  my_testing::Server_initializer server;
  server.SetUp();
  const auto cleanup = create_scope_guard([&] { server.TearDown(); });
  // Route my_error() through the THD so each rejected option must emit exactly
  // one diagnostic, rather than merely returning an error status.
  const ErrorHandlerFunctionPointer saved_error_hook = error_handler_hook;
  error_handler_hook = my_message_sql;
  const auto restore_error_hook =
      create_scope_guard([&] { error_handler_hook = saved_error_hook; });
  Vector_index_options definition;
  const auto reject = [&](LEX_CSTRING name, std::optional<uint64_t> number,
                          LEX_CSTRING text) {
    const auto before = definition;
    my_testing::Mock_error_handler error(server.thd(), ER_WRONG_USAGE);
    EXPECT_TRUE(definition.set_option(name, number, text));
    EXPECT_EQ(1, error.handle_called());
    EXPECT_EQ(before, definition);
  };
  reject({STRING_WITH_LEN("lists")}, std::nullopt, {STRING_WITH_LEN("37")});
  reject({STRING_WITH_LEN("distance")}, 1, {nullptr, 0});
  reject({STRING_WITH_LEN("distance")}, std::nullopt, {STRING_WITH_LEN("L2")});
  reject({STRING_WITH_LEN("encoding")}, 1, {nullptr, 0});
  reject({STRING_WITH_LEN("distance")}, std::nullopt,
         {STRING_WITH_LEN("EUCLIDEAN\0bad")});
  reject({STRING_WITH_LEN("encoding")}, std::nullopt,
         {STRING_WITH_LEN("sq8\0bad")});
  reject({STRING_WITH_LEN("gipk")}, std::nullopt, {STRING_WITH_LEN("blah")});
  reject({STRING_WITH_LEN("algorithm")}, std::nullopt,
         {STRING_WITH_LEN("IVF_AUX_TABLE")});
  ASSERT_FALSE(
      definition.set_option({STRING_WITH_LEN("lists")}, 0, {nullptr, 0}));
  reject({STRING_WITH_LEN("LISTS")}, 4, {nullptr, 0});
  ASSERT_FALSE(definition.set_option({STRING_WITH_LEN("distance")},
                                     std::nullopt,
                                     {STRING_WITH_LEN("euclidean")}));
  reject({STRING_WITH_LEN("DISTANCE")}, std::nullopt,
         {STRING_WITH_LEN("euclidean")});
  ASSERT_FALSE(definition.set_option({STRING_WITH_LEN("encoding")},
                                     std::nullopt, {STRING_WITH_LEN("flat")}));
  reject({STRING_WITH_LEN("ENCODING")}, std::nullopt,
         {STRING_WITH_LEN("flat")});
}

using my_testing::Mock_error_handler;
using my_testing::Server_initializer;

using ::testing::StrictMock;

class HandlerTest : public ::testing::Test {
 protected:
  void SetUp() override { initializer.SetUp(); }
  void TearDown() override { initializer.TearDown(); }

  THD *thd() { return initializer.thd(); }

  Server_initializer initializer;
};

/**
  Some handler error returns are passed on to report_handler_error()
  which will:
    - ignore errors like END_OF_FILE
    - print most errors to the error log
    - pass the error code back to handler::print_error()
 */
TEST_F(HandlerTest, ReportErrorHandler) {
  Mock_field_datetime field_datetime;
  Fake_TABLE *table = static_cast<Fake_TABLE *>(field_datetime.table);
  handlerton *hton = nullptr;
  StrictMock<Mock_HANDLER> mock_handler(hton, table->get_share());
  table->set_handler(&mock_handler);

  // This error should be ignored.
  EXPECT_EQ(-1, report_handler_error(table, HA_ERR_END_OF_FILE));

  // This one should not be printed to stderr, but passed on to the handler.
  EXPECT_CALL(mock_handler, print_error(HA_ERR_TABLE_DEF_CHANGED, 0)).Times(1);
  EXPECT_EQ(1, report_handler_error(table, HA_ERR_TABLE_DEF_CHANGED));
}

TEST_F(HandlerTest, CopyBuildRequiresSuccessfulBulkCompletion) {
  class CopyHandler : public Base_mock_HANDLER {
   public:
    using Base_mock_HANDLER::Base_mock_HANDLER;
    int end_bulk_insert() override {
      finished = true;
      return error;
    }
    int finish_copy_build(dd::Table *definition) override {
      EXPECT_TRUE(finished);
      EXPECT_EQ(expected, definition);
      ++builds;
      if (build_error != 0) return build_error;
      ++updates;
      return 0;
    }
    dd::Table *expected{nullptr};
    bool finished{false};
    int error{0};
    int build_error{0};
    unsigned builds{0};
    unsigned updates{0};
  };
  Mock_field_datetime field;
  auto *table = static_cast<Fake_TABLE *>(field.table);
  table->get_share()->tmp_table = INTERNAL_TMP_TABLE;
  CopyHandler file(nullptr, table->get_share());
  dd::Table_impl definition;
  file.expected = &definition;

  EXPECT_EQ(0, file.ha_end_bulk_insert());
  EXPECT_TRUE(file.finished);
  EXPECT_EQ(0U, file.builds);
  EXPECT_EQ(0U, file.updates);  // Ordinary bulk insertion has no DD handoff.
  file.finished = false;
  EXPECT_EQ(0, file.ha_end_bulk_insert(nullptr));
  EXPECT_TRUE(file.finished);  // Failed COPY must still run bulk cleanup.
  EXPECT_EQ(0U,
            file.builds);  // It withholds the definition to skip completion.
  file.finished = false;
  file.error = HA_ERR_GENERIC;
  EXPECT_EQ(HA_ERR_GENERIC, file.ha_end_bulk_insert(&definition));
  EXPECT_EQ(0U, file.builds);
  EXPECT_EQ(0U, file.updates);  // A failed build must not publish its options.
  file.finished = false;
  file.error = 0;
  file.build_error = HA_ERR_OUT_OF_MEM;
  EXPECT_EQ(HA_ERR_OUT_OF_MEM, file.ha_end_bulk_insert(&definition));
  EXPECT_EQ(1U, file.builds);
  EXPECT_EQ(0U, file.updates);  // Completion failure reaches the DDL caller.
  file.finished = false;
  file.build_error = 0;
  EXPECT_EQ(0, file.ha_end_bulk_insert(&definition));
  EXPECT_EQ(2U, file.builds);
  EXPECT_EQ(1U, file.updates);
}

TEST_F(HandlerTest, DistanceScanCostDefaultsToReadCost) {
  class ReadCostHandler : public Mock_HANDLER {
   public:
    using Mock_HANDLER::Mock_HANDLER;
    Cost_estimate read_cost(uint index, double ranges, double rows) override {
      EXPECT_EQ(2, index);
      EXPECT_DOUBLE_EQ(1.0, ranges);
      EXPECT_DOUBLE_EQ(1234.0, rows);
      ++calls;
      Cost_estimate cost;
      cost.add_io(17.5);
      cost.add_cpu(3.0);
      return cost;
    }
    int calls = 0;
  };
  Mock_field_datetime field;
  auto *table = static_cast<Fake_TABLE *>(field.table);
  ReadCostHandler file(nullptr, table->get_share());
  for (ha_rows limit : {ha_rows{7}, HA_POS_ERROR}) {
    const auto estimate = file.distance_scan_cost(2, limit, 1234.0);
    EXPECT_DOUBLE_EQ(0.0, estimate.startup_cost);
    EXPECT_DOUBLE_EQ(20.5, estimate.total_cost);
    // LIMIT is a demand hint. The default must not cap pre-filter cardinality.
    EXPECT_DOUBLE_EQ(1234.0, estimate.output_rows);
  }
  EXPECT_EQ(2, file.calls);
}

TEST_F(HandlerTest, VectorDefinitionsRequireExplicitSupportAndValidation) {
  Mock_field_datetime field;
  auto *table = static_cast<Fake_TABLE *>(field.table);
  Mock_HANDLER ordinary(nullptr, table->get_share());
  EXPECT_FALSE(ordinary.is_index_algorithm_supported(HA_KEY_ALG_IVF_AUX_TABLE));

  class VectorHandlerWithoutValidator : public Mock_HANDLER {
   public:
    using Mock_HANDLER::Mock_HANDLER;
    bool is_index_algorithm_supported(ha_key_alg algorithm) const override {
      return algorithm == HA_KEY_ALG_IVF_AUX_TABLE;
    }
  };
  VectorHandlerWithoutValidator file(nullptr, table->get_share());
  EXPECT_TRUE(file.is_index_algorithm_supported(HA_KEY_ALG_IVF_AUX_TABLE));
  KEY_CREATE_INFO create_info;
  KEY key;
  // my_error() otherwise reaches gunit's global hook, bypassing this THD's
  // handler. Exercise the real Server error route and restore it on every exit.
  const ErrorHandlerFunctionPointer saved_error_hook = error_handler_hook;
  error_handler_hook = my_message_sql;
  const auto restore_error_hook =
      create_scope_guard([&] { error_handler_hook = saved_error_hook; });
  Mock_error_handler error_handler(thd(), ER_NOT_SUPPORTED_YET);
  EXPECT_TRUE(file.validate_vector_index_options(thd(), create_info, &key));
  EXPECT_EQ(1, error_handler.handle_called());
}

TEST_F(HandlerTest, TableInMemoryEstimate) {
  Mock_field_datetime field_datetime;
  Fake_TABLE *table = static_cast<Fake_TABLE *>(field_datetime.table);
  handlerton *hton = nullptr;
  StrictMock<Mock_HANDLER> mock_handler(hton, table->get_share());
  table->set_handler(&mock_handler);

  // Verify that the handler does not know the buffer size
  EXPECT_EQ(mock_handler.get_memory_buffer_size(), -1);
  /*
    The implementation of table_in_memory_estimate() assumes that the
    memory buffer is 100 MB if the storage engine does not report the
    size of its memory buffer.
  */
  const uint mem_buf_size = 100 * 1024 * 1024;

  /*
    Define representative table sizes to use in tests.
  */
  // Table that is less than 20% of memory buffer
  const uint table_size_small = static_cast<uint>(mem_buf_size * 0.19);
  // Table that is larger than 20% but less than 100% of memory buffer
  const uint table_size_medium = mem_buf_size / 2;
  // Table that is larger than memory buffer
  const uint table_size_large = mem_buf_size * 2;

  /*
    Verify that the default table in memory estimate for a handler has been
    correctly initialized.
  */
  EXPECT_EQ(mock_handler.stats.table_in_mem_estimate,
            IN_MEMORY_ESTIMATE_UNKNOWN);

  /*
    Test with a table that is less than 20% of memory buffer. This should
    be entirely in the memory buffer.
  */
  mock_handler.stats.data_file_length = table_size_small;
  EXPECT_EQ(mock_handler.table_in_memory_estimate(), 1.0);

  /*
    Test with a medium sized table that is more than 20% but less than
    100% of the memory buffer size.
  */
  mock_handler.stats.data_file_length = table_size_medium;
  EXPECT_GT(mock_handler.table_in_memory_estimate(), 0.0);
  EXPECT_LT(mock_handler.table_in_memory_estimate(), 1.0);

  /*
    Test with a huge table. This should not be in memory at all.
  */
  mock_handler.stats.data_file_length = table_size_large;
  EXPECT_EQ(mock_handler.table_in_memory_estimate(), 0.0);

  /*
    Simulate that the storage engine has reported that 50 percent of the
    table is in a memory buffer.
  */
  mock_handler.stats.table_in_mem_estimate = 0.5;

  /*
    Set the table size to be less than 20 percent but larger than 10K.
  */
  mock_handler.stats.data_file_length = table_size_small;
  EXPECT_DOUBLE_EQ(mock_handler.table_in_memory_estimate(), 0.5);

  /*
    Set the table size to be larger than 20 percent but less than 100 percent.
  */
  mock_handler.stats.data_file_length = table_size_medium;
  EXPECT_DOUBLE_EQ(mock_handler.table_in_memory_estimate(), 0.5);

  /*
    Set the table size to be larger than the memory buffer.
  */
  mock_handler.stats.data_file_length = table_size_large;
  EXPECT_DOUBLE_EQ(mock_handler.table_in_memory_estimate(), 0.5);
}

TEST_F(HandlerTest, IndexInMemoryEstimate) {
  Mock_field_datetime field_datetime;
  Fake_TABLE *table = static_cast<Fake_TABLE *>(field_datetime.table);
  handlerton *hton = nullptr;
  NiceMock<Mock_HANDLER> mock_handler(hton, table->get_share());
  table->set_handler(&mock_handler);
  mock_handler.change_table_ptr(table, table->get_share());
  const uint key_no = 0;

  // Verify that the handler does not know the buffer size
  EXPECT_EQ(mock_handler.get_memory_buffer_size(), -1);
  /*
    The implementation of index_in_memory_estimate() assumes that the
    memory buffer is 100 MB if the storage engine does not report the
    size of its memory buffer.
  */
  const uint mem_buf_size = 100 * 1024 * 1024;

  /*
    Define representative table and index sizes to use in tests.
  */
  // Index that is less than 20% of memory buffer
  const uint index_size_small = static_cast<uint>(mem_buf_size * 0.19);
  // Index that is larger than 20% but less than 100% of memory buffer
  const uint index_size_medium = mem_buf_size / 2;
  // Index that is larger than memory buffer
  const uint index_size_large = mem_buf_size * 2;

  // Initialize the estimate for how much of the index that is in memory
  table->key_info[key_no].set_in_memory_estimate(IN_MEMORY_ESTIMATE_UNKNOWN);

  /*
    Test with an index that is less than 20% of memory buffer. This should
    be entirely in the memory buffer.
  */
  mock_handler.stats.index_file_length = index_size_small;
  EXPECT_EQ(mock_handler.index_in_memory_estimate(key_no), 1.0);

  /*
    Test with a medium sized index that is more than 20% but less than
    100% of the memory buffer size.
  */
  mock_handler.stats.index_file_length = index_size_medium;
  EXPECT_GT(mock_handler.index_in_memory_estimate(key_no), 0.0);
  EXPECT_LT(mock_handler.index_in_memory_estimate(key_no), 1.0);

  /*
    Test with a huge index. This should not be in memory at all.
  */
  mock_handler.stats.index_file_length = index_size_large;
  EXPECT_EQ(mock_handler.index_in_memory_estimate(key_no), 0.0);

  /*
    Simulate that the storage engine has reported that 50 percent of the
    index is in a memory buffer.
  */
  table->key_info[key_no].set_in_memory_estimate(0.5);

  /*
    Set the index size to be less than 20 percent but larger than 10K.
  */
  mock_handler.stats.index_file_length = index_size_small;
  EXPECT_DOUBLE_EQ(mock_handler.index_in_memory_estimate(key_no), 0.5);

  /*
    Set the index size to be larger than 20 percent but less than 100 percent.
  */
  mock_handler.stats.index_file_length = index_size_medium;
  EXPECT_DOUBLE_EQ(mock_handler.index_in_memory_estimate(key_no), 0.5);

  /*
    Set the index size to be larger than the memory buffer.
  */
  mock_handler.stats.index_file_length = index_size_large;
  EXPECT_DOUBLE_EQ(mock_handler.index_in_memory_estimate(key_no), 0.5);
}

TEST_F(HandlerTest, SamplingInterfaceAllRows) {
  Mock_field_datetime field_datetime;
  Fake_TABLE *table = static_cast<Fake_TABLE *>(field_datetime.table);
  StrictMock<Mock_SAMPLING_HANDLER> mock_handler(nullptr, table,
                                                 table->get_share());
  table->set_handler(&mock_handler);

  uchar buffer[8];
  void *scan_ctx = nullptr;

  // rnd_init should be called exactly one time by ha_sample_init.
  EXPECT_CALL(mock_handler, rnd_init(true)).Times(1);
  EXPECT_EQ(mock_handler.ha_sample_init(scan_ctx, 100.0, 0,
                                        enum_sampling_method::SYSTEM, false),
            0);
  EXPECT_EQ(mock_handler.inited, handler::SAMPLING);

  /*
    Since we have set the sampling rate to 100%, all rows should be returned.
    Thus, rnd_next should be called exactly as many times as ha_sample_next().
  */
  const int num_iterations = 100;
  EXPECT_CALL(mock_handler, rnd_next(buffer)).Times(num_iterations);

  for (int i = 0; i < num_iterations; ++i)
    mock_handler.ha_sample_next(scan_ctx, buffer);

  // rnd_end should be called exactly one time by ha_sample_end.
  EXPECT_CALL(mock_handler, rnd_end()).Times(1);
  EXPECT_EQ(mock_handler.ha_sample_end(scan_ctx), 0);
  EXPECT_EQ(mock_handler.inited, handler::NONE);
}

TEST_F(HandlerTest, SamplingInterfaceNoRows) {
  Mock_field_datetime field_datetime;
  Fake_TABLE *table = reinterpret_cast<Fake_TABLE *>(field_datetime.table);
  StrictMock<Mock_SAMPLING_HANDLER> mock_handler(nullptr, table,
                                                 table->get_share());
  table->set_handler(&mock_handler);

  uchar buffer[8];
  void *scan_ctx = nullptr;

  // rnd_init should be called exactly one time by ha_sample_init.
  EXPECT_CALL(mock_handler, rnd_init(true)).Times(1);
  EXPECT_EQ(mock_handler.ha_sample_init(scan_ctx, 0.0, 0,
                                        enum_sampling_method::SYSTEM, false),
            0);
  EXPECT_EQ(mock_handler.inited, handler::SAMPLING);

  /*
    Since we have set the sampling rate to 0%, no rows should be returned. Thus,
    rnd_next should never be called.
  */
  EXPECT_CALL(mock_handler, rnd_next(buffer)).Times(0);

  for (int i = 0; i < 100; ++i) mock_handler.ha_sample_next(scan_ctx, buffer);

  // rnd_end should be called exactly one time by ha_sample_end.
  EXPECT_CALL(mock_handler, rnd_end()).Times(1);
  EXPECT_EQ(mock_handler.ha_sample_end(scan_ctx), 0);
  EXPECT_EQ(mock_handler.inited, handler::NONE);
}

}  // namespace
