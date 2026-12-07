/*****************************************************************************
Copyright (c) 2026, Oracle and/or its affiliates.
*****************************************************************************/

/** @file vector0common.cc
Shared InnoDB vector-index initialization and lifecycle helpers.

Backend selection happens when SQL/DD metadata initializes an index. Runtime
operations use the cached dict_index_t::vector_index directly. This file
retains shared table-level cleanup/undo, visible-row validation, and scan-cursor
handling; it does not provide forwarding wrappers for individual backend
operations.

Public operations are documented in vector0common.h. File-local dispatch
helpers are documented beside their definitions below.
*/

#include "vector0common.h"

#ifndef UNIV_HOTBACKUP

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <thread>

#include <my_base.h>

#include "current_thd.h"
#include "dd/properties.h"
#include "debug_sync.h"
#include "dict0dict.h"
#include "dict0mem.h"
#include "ha_prototypes.h"
#include "mysqld_error.h"
#include "que0que.h"
#include "row0mysql.h"
#include "sql/dd/types/index.h"
#include "sql/field.h"
#include "sql/key.h"
#include "sql/key_spec.h"
#include "trx0trx.h"
#include "ut0log.h"
#include "vector0interface.h"
#ifdef WITH_IVF_AUX_TABLE
#include "vector0tab.h"
#endif

bool innobase_vector_load_auxiliary_metadata(const dd::Properties &metadata,
                                             dict_table_t *table) {
  constexpr const char *parent_property = "ivf_aux_table_parent_id";
  if (!metadata.exists(parent_property)) {
    return true;
  }
  dd::String_type text;
  table_id_t parent_id = 0;
  if (metadata.get(parent_property, &text) ||
      dd::Properties::from_str(text, &parent_id) || parent_id == 0) {
    return false;
  }
  table->parent_id = parent_id;
  table->is_vector_sub_table = true;
  return true;
}

std::optional<uint64_t> innobase_vector_ivf_capacity(
    const innobase_vector_search_request &request, uint64_t replacements) {
  const uint64_t cap = request.tuning.max_neighbors;
  if (cap == 0 || request.limit == 0) {
    return std::nullopt;
  }
  if (request.post_filter || request.limit >= cap) {
    return cap;
  }
  return request.limit + std::min(replacements, cap - request.limit);
}

namespace {

// Startup/shutdown are serialized by InnoDB's server lifecycle. Record each
// attempted backend before entering its initializer, so abort also cleans up
// the initializer that failed. Abort must wait for srv_init_abort() to stop
// startup threads; do not release backend state inside innobase_vector_init().
size_t started_backends = 0;

/** @name Backend registration and selection
@{ */

/**
Return the explicit list of vector backends registered by this server.

Creation and metadata loading use this registry to construct owned per-index
instances. DDL recovery also uses it without requiring a live descriptor.
DML, undo, purge, and scans never search the registry.

@return Registered vector backend implementations.
*/
const auto &innobase_vector_registered_backends() {
#ifdef WITH_IVF_AUX_TABLE
  static const std::array backends = {innobase_vector_ivf_aux_table_backend()};
#else
  static const std::array<const innobase_vector_backend *, 0> backends{};
#endif
  return backends;
}

/** @} */

}  // namespace

dberr_t innobase_vector_init() {
  ut_ad(started_backends == 0);
  for (const auto *backend : innobase_vector_registered_backends()) {
    ++started_backends;
    try {
      const auto error = backend->on_startup();
      if (error != DB_SUCCESS) {
        return error;
      }
    } catch (const std::bad_alloc &) {
      return DB_OUT_OF_MEMORY;
    }
  }
  DBUG_EXECUTE_IF("vector_backend_startup_fail_after_init", {
    ib::info()
        << "Injected vector backend startup failure after initialization";
    return DB_ERROR;
  });
  return DB_SUCCESS;
}

void innobase_vector_shutdown() {
  const auto &backends = innobase_vector_registered_backends();
  while (started_backends != 0) {
    backends[--started_backends]->on_shutdown();
  }
}

void innobase_vector_startup_abort() {
  const auto &backends = innobase_vector_registered_backends();
  while (started_backends != 0) {
    backends[--started_backends]->on_failed_startup();
  }
}

innobase_vector_storage_kind innobase_vector_storage_kind_for_index(
    const dict_index_t *index) {
  if (index == nullptr || !index->is_vector() || !index->vector_index) {
    return innobase_vector_storage_kind::NONE;
  }
  const auto *backend = innobase_vector_resolve_backend(
      index->vector_index->metadata().algorithm);
  return backend == nullptr ? innobase_vector_storage_kind::NONE
                            : backend->reclamation_kind();
}

bool innobase_vector_reclaim_storage(innobase_vector_storage_kind kind,
                                     uint32_t space_id, uint32_t root_page,
                                     uint64_t index_id) {
  if (kind == innobase_vector_storage_kind::NONE) {
    return false;
  }
  for (const auto *backend : innobase_vector_registered_backends()) {
    if (backend != nullptr && backend->reclamation_kind() == kind) {
      return backend->reclaim_storage(space_id, root_page, index_id);
    }
  }
  return false;
}

/**
  Look up the backend from persisted algorithm metadata.

  Only initialization consults the registry. Open indexes retain the selected
  implementation, so their runtime operations do not repeat this lookup.
*/
const innobase_vector_backend *innobase_vector_resolve_backend(
    enum_vector_index_algorithm algorithm) {
  for (const auto *backend : innobase_vector_registered_backends()) {
    if (backend != nullptr && backend->algorithm_id() == algorithm) {
      return backend;
    }
  }
  return nullptr;
}

const innobase_vector_backend *innobase_vector_resolve_backend(const KEY *key) {
  if (key == nullptr || (key->flags & HA_VECTOR) == 0) {
    return nullptr;
  }
  switch (key->algorithm) {
    case HA_KEY_ALG_IVF_AUX_TABLE:
      return innobase_vector_resolve_backend(
          VECTOR_INDEX_ALGORITHM_IVF_AUX_TABLE);
    default:
      return nullptr;
  }
}

bool innobase_vector_validate_index_options(THD *thd,
                                            const KEY_CREATE_INFO &create_info,
                                            KEY *key_info) {
  if (key_info == nullptr) {
    return true;
  }

  KEY discriminator;
  discriminator.flags = HA_VECTOR;
  discriminator.algorithm = create_info.algorithm;
  const auto *backend = innobase_vector_resolve_backend(&discriminator);

  if (backend == nullptr) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "USING vector algorithm");
    return true;
  }

  // The Server-facing adapter returns true on error. Backend callbacks
  // consistently return true on success.
  return !backend->prepare_ddl_key(thd, create_info, key_info);
}

dberr_t innobase_vector_index::transfer_to(dict_index_t *destination) noexcept {
  ut_a(m_owner != nullptr && m_owner->vector_index == this);
  ut_a(destination != nullptr && destination != m_owner);
  ut_a(destination->vector_index == nullptr);
  auto *source = m_owner;
  source->vector_index = nullptr;
  destination->vector_index = this;
  m_owner = destination;
  return DB_SUCCESS;
}

void innobase_vector_free_instance(dict_index_t *index) noexcept {
  if (index == nullptr || index->vector_index == nullptr) {
    return;
  }
  auto *instance = index->vector_index;
  ut_ad(instance->owner() == index);
  instance->on_index_free();
  index->vector_index = nullptr;
  delete instance;
}

bool innobase_vector_create_instance(
    dict_index_t *index, const innobase_vector_metadata &definition) {
  ut_ad(index != nullptr && index->vector_index == nullptr);
  const auto *backend = innobase_vector_resolve_backend(definition.algorithm);
  if (backend == nullptr) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "vector index algorithm");
    index->type &= ~DICT_VECTOR;
    return false;
  }
  try {
    index->vector_index = backend->create_index_state(index, definition);
  } catch (const std::bad_alloc &) {
    // Factories may use throwing or nothrow allocation. Neither may publish
    // partial state or attach resources before returning the owned object.
  }
  if (index->vector_index == nullptr) {
    my_error(ER_OUT_OF_RESOURCES, MYF(0));
    index->type &= ~DICT_VECTOR;
    return false;
  }
  ut_ad(index->vector_index->owner() == index);
  return true;
}

bool innobase_fill_vector_metadata_from_key(const KEY *key,
                                            dict_index_t *index) {
  if (index == nullptr) {
    return false;
  }

  /* Do not retain an implementation from an earlier definition or publish
  one for unsupported metadata. Bind only after the backend validates it. */
  innobase_vector_free_instance(index);
  index->type &= ~DICT_VECTOR;
  if (key == nullptr || (key->flags & HA_VECTOR) == 0) {
    return true;
  }

  const innobase_vector_backend *backend = innobase_vector_resolve_backend(key);
  if (backend == nullptr) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "vector index metadata");
    return false;
  }

  innobase_vector_metadata definition;
  if (!backend->fill_metadata_from_key(key, &definition)) {
    return false;
  }
  if (key->user_defined_key_parts != 1 || key->key_part == nullptr ||
      key->key_part[0].length == 0 ||
      key->key_part[0].length % sizeof(float) != 0) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "vector index dimensions");
    return false;
  }
  definition.dimensions = key->key_part[0].length / sizeof(float);
  index->type |= DICT_VECTOR;
  return innobase_vector_create_instance(index, definition);
}

bool innobase_vector_set_ivf_key_options(
    const innobase_vector_metadata &metadata, KEY *key) {
  Vector_index_options definition;
  ha_key_alg algorithm;
  switch (metadata.algorithm) {
    case VECTOR_INDEX_ALGORITHM_IVF_AUX_TABLE:
      algorithm = HA_KEY_ALG_IVF_AUX_TABLE;
      break;
    default:
      my_error(ER_NOT_SUPPORTED_YET, MYF(0), "vector index algorithm");
      return false;
  }
  // These options are required by the IVF backends, not by the generic API.
  if (!metadata.encoding || !metadata.lists) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "IVF index options");
    return false;
  }
  if (*metadata.encoding != Vector_index_encoding::FLAT &&
      *metadata.encoding != Vector_index_encoding::SQ8) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "vector index encoding");
    return false;
  }
  definition.encoding = metadata.encoding;
  definition.distance = metadata.distance;
  definition.lists = metadata.lists;
  key->algorithm = algorithm;
  key->vector_options = definition;
  return true;
}

bool innobase_vector_decode_ivf_options(const Vector_index_options &definition,
                                        ulong *lists,
                                        Vector_index_encoding *encoding) {
  if (!definition.lists.has_value() || !definition.encoding.has_value() ||
      *definition.lists > std::numeric_limits<ulong>::max()) {
    return false;
  }
  if (*definition.encoding != Vector_index_encoding::FLAT &&
      *definition.encoding != Vector_index_encoding::SQ8) {
    return false;
  }
  *encoding = *definition.encoding;
  *lists = static_cast<ulong>(*definition.lists);
  return true;
}

bool innobase_vector_validate_key_options(const dd::Index &index,
                                          const KEY *key) {
  if (index.type() != dd::Index::IT_VECTOR) {
    return true;
  }
  const auto *backend = innobase_vector_resolve_backend(key);
  if (backend == nullptr) {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "vector index algorithm");
    return false;
  }
  return backend->validate_dd_definition(index, key);
}

bool innobase_vector_validate_ivf_key_options(
    const dd::Index &index, const KEY *key,
    const innobase_vector_backend &backend) {
  // The backend owns required options and their supported combinations. The
  // common decoder must not turn missing persisted values into new defaults.
  innobase_vector_metadata metadata;
  if (!backend.fill_metadata_from_key(key, &metadata)) {
    return false;
  }
  const bool preparing = index.se_private_data().empty();
  if (!preparing) {
    dd::String_type version;
    uint32_t storage_version;
    if (metadata.lists == 0 ||
        !index.se_private_data().exists("vector_metadata_version") ||
        index.se_private_data().get("vector_metadata_version", &version) ||
        version.empty() ||
        version.find_first_not_of("0123456789") != version.npos ||
        dd::Properties::from_str(version, &storage_version) ||
        storage_version != 1) {
      my_error(ER_NOT_SUPPORTED_YET, MYF(0), "vector index metadata");
      return false;
    }
  }
  return true;
}

void innobase_vector_store_ivf_options(
    const innobase_vector_metadata &definition, dd::Properties *options) {
  KEY key;
  const bool converted = innobase_vector_set_ivf_key_options(definition, &key);
  ut_a(converted);
  const bool failed = key.vector_options.store(options);
  ut_a(!failed);
}

bool innobase_vector_finish_copy(dict_table_t *table) {
  if (table == nullptr || !table->skip_alter_undo) {
    return false;
  }
  for (auto *index = table->first_index(); index; index = index->next()) {
    if (index->is_vector() &&
        (!index->vector_index || !index->vector_index->finish_copy_build())) {
      return false;
    }
  }
  return true;
}

bool innobase_vector_on_table_drop(trx_t *trx, dict_table_t *table) {
  if (table == nullptr) {
    return false;
  }
  for (auto *index = table->first_index(); index != nullptr;
       index = index->next()) {
    if (!index->is_vector()) {
      continue;
    }
    const auto *backend = index->vector_index;
    if (backend == nullptr || !backend->drop_index(trx, /*dict_locked=*/true)) {
      return false;
    }
  }
  return true;
}

bool innobase_vector_row_matches_reference(const TABLE *mysql_table,
                                           const dict_index_t *clustered,
                                           const unsigned char *row_buffer,
                                           const unsigned char *hidden_row_id,
                                           const dtuple_t *reference) {
  if (!mysql_table || !clustered || !row_buffer || !reference ||
      !clustered->is_clustered()) {
    return false;
  }
  const auto count = dict_index_get_n_unique(clustered);
  if (dtuple_get_n_fields(reference) != count) {
    return false;
  }
  if (mysql_table->s->is_missing_primary_key()) {
    const auto *expected = dtuple_get_nth_field(reference, 0);
    return hidden_row_id && count == 1 &&
           dfield_get_len(expected) == DATA_ROW_ID_LEN &&
           std::memcmp(hidden_row_id, dfield_get_data(expected),
                       DATA_ROW_ID_LEN) == 0;
  }
  const auto &key = mysql_table->key_info[mysql_table->s->primary_key];
  if (key.user_defined_key_parts != count) {
    return false;
  }
  const auto row_offset = row_buffer - mysql_table->record[0];
  std::vector<byte> converted;
  for (ulint i = 0; i < count; ++i) {
    const auto *field = key.key_part[i].field;
    if (!field || field->is_null(row_offset)) {
      return false;
    }
    dfield_t actual;
    clustered->get_col(i)->copy_type(dfield_get_type(&actual));
    converted.resize(field->pack_length());
    row_mysql_store_col_in_innobase_format(
        &actual, converted.data(), true,
        row_buffer + field->offset(mysql_table->record[0]),
        field->pack_length(), dict_table_is_comp(clustered->table));
    // A prefix primary key identifies the row by that prefix, not by the
    // unindexed suffix returned in the SQL column. Trim on character
    // boundaries just as ordinary index-entry construction does.
    const auto *definition = clustered->get_field(i);
    if (definition->prefix_len != 0) {
      dfield_set_len(&actual,
                     dtype_get_at_most_n_mbchars(
                         definition->col->prtype, definition->col->mbminmaxlen,
                         definition->prefix_len, dfield_get_len(&actual),
                         static_cast<const char *>(dfield_get_data(&actual))));
    }
    const auto *expected = dtuple_get_nth_field(reference, i);
    if (dfield_get_len(&actual) != dfield_get_len(expected) ||
        std::memcmp(dfield_get_data(&actual), dfield_get_data(expected),
                    dfield_get_len(&actual)) != 0) {
      return false;
    }
  }
  return true;
}

/** Test partial row rollback after one vector index is durably restored, but
before the remaining indexes and the clustered record are restored. */
static void innobase_vector_undo_index_done() {
  DEBUG_SYNC_C("innodb_vector_after_undo_index");
  DBUG_EXECUTE_IF("vector_recovery_undo_pause_after_index", {
    /* Recovery rollback has its own THD, so install its action here rather
    than relying on a session-local DEBUG_SYNC action from before the crash. */
    const char action[] =
        "now SIGNAL vector_recovery_undo_paused WAIT_FOR "
        "vector_recovery_undo_go";
    ut_a(!debug_sync_set_action(current_thd, action, sizeof(action) - 1));
  });
}

/** Do not return a resource failure to row_undo(), which discards its parsed
record on return and treats every error as fatal. The caller retains row locks,
DD lifetime, heap and original token; the backend retains no vector protection.
Retry even when the client is killed: undo must finish or remain
crash-replayable. */
template <typename Apply>
static dberr_t innobase_vector_retry_undo(const dict_index_t &index,
                                          Apply apply) {
  bool reported = false;
  for (;;) {
    const auto result = apply();
    if (result != innobase_vector_op_result::RETRY &&
        result != innobase_vector_op_result::RESOURCE_ERROR) {
      return innobase_vector_op_error(result);
    }
    if (result == innobase_vector_op_result::RESOURCE_ERROR) {
      if (!reported) {
        ib::warn() << "Retrying vector undo after resource failure for index "
                   << index.id;
        reported = true;
      }
      DBUG_EXECUTE_IF("vector_recovery_undo_resource_pause", {
        DBUG_SET("-d,vector_recovery_undo_resource_pause");
        const char action[] =
            "now SIGNAL vector_resource_paused WAIT_FOR vector_resource_go";
        ut_a(!debug_sync_set_action(current_thd, action, sizeof(action) - 1));
      });
      DEBUG_SYNC_C("vector_undo_resource_wait");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

dberr_t innobase_vector_on_undo_insert(
    dict_table_t *table, const dtuple_t *row,
    const innobase_vector_mutation_context &mutation) {
  if (table == nullptr || !table->has_vector_index()) {
    return DB_SUCCESS;
  }
  if (row == nullptr) {
    return DB_VECTOR_INDEX_ERROR;
  }
  for (dict_index_t *index = table->first_index(); index != nullptr;
       index = index->next()) {
    if (!index->is_vector()) {
      continue;
    }
    if (!index->vector_index) {
      return DB_VECTOR_INDEX_ERROR;
    }
    const auto result = innobase_vector_retry_undo(*index, [&] {
      return index->vector_index->rollback_insert(row, mutation);
    });
    if (result != DB_SUCCESS) {
      return result;
    }
    innobase_vector_undo_index_done();
  }
  return DB_SUCCESS;
}

dberr_t innobase_vector_on_undo_update(
    dict_table_t *table, const dtuple_t *current_row, const dtuple_t *undo_row,
    const innobase_vector_mutation_context &mutation) {
  if (table == nullptr || !table->has_vector_index()) {
    return DB_SUCCESS;
  }
  if (!current_row || !undo_row) {
    return DB_VECTOR_INDEX_ERROR;
  }
  for (dict_index_t *index = table->first_index(); index != nullptr;
       index = index->next()) {
    if (!index->is_vector()) {
      continue;
    }
    const auto *backend = index->vector_index;
    if (!backend) {
      return DB_VECTOR_INDEX_ERROR;
    }
    const auto result = innobase_vector_retry_undo(*index, [&] {
      return backend->rollback_update(current_row, undo_row, mutation);
    });
    if (result != DB_SUCCESS) {
      return result;
    }
    innobase_vector_undo_index_done();
  }
  return DB_SUCCESS;
}

dberr_t innobase_vector_on_undo_delete(
    dict_table_t *table, const dtuple_t *row,
    const innobase_vector_mutation_context &mutation) {
  if (table == nullptr || !table->has_vector_index()) {
    return DB_SUCCESS;
  }
  if (row == nullptr) {
    return DB_VECTOR_INDEX_ERROR;
  }
  for (dict_index_t *index = table->first_index(); index != nullptr;
       index = index->next()) {
    if (!index->is_vector()) {
      continue;
    }
    if (!index->vector_index) {
      return DB_VECTOR_INDEX_ERROR;
    }
    const auto result = innobase_vector_retry_undo(*index, [&] {
      return index->vector_index->rollback_delete(row, mutation);
    });
    if (result != DB_SUCCESS) {
      return result;
    }
    innobase_vector_undo_index_done();
  }
  return DB_SUCCESS;
}

dberr_t innobase_vector_foreground_error(innobase_vector_op_result result,
                                         que_thr_t *thr) {
  if (result == innobase_vector_op_result::ERROR && thr != nullptr) {
    const auto error = thr_get_trx(thr)->error_state;
    if (error != DB_SUCCESS) {
      return error;
    }
  }
  return innobase_vector_op_error(result);
}

bool innobase_vector_begin_scan(const dict_table_t *table,
                                const dict_index_t *index,
                                const unsigned char *query_vector,
                                uint32_t query_vector_len,
                                const innobase_vector_search_request &options,
                                innobase_vector_query_cursor *cursor,
                                const Read_view_interface *read_view,
                                trx_t *trx) {
  innobase_vector_end_scan(cursor);
  if (table == nullptr || index == nullptr || index->table != table ||
      query_vector == nullptr || query_vector_len == 0 || cursor == nullptr ||
      !index->is_vector() || options.limit == 0) {
    return false;
  }

  const innobase_vector_index *backend = index->vector_index;
  if (backend == nullptr ||
      !backend->begin_scan(query_vector, query_vector_len, options, cursor,
                           innobase_vector_scan_context{trx, read_view}) ||
      !cursor->source) {
    /* A later page can fail after earlier pages contributed candidates.
    Never expose that incomplete result. */
    cursor->source.reset();
    return false;
  }
  return true;
}

innobase_vector_scan_result innobase_vector_next_candidate(
    innobase_vector_query_cursor *cursor, dtuple_t *key, double *score) {
  if (cursor == nullptr || key == nullptr || score == nullptr) {
    return innobase_vector_scan_result::ERROR;
  }
  if (!cursor->source) {
    return innobase_vector_scan_result::ERROR;
  }
  return cursor->source->next_candidate(key, score);
}

void innobase_vector_end_scan(innobase_vector_query_cursor *cursor) {
  if (cursor == nullptr) {
    return;
  }

  cursor->source.reset();
}

#endif /* !UNIV_HOTBACKUP */
