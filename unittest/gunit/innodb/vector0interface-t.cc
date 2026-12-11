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
   the program or referenced in this file.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#include <gtest/gtest.h>
#include <memory>

#include <limits>
#include "data0data.h"
#include "dict0dict.h"
#include "dict0mem.h"
#include "mysqld_error.h"
#include "read0types.h"
#include "sql/dd/impl/types/index_impl.h"
#include "sql/dd/properties.h"
#include "sql/key.h"
#include "sql/key_spec.h"
#include "sql/sql_class.h"
#include "unittest/gunit/test_utils.h"

#include "vector0common.h"
#include "vector0interface.h"
#ifdef WITH_IVF_AUX_TABLE
#include "os0event.h"
#include "vector0dd.h"
#include "vector0tab.h"
#endif

namespace innodb_vector_interface_unittest {

namespace {

/** Use the dictionary allocator/deleter: a plain stack dict_index_t would
destroy an rw-lock that was never initialized by dictionary cache insertion. */
std::unique_ptr<dict_index_t, decltype(&dict_mem_index_free)> make_test_index(
    ulint n_fields = 0) {
  return {dict_mem_index_create("test/vector", "vector_index", 0, 0, n_fields),
          dict_mem_index_free};
}

/** One backend-owned key, optionally followed by a storage error. */
class borrowed_source final : public innobase_vector_scan_source {
 public:
  explicit borrowed_source(bool *destroyed = nullptr) : destroyed(destroyed) {}
  ~borrowed_source() override {
    if (destroyed != nullptr) {
      *destroyed = true;
    }
  }
  bool *destroyed;
  std::string bytes{"row"};
  bool returned{false};
  bool fail_after_first{false};
  innobase_vector_scan_result next_candidate(dtuple_t *key,
                                             double *score) override {
    if (returned) {
      return fail_after_first ? innobase_vector_scan_result::ERROR
                              : innobase_vector_scan_result::END;
    }
    returned = true;
    dfield_set_data(dtuple_get_nth_field(key, 0), bytes.data(), bytes.size());
    *score = 1.0;
    return innobase_vector_scan_result::READY;
  }
};

struct borrowed_key {
  mem_heap_t *heap{mem_heap_create(256, UT_LOCATION_HERE)};
  dtuple_t *tuple{dtuple_create(heap, 1)};
  borrowed_key() {
    dtype_set(dfield_get_type(dtuple_get_nth_field(tuple, 0)), DATA_BINARY,
              DATA_NOT_NULL | DATA_BINARY_TYPE, 2048);
  }
  ~borrowed_key() { mem_heap_free(heap); }
  std::string value() const {
    const auto *field = dtuple_get_nth_field(tuple, 0);
    return {static_cast<const char *>(dfield_get_data(field)),
            dfield_get_len(field)};
  }
};

struct lifecycle_events {
  unsigned freed{0};
  unsigned destroyed{0};
  unsigned transferred{0};
  dict_index_t *old_owner{nullptr};
  dict_index_t *new_owner{nullptr};
};

/** Unregistered backend: successful calls prove that the bound implementation,
rather than an algorithm-registry lookup, controls runtime operations. */
class skeletal_vector_index final : public innobase_vector_index {
 public:
  explicit skeletal_vector_index(dict_index_t *index,
                                 lifecycle_events *events = nullptr)
      : innobase_vector_index(
            index, {1, algorithm_id(), VECTOR_INDEX_DISTANCE_NONE, std::nullopt,
                    4, 8}),
        events(events) {}
  ~skeletal_vector_index() override {
    if (events != nullptr) {
      ++events->destroyed;
    }
  }
  void on_index_free() const noexcept override {
    EXPECT_EQ(this, owner()->vector_index);
    if (events != nullptr) {
      ++events->freed;
    }
  }
  dberr_t transfer_to(dict_index_t *destination) noexcept override {
    if (fail_transfer) {
      return DB_OUT_OF_MEMORY;
    }
    auto *old_owner = owner();
    const auto err = innobase_vector_index::transfer_to(destination);
    if (err != DB_SUCCESS) {
      return err;
    }
    EXPECT_EQ(nullptr, old_owner->vector_index);
    EXPECT_EQ(this, destination->vector_index);
    EXPECT_EQ(destination, owner());
    if (events != nullptr) {
      ++events->transferred;
      events->old_owner = old_owner;
      events->new_owner = destination;
    }
    return DB_SUCCESS;
  }
  bool fail_transfer{false};
  lifecycle_events *events;
  std::string owned_metadata;
  static constexpr enum_vector_index_algorithm algorithm_id() {
    return static_cast<enum_vector_index_algorithm>(9999);
  }
  bool create_empty_index(trx_t *) const override { return true; }
  bool finish_build(trx_t *, bool) const override { return true; }
  bool prepare_build(trx_t *) override { return true; }
  bool append_build_entry(const dtuple_t *) const override { return true; }
  bool drop_index(trx_t *, bool dict_locked) const override {
    EXPECT_TRUE(dict_locked);  // This fixture exercises table-drop dispatch.
    EXPECT_NE(nullptr, owner()->table);
    ++drop_calls;
    return !fail_drop;
  }
  innobase_vector_op_result insert_entry(
      const dtuple_t *, const innobase_vector_mutation_context &,
      const innobase_vector_write_context &) const override {
    return innobase_vector_op_result::SUCCESS;
  }
  innobase_vector_op_result delete_entry(
      const innobase_vector_entry_reference &,
      const innobase_vector_mutation_context &,
      const innobase_vector_write_context &) const override {
    return innobase_vector_op_result::SUCCESS;
  }
  innobase_vector_op_result update_entry(
      const innobase_vector_entry_reference &, const dtuple_t *,
      const innobase_vector_mutation_context &,
      const innobase_vector_mutation_context &,
      const innobase_vector_update_fields &,
      const innobase_vector_write_context &) const override {
    return innobase_vector_op_result::SUCCESS;
  }
#ifdef UNIV_DEBUG
  bool debug_validate() const override { return true; }
#endif
  innobase_vector_op_result purge_deleted_entry(
      const dtuple_t *,
      const innobase_vector_mutation_context &) const override {
    if (reject_corrupt && owner()->is_corrupted()) {
      return innobase_vector_op_result::CORRUPTION;
    }
    return innobase_vector_op_result::SUCCESS;
  }
  innobase_vector_op_result rollback_insert(
      const dtuple_t *row,
      const innobase_vector_mutation_context &token) const override {
    ++insert_undo_calls;
    return undo_result(row, nullptr, token);
  }
  innobase_vector_op_result rollback_delete(
      const dtuple_t *row,
      const innobase_vector_mutation_context &token) const override {
    ++delete_undo_calls;
    return undo_result(row, nullptr, token);
  }
  innobase_vector_op_result rollback_update(
      const dtuple_t *row, const dtuple_t *before,
      const innobase_vector_mutation_context &token) const override {
    ++update_undo_calls;
    return undo_result(row, before, token);
  }
  innobase_vector_op_result undo_result(
      const dtuple_t *row, const dtuple_t *before,
      const innobase_vector_mutation_context &token) const {
    if (reject_corrupt && owner()->is_corrupted()) {
      ++undo_calls;
      return innobase_vector_op_result::CORRUPTION;
    }
    if (!undo_results.empty()) {
      EXPECT_EQ(expected_row, row);
      EXPECT_EQ(expected_before, before);
      EXPECT_EQ(123U, token.trx_id);
      EXPECT_EQ(456U, token.roll_ptr);
      EXPECT_FALSE(token.is_ddl_index_build);
      const auto call = undo_calls++;
      if (call < undo_results.size()) {
        return undo_results[call];
      }
      ADD_FAILURE() << "Unexpected extra retry";
      return innobase_vector_op_result::ERROR;
    }
    ++undo_calls;
    return innobase_vector_op_result::SUCCESS;
  }
  std::vector<innobase_vector_op_result> undo_results;
  const dtuple_t *expected_row{nullptr};
  const dtuple_t *expected_before{nullptr};
  mutable unsigned undo_calls{0};
  bool reject_corrupt{false};
  mutable unsigned insert_undo_calls{0};
  mutable unsigned delete_undo_calls{0};
  mutable unsigned update_undo_calls{0};
  bool begin_scan(
      const unsigned char *, uint32_t,
      const innobase_vector_search_request &options,
      innobase_vector_query_cursor *cursor,
      const innobase_vector_scan_context &execution) const override {
    const auto *read_view = execution.read_view;
    ++scan_calls;
    last_options = options;
    last_read_view = read_view;
    /* These tests verify context forwarding and cleanup, not MVCC itself. */
    if (!omit_scan_source) {
      cursor->source = std::make_unique<borrowed_source>();
    }
    return !fail_scan;
  }

  mutable unsigned scan_calls{0};
  mutable innobase_vector_search_request last_options;
  mutable unsigned drop_calls{0};
  bool fail_drop{false};
  mutable const Read_view_interface *last_read_view{nullptr};
  bool fail_scan{false};
  bool omit_scan_source{false};
};

}  // namespace

static bool decode_and_validate_options(const dd::Index &index, KEY *key) {
  if (index.type() != dd::Index::IT_VECTOR) {
    return true;
  }
  KEY decoded;
  decoded.flags = key->flags | HA_VECTOR;
  decoded.algorithm = HA_KEY_ALG_IVF_AUX_TABLE;
  if (decoded.vector_options.load(index.options()) ||
      !innobase_vector_validate_key_options(index, &decoded)) {
    return false;
  }
  key->flags = decoded.flags;
  key->algorithm = decoded.algorithm;
  key->vector_options = decoded.vector_options;
  return true;
}

TEST(vector0interface, transfer_preserves_state_and_disposes_exactly_once) {
  lifecycle_events events;
  dict_table_t table{};
  auto source = make_test_index(), destination = make_test_index();
  source->type |= DICT_VECTOR;
  destination->type |= DICT_VECTOR;
  source->table = destination->table = &table;
  auto *instance = new skeletal_vector_index(source.get(), &events);
  source->vector_index = instance;
  // The instance owns this copy; disposal of the source descriptor's heap is
  // deliberately allowed immediately after transfer.
  instance->owned_metadata = source->name();
  const std::string expected = instance->owned_metadata;
  auto *old_owner = source.get();
  ASSERT_EQ(DB_SUCCESS, instance->transfer_to(destination.get()));
  EXPECT_EQ(nullptr, source->vector_index);
  EXPECT_EQ(instance, destination->vector_index);
  EXPECT_EQ(destination.get(), instance->owner());
  EXPECT_EQ(old_owner, events.old_owner);
  EXPECT_EQ(destination.get(), events.new_owner);
  EXPECT_EQ(1U, events.transferred);
  source.reset();
  EXPECT_EQ(0U, events.freed);
  EXPECT_EQ(0U, events.destroyed);
  EXPECT_EQ(expected, instance->owned_metadata);
  // Also models error cleanup after a successful descriptor transfer.
  destination.reset();
  EXPECT_EQ(1U, events.freed);
  EXPECT_EQ(1U, events.destroyed);
}

TEST(vector0interface, disposal_before_transfer_and_metadata_reset) {
  for (bool reset_metadata : {false, true}) {
    lifecycle_events events;
    auto source = make_test_index();
    source->type |= DICT_VECTOR;
    source->vector_index = new skeletal_vector_index(source.get(), &events);
    if (reset_metadata) {
      ASSERT_TRUE(
          innobase_fill_vector_metadata_from_key(nullptr, source.get()));
      EXPECT_EQ(nullptr, source->vector_index);
      EXPECT_FALSE(source->is_vector());
      EXPECT_EQ(1U, events.freed);
      EXPECT_EQ(1U, events.destroyed);
    }
    source.reset();
    EXPECT_EQ(1U, events.freed);
    EXPECT_EQ(1U, events.destroyed);
    EXPECT_EQ(0U, events.transferred);
  }
}

TEST(vector0interface, failed_transfer_keeps_source_and_destination_disjoint) {
  lifecycle_events events;
  auto source = make_test_index(), destination = make_test_index();
  source->type |= DICT_VECTOR;
  destination->type |= DICT_VECTOR;
  auto *instance = new skeletal_vector_index(source.get(), &events);
  source->vector_index = instance;
  instance->owned_metadata = "prepared build state";
  instance->fail_transfer = true;
  EXPECT_EQ(DB_OUT_OF_MEMORY, instance->transfer_to(destination.get()));
  EXPECT_EQ(instance, source->vector_index);
  EXPECT_EQ(source.get(), instance->owner());
  EXPECT_EQ(nullptr, destination->vector_index);
  EXPECT_EQ("prepared build state", instance->owned_metadata);
  destination.reset();
  EXPECT_EQ(0U, events.freed);
  EXPECT_EQ(0U, events.destroyed);
  source.reset();
  EXPECT_EQ(1U, events.freed);
  EXPECT_EQ(1U, events.destroyed);
  EXPECT_EQ(0U, events.transferred);
}

#ifdef WITH_IVF_AUX_TABLE
TEST(vector0interface, tab_transfer_preserves_info_and_isolates_sibling) {
  // VectorIndexInfo owns a real InnoDB rw-lock. Keep its infrastructure alive
  // until all descriptors and shared runtime references have been destroyed,
  // including when an ASSERT exits this test early.
  my_testing::Server_initializer server;
  server.SetUp();
  struct latch_environment {
    latch_environment() {
      os_event_global_init();
      sync_check_init(1);
    }
    ~latch_environment() {
      sync_check_close();
      os_event_global_destroy();
    }
  } environment;
  // Exercise the registry's independently owned embedded latch as well.
  ib_vector::IndexRegistry registry(1024);
  dict_table_t table{};
  char table_name[] = "test/vector";
  table.name.m_name = table_name;
  dd::Index_impl persisted;
  auto source = make_test_index(1), destination = make_test_index(1);
  source->type |= DICT_VECTOR;
  destination->type |= DICT_VECTOR;
  const innobase_vector_metadata definition{
      1,
      VECTOR_INDEX_ALGORITHM_IVF_AUX_TABLE,
      VECTOR_INDEX_DISTANCE_NONE,
      std::nullopt,
      4,
      8};
  source->table = destination->table = &table;
  source->vector_index =
      innobase_vector_ivf_aux_table_backend()->create_index_state(source.get(),
                                                                  definition);
  ASSERT_NE(nullptr, source->vector_index);
  // Empty private metadata opens an unusable index with its own runtime.
  ASSERT_TRUE(source->vector_index->open_from_dd(persisted.se_private_data()));
  const auto &info = ib_vector::tab_index_info(source.get());
  ASSERT_NE(nullptr, info);
  auto *original_info = info.get();
  std::weak_ptr<ib_vector::VectorIndexInfo> lifetime = info;
  auto sibling = make_test_index(1);
  sibling->type |= DICT_VECTOR;
  sibling->table = &table;
  ASSERT_TRUE(innobase_vector_create_instance(sibling.get(), definition));
  ASSERT_TRUE(sibling->vector_index->open_from_dd(persisted.se_private_data()));
  const auto &sibling_info = ib_vector::tab_index_info(sibling.get());
  ASSERT_NE(nullptr, sibling_info);
  auto *original_sibling_info = sibling_info.get();
  EXPECT_NE(original_info, original_sibling_info);
  ASSERT_EQ(DB_SUCCESS, source->vector_index->transfer_to(destination.get()));
  EXPECT_EQ(original_info, ib_vector::tab_index_info(destination.get()).get());
  EXPECT_EQ(destination.get(), destination->vector_index->owner());
  EXPECT_EQ(nullptr, source->vector_index);
  source.reset();
  EXPECT_FALSE(lifetime.expired());
  EXPECT_EQ(destination.get(), destination->vector_index->owner());
  destination.reset();
  EXPECT_EQ(original_sibling_info,
            ib_vector::tab_index_info(sibling.get()).get());
  EXPECT_EQ(sibling.get(), sibling->vector_index->owner());
  EXPECT_TRUE(lifetime.expired());
}
#endif

TEST(vector0interface, scan_uses_bound_unregistered_backend) {
  dict_table_t table{};
  auto index = make_test_index();
  index->table = &table;
  index->type |= DICT_VECTOR;
  auto &backend = *new skeletal_vector_index(index.get());
  index->vector_index = &backend;
  EXPECT_EQ(nullptr, innobase_vector_resolve_backend(backend.algorithm_id()));
  innobase_vector_query_cursor cursor;
  const unsigned char query[4]{};
  innobase_vector_search_request request;
  request.limit = 1;

  ASSERT_TRUE(innobase_vector_begin_scan(&table, index.get(), query,
                                         sizeof(query), request, &cursor));
  EXPECT_EQ(1U, backend.scan_calls);
  borrowed_key key;
  double score;
  ASSERT_EQ(innobase_vector_scan_result::READY,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));
  EXPECT_EQ("row", key.value());
  EXPECT_EQ(1.0, score);
}

TEST(vector0interface, scan_copies_request_and_rejects_unspecified_ann_limit) {
  dict_table_t table{};
  auto index = make_test_index();
  index->table = &table;
  index->type |= DICT_VECTOR;
  auto &backend = *new skeletal_vector_index(index.get());
  index->vector_index = &backend;
  innobase_vector_query_cursor cursor;
  const unsigned char query[4]{};
  innobase_vector_search_request options;
  options.limit = 19;
  options.post_filter = true;
  options.own_row_changes_upper_bound = 3;
  options.tuning.n_probes = 7;
  options.tuning.max_expansion_postings = 1234;
  ASSERT_TRUE(innobase_vector_begin_scan(&table, index.get(), query,
                                         sizeof(query), options, &cursor));
  EXPECT_EQ(7U, backend.last_options.tuning.n_probes);
  EXPECT_EQ(19U, backend.last_options.limit);
  EXPECT_TRUE(backend.last_options.post_filter);
  EXPECT_EQ(3U, backend.last_options.own_row_changes_upper_bound);
  EXPECT_EQ(1234U, backend.last_options.tuning.max_expansion_postings);
  options.tuning.n_probes = 0;  // The backend resolves its original default.
  EXPECT_TRUE(innobase_vector_begin_scan(&table, index.get(), query,
                                         sizeof(query), options, &cursor));
  EXPECT_EQ(0U, backend.last_options.tuning.n_probes);
  options.tuning.n_probes = 1;
  options.limit = 0;
  EXPECT_FALSE(innobase_vector_begin_scan(&table, index.get(), query,
                                          sizeof(query), options, &cursor));
  EXPECT_EQ(2U, backend.scan_calls);
  dict_table_t other_table{};
  options.limit = 19;
  EXPECT_FALSE(innobase_vector_begin_scan(&other_table, index.get(), query,
                                          sizeof(query), options, &cursor));
  EXPECT_EQ(2U, backend.scan_calls);
}

TEST(vector0interface, ivf_capacity_policy) {
  innobase_vector_search_request request;
  request.limit = 10;
  request.tuning.max_neighbors = 500;
  EXPECT_EQ(10U, innobase_vector_ivf_capacity(request, 0));
  EXPECT_EQ(27U, innobase_vector_ivf_capacity(request, 17));
  EXPECT_EQ(500U, innobase_vector_ivf_capacity(request, 491));
  EXPECT_EQ(500U, innobase_vector_ivf_capacity(
                      request, std::numeric_limits<uint64_t>::max()));
  request.post_filter = true;
  EXPECT_EQ(500U, innobase_vector_ivf_capacity(request, 0));
  EXPECT_EQ(500U, innobase_vector_ivf_capacity(request, 17));
  request.post_filter = false;
  request.limit = 1000;
  EXPECT_EQ(500U, innobase_vector_ivf_capacity(request, 0));
  request.limit = std::numeric_limits<uint64_t>::max();
  EXPECT_EQ(500U, innobase_vector_ivf_capacity(request, request.limit));
  request.tuning.max_neighbors = 0;
  EXPECT_FALSE(innobase_vector_ivf_capacity(request, 0));
  request.tuning.max_neighbors = 500;
  request.limit = 0;
  EXPECT_FALSE(innobase_vector_ivf_capacity(request, 0));
}

TEST(vector0interface, failed_bound_scan_discards_partial_results) {
  dict_table_t table{};
  auto index = make_test_index();
  index->table = &table;
  index->type |= DICT_VECTOR;
  auto &backend = *new skeletal_vector_index(index.get());
  index->vector_index = &backend;
  backend.fail_scan = true;
  bool old_source_destroyed = false;
  innobase_vector_query_cursor cursor;
  cursor.source = std::make_unique<borrowed_source>(&old_source_destroyed);
  const unsigned char query[4]{};
  innobase_vector_search_request request;
  request.limit = 1;
  const ReadView read_view;

  EXPECT_FALSE(innobase_vector_begin_scan(
      &table, index.get(), query, sizeof(query), request, &cursor, &read_view));
  EXPECT_EQ(1U, backend.scan_calls);
  EXPECT_EQ(&read_view, backend.last_read_view);
  EXPECT_FALSE(cursor.source);
  EXPECT_TRUE(old_source_destroyed);
}

TEST(vector0interface, scan_forwards_read_view_and_releases_source) {
  dict_table_t table{};
  auto index = make_test_index();
  index->table = &table;
  index->type |= DICT_VECTOR;
  auto &backend = *new skeletal_vector_index(index.get());
  index->vector_index = &backend;
  innobase_vector_query_cursor cursor;
  const unsigned char query[4]{};
  innobase_vector_search_request request;
  request.limit = 1;
  const ReadView read_view;

  ASSERT_TRUE(innobase_vector_begin_scan(
      &table, index.get(), query, sizeof(query), request, &cursor, &read_view));
  EXPECT_EQ(&read_view, backend.last_read_view);

  innobase_vector_end_scan(&cursor);
  EXPECT_FALSE(cursor.source);

  /* The common dispatcher forwards a missing view; the backend validates it. */
  ASSERT_TRUE(innobase_vector_begin_scan(&table, index.get(), query,
                                         sizeof(query), request, &cursor));
  EXPECT_EQ(nullptr, backend.last_read_view);
  EXPECT_EQ(2U, backend.scan_calls);
}

TEST(vector0interface, undo_retains_tokens_on_retry_and_stops_on_corruption) {
  using R = innobase_vector_op_result;
  for (int kind = 0; kind < 3; ++kind) {
    for (auto final :
         {R::SUCCESS, R::NO_VECTOR_VALUE, R::CORRUPTION, R::ERROR}) {
      dict_table_t table{};
      ut_d(table.magic_n = DICT_TABLE_MAGIC_N);
      dtuple_t row{}, before{};
      auto a = make_test_index(), b = make_test_index(), c = make_test_index();
      for (auto *index : {a.get(), b.get(), c.get()}) {
        index->table = &table;
        index->type |= DICT_VECTOR;
        UT_LIST_ADD_LAST(table.indexes, index);
        ++table.n_vector_indexes;
      }
      auto &first = *new skeletal_vector_index(a.get());
      auto &second = *new skeletal_vector_index(b.get());
      auto &last = *new skeletal_vector_index(c.get());
      a->vector_index = &first;
      b->vector_index = &second;
      c->vector_index = &last;
      second.expected_row = &row;
      second.expected_before = kind == 1 ? &before : nullptr;
      second.undo_results = {R::RETRY, R::RESOURCE_ERROR, final};
      const innobase_vector_mutation_context token{123, 456};
      const auto result =
          kind == 0 ? innobase_vector_on_undo_insert(&table, &row, token)
          : kind == 1
              ? innobase_vector_on_undo_update(&table, &row, &before, token)
              : innobase_vector_on_undo_delete(&table, &row, token);
      EXPECT_EQ(innobase_vector_op_error(final), result);
      EXPECT_EQ(1U, first.undo_calls);  // Do not revisit earlier indexes.
      EXPECT_EQ(3U, second.undo_calls);
      EXPECT_EQ(kind == 0 ? 3U : 0U, second.insert_undo_calls);
      EXPECT_EQ(kind == 1 ? 3U : 0U, second.update_undo_calls);
      EXPECT_EQ(kind == 2 ? 3U : 0U, second.delete_undo_calls);
      EXPECT_EQ(innobase_vector_op_succeeded(final) ? 1U : 0U, last.undo_calls);
      for (auto *index : {a.get(), b.get(), c.get()}) {
        UT_LIST_REMOVE(table.indexes, index);
      }
    }
  }
}

TEST(vector0interface, missing_undo_images_never_reach_a_successful_backend) {
  dict_table_t table{};
  ut_d(table.magic_n = DICT_TABLE_MAGIC_N);
  dtuple_t row{}, before{};
  const innobase_vector_mutation_context token{123, 456};
  auto index = make_test_index();
  index->table = &table;
  UT_LIST_ADD_LAST(table.indexes, index.get());
  // Ordinary tables have no vector work even when no image is supplied.
  EXPECT_EQ(DB_SUCCESS, innobase_vector_on_undo_insert(&table, nullptr, token));
  EXPECT_EQ(DB_SUCCESS,
            innobase_vector_on_undo_update(&table, nullptr, nullptr, token));
  EXPECT_EQ(DB_SUCCESS, innobase_vector_on_undo_delete(&table, nullptr, token));
  EXPECT_EQ(DB_SUCCESS, innobase_vector_on_undo_insert(&table, &row, token));
  EXPECT_EQ(DB_SUCCESS,
            innobase_vector_on_undo_update(&table, &row, &before, token));
  EXPECT_EQ(DB_SUCCESS, innobase_vector_on_undo_delete(&table, &row, token));
  index->table = &table;
  index->type |= DICT_VECTOR;
  auto &backend = *new skeletal_vector_index(index.get());
  index->vector_index = &backend;
  table.n_vector_indexes = 1;
  EXPECT_EQ(DB_VECTOR_INDEX_ERROR,
            innobase_vector_on_undo_insert(&table, nullptr, token));
  EXPECT_EQ(DB_VECTOR_INDEX_ERROR,
            innobase_vector_on_undo_delete(&table, nullptr, token));
  for (const auto *current : {&row, static_cast<dtuple_t *>(nullptr)}) {
    for (const auto *previous : {&before, static_cast<dtuple_t *>(nullptr)}) {
      if (current && previous) {
        continue;
      }
      EXPECT_EQ(DB_VECTOR_INDEX_ERROR, innobase_vector_on_undo_update(
                                           &table, current, previous, token));
    }
  }
  // This backend accepts any tuple. The common adapter must reject bad inputs
  // before allowing one index to report success or starting a later index.
  EXPECT_EQ(0U, backend.undo_calls);
  EXPECT_EQ(DB_SUCCESS,
            innobase_vector_on_undo_update(&table, &row, &before, token));
  EXPECT_EQ(1U, backend.undo_calls);
  UT_LIST_REMOVE(table.indexes, index.get());
}

TEST(vector0interface, marked_corrupt_vector_retains_maintenance_obligation) {
  dict_table_t table{};
  ut_d(table.magic_n = DICT_TABLE_MAGIC_N);
  dtuple_t row{}, before{};
  const innobase_vector_mutation_context token{123, 456};
  auto ordinary = make_test_index(), vector = make_test_index(),
       last = make_test_index();
  for (auto *index : {ordinary.get(), vector.get(), last.get()}) {
    index->table = &table;
    UT_LIST_ADD_LAST(table.indexes, index);
  }
  ordinary->type |= DICT_CORRUPT;
  vector->type |= DICT_CORRUPT;
  vector->type |= DICT_VECTOR;
  // Model a backend that must maintain its own recovery state, even when the
  // index is marked corrupt. The dispatcher must preserve its error.
  auto &rejecting_backend = *new skeletal_vector_index(vector.get());
  rejecting_backend.reject_corrupt = true;
  vector->vector_index = &rejecting_backend;
  table.n_vector_indexes = 1;
  auto *next = ordinary.get();
  dict_table_skip_corrupt_index(next);
  EXPECT_EQ(last.get(), next);  // Preserve the default corruption policy.
  next = ordinary.get();
  dict_table_skip_corrupt_index(next, false);
  EXPECT_EQ(vector.get(), next);  // Maintenance must visit and reject it.
  EXPECT_EQ(DB_CORRUPTION, innobase_vector_on_undo_insert(&table, &row, token));
  EXPECT_EQ(DB_CORRUPTION,
            innobase_vector_on_undo_update(&table, &row, &before, token));
  EXPECT_EQ(DB_CORRUPTION, innobase_vector_on_undo_delete(&table, &row, token));
  EXPECT_EQ(innobase_vector_op_result::CORRUPTION,
            vector->vector_index->purge_deleted_entry(&row, token));
  EXPECT_EQ(3U, rejecting_backend.undo_calls);

  // A backend whose ordinary auxiliary records own recovery may intentionally
  // do nothing for base-row undo. The common dispatcher must still call it.
  innobase_vector_free_instance(vector.get());
  auto &backend = *new skeletal_vector_index(vector.get());
  vector->vector_index = &backend;
  EXPECT_EQ(DB_SUCCESS, innobase_vector_on_undo_insert(&table, &row, token));
  EXPECT_EQ(DB_SUCCESS,
            innobase_vector_on_undo_update(&table, &row, &before, token));
  EXPECT_EQ(DB_SUCCESS, innobase_vector_on_undo_delete(&table, &row, token));
  EXPECT_EQ(3U, backend.undo_calls);
  for (auto *index : {ordinary.get(), vector.get(), last.get()}) {
    UT_LIST_REMOVE(table.indexes, index);
  }
}

TEST(vector0interface,
     table_drop_dispatches_bound_backends_and_propagates_error) {
  dict_table_t table{};
  ut_d(table.magic_n = DICT_TABLE_MAGIC_N);
  auto ordinary = make_test_index();
  auto a = make_test_index();
  auto b = make_test_index();
  auto c = make_test_index();
  for (auto *index : {ordinary.get(), a.get(), b.get(), c.get()}) {
    index->table = &table;
    UT_LIST_ADD_LAST(table.indexes, index);
  }
  auto &first = *new skeletal_vector_index(a.get());
  auto &second = *new skeletal_vector_index(b.get());
  auto &third = *new skeletal_vector_index(c.get());
  a->vector_index = &first;
  b->vector_index = &second;
  c->vector_index = &third;
  for (auto *index : {a.get(), b.get(), c.get()}) {
    index->type |= DICT_VECTOR;
  }

  // An ordinary index has no vector backend and must be skipped.
  EXPECT_TRUE(innobase_vector_on_table_drop(nullptr, &table));
  EXPECT_EQ(1U, first.drop_calls);
  EXPECT_EQ(1U, third.drop_calls);
  EXPECT_EQ(1U, second.drop_calls);
  first.drop_calls = second.drop_calls = third.drop_calls = 0;
  second.fail_drop = true;
  EXPECT_FALSE(innobase_vector_on_table_drop(nullptr, &table));
  EXPECT_EQ(1U, first.drop_calls);
  EXPECT_EQ(0U, third.drop_calls);  // c was not closed after b failed.
  EXPECT_EQ(1U, second.drop_calls);
  EXPECT_FALSE(innobase_vector_on_table_drop(nullptr, nullptr));
  for (auto *index : {ordinary.get(), a.get(), b.get(), c.get()}) {
    UT_LIST_REMOVE(table.indexes, index);
  }
}

TEST(vector0interface, row_build_does_not_implicitly_enable_copy_protocol) {
  auto index = make_test_index();
  skeletal_vector_index backend(index.get());
  borrowed_key entry;
  EXPECT_TRUE(backend.prepare_build(nullptr));
  EXPECT_TRUE(backend.append_build_entry(entry.tuple));
  EXPECT_TRUE(backend.finish_build(nullptr, false));
  EXPECT_FALSE(backend.prepare_copy_build(nullptr));
  EXPECT_FALSE(backend.append_copy_build_entry(entry.tuple));
  EXPECT_FALSE(backend.finish_copy_build());
}

TEST(vector0interface, copy_support_is_an_explicit_backend_capability) {
#ifdef WITH_IVF_AUX_TABLE
  EXPECT_FALSE(innobase_vector_ivf_aux_table_backend()->supports_copy_build());
#endif
}

TEST(vector0interface, borrowed_candidate_keeps_backend_storage_until_close) {
  bool destroyed = false;
  innobase_vector_query_cursor cursor;
  auto producer = std::make_unique<borrowed_source>(&destroyed);
  // Force a separately allocated payload rather than string's inline storage.
  producer->bytes.assign(1024, 'k');
  const void *payload = producer->bytes.data();
  cursor.source = std::move(producer);
  borrowed_key key;
  double score;
  ASSERT_EQ(innobase_vector_scan_result::READY,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));
  EXPECT_EQ(payload, dfield_get_data(dtuple_get_nth_field(key.tuple, 0)));
  EXPECT_EQ(std::string(1024, 'k'), key.value());
  EXPECT_EQ(1.0, score);
  EXPECT_FALSE(producer);
  EXPECT_FALSE(destroyed);
  // Repeated clustered consumers do not advance or invalidate the view.
  EXPECT_EQ(std::string(1024, 'k'), key.value());
  innobase_vector_end_scan(&cursor);
  EXPECT_TRUE(destroyed);
  // Descriptors still belong to the caller, but field bytes are now invalid.
}

TEST(vector0interface, normal_end_is_not_an_error) {
  innobase_vector_query_cursor cursor;
  cursor.source = std::make_unique<borrowed_source>();
  borrowed_key key;
  double score;
  ASSERT_EQ(innobase_vector_scan_result::READY,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));
  EXPECT_EQ(innobase_vector_scan_result::END,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));
  innobase_vector_end_scan(&cursor);
  EXPECT_FALSE(cursor.source);
}

TEST(vector0interface, failed_later_candidate_is_not_successful_end_of_scan) {
  bool destroyed = false;
  innobase_vector_query_cursor cursor;
  auto producer = std::make_unique<borrowed_source>(&destroyed);
  producer->fail_after_first = true;
  cursor.source = std::move(producer);
  borrowed_key key;
  double score;
  ASSERT_EQ(innobase_vector_scan_result::READY,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));
  EXPECT_EQ("row", key.value());
  EXPECT_EQ(innobase_vector_scan_result::ERROR,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));
  EXPECT_FALSE(destroyed);
  // Do not inspect the previous view after a failed advance.
  innobase_vector_end_scan(&cursor);
  EXPECT_TRUE(destroyed);
  EXPECT_FALSE(cursor.source);
  EXPECT_EQ(innobase_vector_scan_result::ERROR,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));
}

TEST(vector0interface, missing_source_is_not_an_empty_scan) {
  innobase_vector_query_cursor cursor;
  borrowed_key key;
  double score = 0;
  EXPECT_EQ(innobase_vector_scan_result::ERROR,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));

  dict_table_t table{};
  auto index = make_test_index();
  index->table = &table;
  index->type |= DICT_VECTOR;
  auto &backend = *new skeletal_vector_index(index.get());
  index->vector_index = &backend;
  backend.omit_scan_source = true;
  const unsigned char query[4]{};
  innobase_vector_search_request request;
  request.limit = 1;
  EXPECT_FALSE(innobase_vector_begin_scan(&table, index.get(), query,
                                          sizeof(query), request, &cursor));
  EXPECT_FALSE(cursor.source);
  EXPECT_EQ(innobase_vector_scan_result::ERROR,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));

  // An initialized source can legitimately be empty; closing it is idempotent.
  auto empty = std::make_unique<borrowed_source>();
  empty->returned = true;
  cursor.source = std::move(empty);
  EXPECT_EQ(innobase_vector_scan_result::END,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));
  innobase_vector_end_scan(&cursor);
  innobase_vector_end_scan(&cursor);
  EXPECT_EQ(innobase_vector_scan_result::ERROR,
            innobase_vector_next_candidate(&cursor, key.tuple, &score));
}

TEST(vector0interface,
     parsed_definition_owns_dimensions_and_preserves_dd_format) {
  std::vector<const innobase_vector_backend *> engines;
#ifdef WITH_IVF_AUX_TABLE
  engines.push_back(innobase_vector_ivf_aux_table_backend());
#endif
  for (const auto *engine : engines) {
    SCOPED_TRACE(engine->algorithm_name());
    for (auto encoding : {Vector_index_encoding::SQ8}) {
      SCOPED_TRACE(static_cast<unsigned>(encoding));
      // The metadata path must not depend on fields already being installed in
      // a dict_index_t. In particular, a long vector is not a 12-bit key
      // prefix.
      const uint32_t dimensions = 12288;
      KEY_PART_INFO part{};
      part.length = dimensions * sizeof(float);
      KEY key{};
      key.flags = HA_VECTOR;
      key.user_defined_key_parts = 1;
      key.key_part = &part;
      const innobase_vector_metadata input{1,
                                           engine->algorithm_id(),
                                           VECTOR_INDEX_DISTANCE_EUCLIDEAN,
                                           encoding,
                                           7,
                                           0};
      ASSERT_TRUE(innobase_vector_set_ivf_key_options(input, &key));
      EXPECT_EQ(HA_KEY_ALG_IVF_AUX_TABLE, key.algorithm);
      auto index = make_test_index();
      ASSERT_TRUE(innobase_fill_vector_metadata_from_key(&key, index.get()));
      EXPECT_EQ(DICT_VECTOR, index->type);
      ASSERT_NE(nullptr, index->vector_index);
      const auto &definition = index->vector_index->metadata();
      EXPECT_EQ(dimensions, definition.dimensions);
      EXPECT_EQ(part.length, definition.byte_length());
      EXPECT_EQ(7U, definition.lists);
      EXPECT_EQ(engine->algorithm_id(), definition.algorithm);
      EXPECT_EQ(VECTOR_INDEX_DISTANCE_EUCLIDEAN, definition.distance);
      EXPECT_EQ(encoding, definition.encoding);

      dd::Index_impl persisted;
      persisted.set_type(dd::Index::IT_VECTOR);
      persisted.set_algorithm(dd::Index::IA_IVF_AUX_TABLE);
      persisted.se_private_data().set("vector_metadata_version", uint32_t{1});
      ASSERT_FALSE(key.vector_options.store(&persisted.options()));
      dd::String_type stored_encoding;
      ASSERT_FALSE(persisted.options().get("encoding", &stored_encoding));
      EXPECT_EQ(encoding == Vector_index_encoding::FLAT ? "FLAT" : "SQ8",
                stored_encoding);

      EXPECT_EQ(3U, persisted.options().size());
      EXPECT_EQ(1U, persisted.se_private_data().size());
      EXPECT_FALSE(persisted.options().exists("dimensions"));
      KEY sql_key;
      sql_key.flags = HA_USES_COMMENT;
      ASSERT_TRUE(decode_and_validate_options(persisted, &sql_key));
      EXPECT_EQ(HA_USES_COMMENT | HA_VECTOR, sql_key.flags);
      EXPECT_EQ(key.vector_options, sql_key.vector_options);
      EXPECT_EQ(key.algorithm, sql_key.algorithm);
      EXPECT_EQ(nullptr, sql_key.key_part);  // TABLE_SHARE is not prepared yet.
      auto reopened = make_test_index();
      sql_key.key_part = &part;
      sql_key.user_defined_key_parts = 1;
      ASSERT_TRUE(
          innobase_fill_vector_metadata_from_key(&sql_key, reopened.get()));
      EXPECT_EQ(DICT_VECTOR, reopened->type);
      EXPECT_EQ(innobase_vector_storage_kind::NONE,
                innobase_vector_storage_kind_for_index(reopened.get()));
      EXPECT_EQ(definition.dimensions,
                reopened->vector_index->metadata().dimensions);
      EXPECT_EQ(definition.lists, reopened->vector_index->metadata().lists);
      EXPECT_EQ(definition.algorithm,
                reopened->vector_index->metadata().algorithm);

      const innobase_vector_scan_cost fallback{12.5, 42.25, 1234.0};
      {
        auto cost = reopened->vector_index->estimate_scan_cost(10, fallback);
        EXPECT_DOUBLE_EQ(fallback.startup_cost, cost.startup_cost);
        EXPECT_DOUBLE_EQ(fallback.total_cost, cost.total_cost);
        EXPECT_DOUBLE_EQ(fallback.output_rows, cost.output_rows);
      }
      // Consuming a temporary descriptor transfers metadata with its instance.
      auto destination = make_test_index();
      destination->type |= DICT_VECTOR;
      ASSERT_EQ(DB_SUCCESS,
                index->vector_index->transfer_to(destination.get()));
      EXPECT_EQ(nullptr, index->vector_index);
      EXPECT_EQ(dimensions, destination->vector_index->metadata().dimensions);
      EXPECT_EQ(7U, destination->vector_index->metadata().lists);
    }
  }
}

TEST(vector0interface, vector_type_bit_survives_dictionary_and_stats_fields) {
  const unsigned ordinary_flags = DICT_UNIQUE | DICT_VIRTUAL | DICT_CORRUPT;
  std::unique_ptr<dict_index_t, decltype(&dict_mem_index_free)> ordinary(
      dict_mem_index_create("test/vector", "ordinary", 0, ordinary_flags, 0),
      dict_mem_index_free);
  EXPECT_EQ(ordinary_flags, ordinary->type);
  EXPECT_FALSE(ordinary->is_vector());

  const unsigned vector_flags = DICT_VECTOR | DICT_VIRTUAL | DICT_CORRUPT;
  std::unique_ptr<dict_index_t, decltype(&dict_mem_index_free)> vector(
      dict_mem_index_create("test/vector", "vector", 0, vector_flags, 0),
      dict_mem_index_free);
  EXPECT_EQ(vector_flags, vector->type);
  EXPECT_TRUE(vector->is_vector());
  EXPECT_FALSE(vector->is_clustered());
  EXPECT_FALSE(dict_index_is_unique(vector.get()));
  EXPECT_FALSE(dict_index_is_spatial(vector.get()));

  dict_index_constructed_stats_t statistics{};
  statistics.type = vector->type;
  EXPECT_EQ(vector_flags, statistics.type);

  // Clearing vector metadata must not discard unrelated index type flags.
  ASSERT_TRUE(innobase_fill_vector_metadata_from_key(nullptr, vector.get()));
  EXPECT_EQ(DICT_VIRTUAL | DICT_CORRUPT, vector->type);
  EXPECT_FALSE(vector->is_vector());
  EXPECT_FALSE(innobase_vector_reclaim_storage(
      innobase_vector_storage_kind::NONE, 0, 0, 0));
}

TEST(vector0interface, auxiliary_parent_metadata_preserves_existing_identity) {
  std::unique_ptr<dd::Properties> properties(
      dd::Properties::parse_properties(""));
  dict_table_t table{};
  // FTS uses the same parent_id member. Absent vector metadata must not reset
  // its relationship, nor mistake an ordinary table for a vector subtable.
  table.parent_id = 17;
  ASSERT_TRUE(innobase_vector_load_auxiliary_metadata(*properties, &table));
  EXPECT_EQ(17U, table.parent_id);
  EXPECT_FALSE(table.is_vector_sub_table);
  for (const char *bad : {"0", "-1", "invalid", "18446744073709551616"}) {
    SCOPED_TRACE(bad);
    properties->set("ivf_aux_table_parent_id", dd::String_type(bad));
    EXPECT_FALSE(innobase_vector_load_auxiliary_metadata(*properties, &table));
    EXPECT_EQ(17U, table.parent_id);
    EXPECT_FALSE(table.is_vector_sub_table);
  }
  // IDs are not truncated at 32 bits; this decoder is also built without TAB.
  properties->set("ivf_aux_table_parent_id", uint64_t{1} << 40);
  ASSERT_TRUE(innobase_vector_load_auxiliary_metadata(*properties, &table));
  EXPECT_EQ(uint64_t{1} << 40, table.parent_id);
  EXPECT_TRUE(table.is_vector_sub_table);
}

#ifdef WITH_IVF_AUX_TABLE
TEST(vector0interface, sql_metadata_load_uses_effective_options) {
  const auto check = [](dd::Index::enum_index_algorithm algorithm,
                        Vector_index_encoding expected_encoding) {
    SCOPED_TRACE(algorithm);
    dd::Index_impl persisted;
    persisted.set_type(dd::Index::IT_MULTIPLE);
    KEY key;
    key.flags = HA_NOSAME;
    ASSERT_TRUE(decode_and_validate_options(persisted, &key));
    EXPECT_EQ(HA_NOSAME, key.flags);
    persisted.set_type(dd::Index::IT_VECTOR);
    persisted.set_algorithm(algorithm);
    persisted.se_private_data().set("vector_metadata_version", uint32_t{1});
    persisted.options().set("distance", dd::String_type("EUCLIDEAN"));
    persisted.options().set(
        "encoding",
        dd::String_type(
            vector_index_encoding_name(expected_encoding)->canonical));
    persisted.options().set("lists", ulong{4});
    ASSERT_TRUE(decode_and_validate_options(persisted, &key));
    EXPECT_EQ(HA_NOSAME | HA_VECTOR, key.flags);
    EXPECT_EQ(VECTOR_INDEX_DISTANCE_EUCLIDEAN, key.vector_options.distance);
    ulong lists;
    Vector_index_encoding encoding;
    ASSERT_TRUE(innobase_vector_decode_ivf_options(key.vector_options, &lists,
                                                   &encoding));
    EXPECT_EQ(expected_encoding, encoding);
    EXPECT_EQ(4U, lists);
  };
  check(dd::Index::IA_IVF_AUX_TABLE, Vector_index_encoding::SQ8);
}

#endif

class VectorMetadataTest : public ::testing::Test {
 protected:
  void SetUp() override {
    server.SetUp();
    saved_error_hook = error_handler_hook;
    // The gunit default hook bypasses THD handlers. Use the Server route so
    // Mock_error_handler checks the exact error and number of reports.
    error_handler_hook = my_message_sql;
  }
  void TearDown() override {
    error_handler_hook = saved_error_hook;
    server.TearDown();
  }
  my_testing::Server_initializer server;
  ErrorHandlerFunctionPointer saved_error_hook{};
};

TEST_F(VectorMetadataTest, DdlPreparationReturnsSuccessAndAdapterReturnsError) {
  std::vector<const innobase_vector_backend *> engines;
#ifdef WITH_IVF_AUX_TABLE
  engines.push_back(innobase_vector_ivf_aux_table_backend());
#endif
  for (const auto *engine : engines) {
    SCOPED_TRACE(engine->algorithm_name());
    KEY_CREATE_INFO info;
    info.algorithm = HA_KEY_ALG_IVF_AUX_TABLE;
    info.vector_options.distance = VECTOR_INDEX_DISTANCE_EUCLIDEAN;
    info.vector_options.lists = 7;
    KEY prepared, adapted;
    ASSERT_TRUE(engine->prepare_ddl_key(server.thd(), info, &prepared));
    ASSERT_FALSE(
        innobase_vector_validate_index_options(server.thd(), info, &adapted));
    EXPECT_EQ(prepared.algorithm, adapted.algorithm);
    EXPECT_EQ(prepared.vector_options, adapted.vector_options);
    EXPECT_TRUE(prepared.vector_options.encoding.has_value());
    EXPECT_FALSE(engine->prepare_ddl_key(server.thd(), info, nullptr));

    info.vector_options.distance = VECTOR_INDEX_DISTANCE_MANHATTAN;
    const auto code = ER_WRONG_USAGE;
    {
      my_testing::Mock_error_handler error(server.thd(), code);
      EXPECT_FALSE(engine->prepare_ddl_key(server.thd(), info, &prepared));
      EXPECT_EQ(1, error.handle_called());
    }
    {
      my_testing::Mock_error_handler error(server.thd(), code);
      EXPECT_TRUE(
          innobase_vector_validate_index_options(server.thd(), info, &adapted));
      EXPECT_EQ(1, error.handle_called());
    }
  }
}

TEST_F(VectorMetadataTest, IvfOptionConversionRequiresBackendSpecificFields) {
  innobase_vector_metadata metadata{1,
                                    VECTOR_INDEX_ALGORITHM_IVF_AUX_TABLE,
                                    VECTOR_INDEX_DISTANCE_EUCLIDEAN,
                                    std::nullopt,
                                    std::nullopt,
                                    3};
  KEY key;
  for (bool with_encoding : {false, true}) {
    if (with_encoding) {
      metadata.encoding = Vector_index_encoding::SQ8;
    }
    my_testing::Mock_error_handler error(server.thd(), ER_NOT_SUPPORTED_YET);
    EXPECT_FALSE(innobase_vector_set_ivf_key_options(metadata, &key));
    EXPECT_EQ(1, error.handle_called());
  }
  metadata.lists = 4;
  EXPECT_TRUE(innobase_vector_set_ivf_key_options(metadata, &key));
  EXPECT_EQ(4U, key.vector_options.lists);
}

TEST_F(VectorMetadataTest, RecognizedMetricsStillRequireBackendSupport) {
  std::vector<const innobase_vector_backend *> engines;
#ifdef WITH_IVF_AUX_TABLE
  engines.push_back(innobase_vector_ivf_aux_table_backend());
#endif
  for (const auto *engine : engines) {
    SCOPED_TRACE(engine->algorithm_name());
    for (auto distance : {VECTOR_INDEX_DISTANCE_MANHATTAN,
                          VECTOR_INDEX_DISTANCE_EUCLIDEAN_SQUARED}) {
      KEY key;
      key.flags = HA_VECTOR;
      key.algorithm = HA_KEY_ALG_IVF_AUX_TABLE;
      key.vector_options.distance = distance;
      key.vector_options.encoding = Vector_index_encoding::SQ8;
      key.vector_options.lists = 4;
      dd::Index_impl persisted;
      persisted.set_type(dd::Index::IT_VECTOR);
      persisted.set_algorithm(dd::Index::IA_IVF_AUX_TABLE);
      persisted.se_private_data().set("vector_metadata_version", uint32_t{1});
      ASSERT_FALSE(key.vector_options.store(&persisted.options()));
      KEY decoded;
      decoded.flags = key.flags;
      decoded.algorithm = key.algorithm;
      ASSERT_FALSE(decoded.vector_options.load(persisted.options()));
      EXPECT_EQ(key.vector_options, decoded.vector_options);
      my_testing::Mock_error_handler error(server.thd(), ER_NOT_SUPPORTED_YET);
      EXPECT_FALSE(engine->validate_dd_definition(persisted, &decoded));
      EXPECT_EQ(1, error.handle_called());
    }
  }
}

#ifdef WITH_IVF_AUX_TABLE
TEST_F(VectorMetadataTest, InvalidOptionsDoNotPublishPartialSqlKeys) {
  struct InvalidProperty {
    const char *name;
    const char *value;  // nullptr removes a required property.
  };
  const InvalidProperty cases[]{
      {"distance", nullptr},
      {"encoding", nullptr},
      {"lists", nullptr},
      {"distance", "unknown"},
      {"encoding", "PQ8"},
      {"lists", "invalid"},
      {"lists", "0"},
      {"lists", "-1"},
      {"lists", "18446744073709551616"},
      // Recognized by SQL, but not supported by these backends.
      {"distance", "MANHATTAN"},
      {"distance", "EUCLIDEAN_SQUARED"},
      {"vector_metadata_version", nullptr},
      {"vector_metadata_version", "2"},
  };
  const auto check = [&](dd::Index::enum_index_algorithm algorithm,
                         const InvalidProperty &bad) {
    SCOPED_TRACE(algorithm);
    SCOPED_TRACE(bad.name);
    SCOPED_TRACE(bad.value == nullptr ? "missing" : bad.value);
    dd::Index_impl persisted;
    persisted.set_type(dd::Index::IT_VECTOR);
    persisted.set_algorithm(algorithm);
    persisted.se_private_data().set("id", uint64_t{123});
    persisted.se_private_data().set("vector_metadata_version", uint32_t{1});
    persisted.options().set("distance", dd::String_type("EUCLIDEAN"));
    persisted.options().set("encoding", dd::String_type("SQ8"));
    persisted.options().set("lists", ulong{4});
    auto &properties = std::string(bad.name) == "vector_metadata_version"
                           ? persisted.se_private_data()
                           : persisted.options();
    if (bad.value == nullptr) {
      properties.remove(bad.name);
    } else {
      properties.set(bad.name, dd::String_type(bad.value));
    }
    KEY key;
    key.flags = HA_USES_COMMENT;
    key.vector_options.lists = 99;
    const auto before = key.vector_options;
    const bool malformed =
        bad.value != nullptr &&
        ((std::string(bad.name) == "distance" &&
          std::string(bad.value) == "unknown") ||
         (std::string(bad.name) == "encoding" &&
          std::string(bad.value) == "PQ8") ||
         (std::string(bad.name) == "lists" && std::string(bad.value) != "0"));
    my_testing::Mock_error_handler error(
        server.thd(), malformed ? ER_INVALID_DD_OBJECT : ER_NOT_SUPPORTED_YET);
    EXPECT_FALSE(decode_and_validate_options(persisted, &key));
    EXPECT_EQ(1, error.handle_called());
    EXPECT_EQ(HA_USES_COMMENT, key.flags);
    EXPECT_EQ(0U, key.flags & HA_VECTOR);
    EXPECT_EQ(HA_KEY_ALG_SE_SPECIFIC, key.algorithm);
    EXPECT_EQ(before, key.vector_options);
  };
  for (const auto &bad : cases) {
    check(dd::Index::IA_IVF_AUX_TABLE, bad);
  }
}
#endif

TEST(vector0interface, non_vector_metadata_clears_bound_backend) {
  auto index = make_test_index();
  index->type |= DICT_VECTOR;
  auto &backend = *new skeletal_vector_index(index.get());
  index->vector_index = &backend;

  ASSERT_TRUE(innobase_fill_vector_metadata_from_key(nullptr, index.get()));
  EXPECT_FALSE(index->is_vector());
  EXPECT_EQ(nullptr, index->vector_index);
}

}  // namespace innodb_vector_interface_unittest
