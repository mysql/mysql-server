/*****************************************************************************

Copyright (c) 2026, Oracle and/or its affiliates.

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License, version 2.0, as published by the
Free Software Foundation.

This program is designed to work with certain software (including
but not limited to OpenSSL) that is licensed under separate terms,
as designated in a particular file or component or in included license
documentation. The authors of MySQL hereby grant you an additional
permission to link your derivative works with the separately licensed
software that they have either included with the program or referenced in the
documentation.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with
this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA

*****************************************************************************/

/** @file vector0common.h
Common vector-index initialization and lifecycle helpers supplied by InnoDB.

These free functions are not backend implementation requirements. They resolve
implementations during initialization and coordinate shared table, row, and
cursor handling. Include vector0interface.h separately when invoking backend
methods; this header needs only the shared types and forward declarations.
*/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "db0err.h"
#include "vector0metadata.h"
#include "vector0types.h"

struct dict_table_t;
struct dict_index_t;
struct dtuple_t;
struct trx_t;
struct TABLE;
class KEY;
class KEY_CREATE_INFO;
class THD;
struct Vector_index_options;
class innobase_vector_backend;
namespace dd {
class Properties;
class Index;
}  // namespace dd

/** Initialize enabled vector backends before dictionary/index use. */
dberr_t innobase_vector_init();
/** Release backend state after dictionary close during normal shutdown. */
void innobase_vector_shutdown();
/** Release any backend state after startup threads have stopped on failure. */
void innobase_vector_startup_abort();

/** Restore an auxiliary table's vector-parent relationship from private DD
metadata, including in builds without the owning search backend. Ordinary and
FTS tables are unchanged. Return false for a malformed/zero parent identity.
Dictionary open remains responsible for acquiring the parent MDL. */
bool innobase_vector_load_auxiliary_metadata(const dd::Properties &metadata,
                                             dict_table_t *table);

#ifndef UNIV_HOTBACKUP

/** @name Common InnoDB helpers
These are non-virtual operations supplied by the common implementation. A new
backend implements innobase_vector_backend and registers its process-lifetime
factory; it does not reimplement table-wide coordination or shared cursor
handling.
@{ */

/** IVF collector capacity policy. Filtered searches use the
candidate cap; unfiltered searches add a conservative own-change allowance to
LIMIT without exceeding that cap or overflowing. Zero capacity is invalid. */
std::optional<uint64_t> innobase_vector_ivf_capacity(
    const innobase_vector_search_request &request, uint64_t replacements);

/** Resolve the backend registered for a persisted vector algorithm identifier.
@param[in] algorithm InnoDB backend identifier from the owned vector instance's
                       metadata, not a SQL ha_key_alg value.
@return Borrowed process-lifetime backend, or nullptr for an unknown algorithm.
@note Used for metadata initialization and DDL storage-format selection.
      Open indexes retain their implementation in dict_index_t::vector_index;
      row and query operations must use that pointer.
*/
const innobase_vector_backend *innobase_vector_resolve_backend(
    enum_vector_index_algorithm algorithm);

/** Resolve the backend selected by normalized SQL key metadata.
@param[in] key SQL-layer key definition, normally reconstructed from DD or
                prepared while processing CREATE/ALTER TABLE.
@return The backend for key, or nullptr if key is null, is not a vector key,
        or names an unsupported algorithm. */
const innobase_vector_backend *innobase_vector_resolve_backend(const KEY *key);

/** Return the reclamation format for a constructed index, or NONE. Only DDL
uses this lookup; ordinary row and query operations use the owned instance. */
innobase_vector_storage_kind innobase_vector_storage_kind_for_index(
    const dict_index_t *index);

/** Dispatch a durable reclamation record without opening its former index.
Returns false for an unavailable/unsupported format; the caller must retain
the record rather than consider cleanup complete. */
bool innobase_vector_reclaim_storage(innobase_vector_storage_kind kind,
                                     uint32_t space_id, uint32_t root_page,
                                     uint64_t index_id);

/** Construct the instance for validated algorithm metadata. Destination has
no existing instance. Returns false after reporting an unavailable backend or
allocation failure. Does not open storage. */
bool innobase_vector_create_instance(
    dict_index_t *index, const innobase_vector_metadata &definition);

/** Dispose descriptor-local state, including failed construction and metadata
reset. Does not perform durable DROP. Safe when index or its instance is null;
clears the owning pointer before destroying the object. */
void innobase_vector_free_instance(dict_index_t *index) noexcept;

/** Validate raw vector-index DDL options and normalize them into a SQL KEY.
Resolves the requested algorithm, delegates algorithm-specific option
validation, and records the selected algorithm, metadata version, and
normalized option values in key_info. This lets common DDL code accept vector
indexes without knowing the validation rules of each vector algorithm. The
caller owns all arguments.
@param[in]  thd          Thread executing the DDL statement.
@param[in]  create_info  CREATE/ALTER key attributes and typed options.
@param[out] key_info     SQL key metadata to populate.
@return false on success; true after reporting a DDL validation error. */
bool innobase_vector_validate_index_options(THD *thd,
                                            const KEY_CREATE_INFO &create_info,
                                            KEY *key_info);

/** Copy normalized SQL key vector metadata into a dictionary index.
Non-vector keys destroy any owned vector instance and clear vector identity.
Vector keys select and validate their backend once; only successful
initialization constructs an owned per-index instance for direct runtime calls.
This provides the conversion boundary between SQL key metadata and InnoDB's
in-memory dictionary representation.
@param[in]  key    SQL key metadata, or nullptr for a non-vector index.
@param[out] index  Dictionary index to initialize.
@return true on success; false if a vector algorithm or its metadata is not
        supported. Errors are reported to the current THD where applicable. */
bool innobase_fill_vector_metadata_from_key(const KEY *key,
                                            dict_index_t *index);

/** Validate common-decoded SQL options with the selected backend. No handler
or key parts are needed. Return true on success; never modify the SQL KEY. */
bool innobase_vector_validate_key_options(const dd::Index &, const KEY *);

/** Semantic/physical checks for IVF metadata. */
bool innobase_vector_validate_ivf_key_options(const dd::Index &, const KEY *,
                                              const innobase_vector_backend &);
bool innobase_vector_set_ivf_key_options(const innobase_vector_metadata &,
                                         KEY *);
bool innobase_vector_decode_ivf_options(const Vector_index_options &,
                                        unsigned long *lists,
                                        Vector_index_encoding *encoding);

/** Convert the runtime's effective options to SQL types and use the common DD
codec. Training supplies the effective list count before publication. */
void innobase_vector_store_ivf_options(const innobase_vector_metadata &,
                                       dd::Properties *);

/** Close every vector index before native table teardown. Exclusive DDL/index
lifetime excludes consumers. The table and dictionary indexes remain alive on
entry; each backend retains responsibility for durable storage reclamation.
The caller may own the dictionary mutex.
@param[in,out] trx DDL transaction.
@param[in] table Table being dropped.
@return true if every bound backend closed successfully; false on failure. */
bool innobase_vector_on_table_drop(trx_t *trx, dict_table_t *table);

/** Finish every private vector build owned by a COPY replacement table.
@return false if any backend cannot make its index ready for searches. */
bool innobase_vector_finish_copy(dict_table_t *table);

/** Compare the fetched row's full clustered key byte-for-byte with the
candidate's decoded reference. Native lookup uses collation equality, which
does not prove this stronger invariant. hidden_row_id is the current native
row ID for a generated clustered key, or nullptr for an explicit key. */
bool innobase_vector_row_matches_reference(const TABLE *mysql_table,
                                           const dict_index_t *clustered,
                                           const unsigned char *row_buffer,
                                           const unsigned char *hidden_row_id,
                                           const dtuple_t *reference);

/** Map final vector results without treating new failure kinds as success.
RETRY/RESOURCE_ERROR must be consumed by undo/purge before acknowledging work.
*/
constexpr dberr_t innobase_vector_op_error(innobase_vector_op_result result) {
  if (innobase_vector_op_succeeded(result)) return DB_SUCCESS;
  if (result == innobase_vector_op_result::CORRUPTION) return DB_CORRUPTION;
  if (result == innobase_vector_op_result::INTERRUPTED) return DB_INTERRUPTED;
  return DB_VECTOR_INDEX_ERROR;
}

/** Preserve the native transaction error of a foreground auxiliary-table
operation (deadlock, timeout, etc.) instead of collapsing it into a generic
vector error. Backends set thr's transaction error_state when returning ERROR.
*/
dberr_t innobase_vector_foreground_error(innobase_vector_op_result result,
                                         que_thr_t *thr);

/** Remove postings created by a rolled-back insert.
Resource retries stay within this callback, retaining the caller's undo record,
row images and token. Vector protection is released before waiting. Kill does
not discharge undo; a crash leaves the original native undo obligation intact.
This lets generic InnoDB undo processing reverse vector maintenance without
knowing how an algorithm locates and removes the inserted entries.
@param[in] table  Open table containing vector indexes.
@param[in] row    Borrowed clustered row image being undone.
@param[in] mutation Original transaction ID and clustered rollback pointer from
                     the insert undo record. Only this insertion's posting
                     lifetime may be removed, even if another has equal values.
@return DB_SUCCESS on completion; otherwise the fatal undo error. */
dberr_t innobase_vector_on_undo_insert(
    dict_table_t *table, const dtuple_t *row,
    const innobase_vector_mutation_context &mutation);

/** Restore vector postings while undoing an update.
This lets generic InnoDB undo processing restore the pre-update vector state
without knowing how an algorithm represents the old and replacement entries.
@param[in] table        Open table containing vector indexes.
@param[in] current_row  Borrowed replacement row image, if available.
@param[in] undo_row     Borrowed pre-update row image, if available.
@param[in] mutation     Identity of the original clustered update from its undo
                         record, retained across statement/savepoint rollback
                         and crash recovery rather than recomputed from THD.
@return DB_SUCCESS on completion; otherwise the fatal undo error. */
dberr_t innobase_vector_on_undo_update(
    dict_table_t *table, const dtuple_t *current_row, const dtuple_t *undo_row,
    const innobase_vector_mutation_context &mutation);

/** Reverse vector posting deletion metadata while undoing a delete.
This lets generic InnoDB undo processing restore vector entries when the row
delete is rolled back without depending on an algorithm's deletion format.
@param[in] table  Open table containing vector indexes.
@param[in] row    Borrowed clustered row image being restored.
@param[in] mutation Original deletion's transaction ID and clustered rollback
                     pointer, identifying the exact lifetime to restore.
@return DB_SUCCESS on completion; otherwise the fatal undo error. */
dberr_t innobase_vector_on_undo_delete(
    dict_table_t *table, const dtuple_t *row,
    const innobase_vector_mutation_context &mutation);

/** Initialize a vector scan for handler row fetch.
This gives the common handler search path one algorithm-neutral operation for
starting bounded ANN searches and obtaining a candidate stream.
@param[in]  table                 Open table containing index.
@param[in]  index                 Vector index to search.
@param[in]  query_vector          Borrowed serialized query-vector bytes.
@param[in]  query_vector_len      Size of query_vector in bytes.
@param[in]  options               Resolved query controls, fixed across batches.
@param[out] cursor                Caller-owned cursor initialized with
                                  a candidate source on success. The backend
                                  must filter postings using the read view.
@param[in]  read_view             Borrowed, pinned consistent-read snapshot,
                                  forwarded unchanged to the bound backend.
                                  The backend rejects an unsupported snapshot
                                  context (both current backends require a
view). The helper does not create or retain a view.
@param[in]  trx                   Borrowed executing transaction, pinned for
                                  the cursor lifetime by the handler.
@retval true   The cursor was initialized, possibly for an empty stream.
               Later advances may perform more work or fail.
@retval false  Invalid input, an unsupported backend, or a storage/validation
               error. No partial candidates are exposed.
@note A false result is an error, never normal scan exhaustion. A posting
      visibility proof does not make unindexed columns available or eliminate
      clustered-row locking for locking reads. */
bool innobase_vector_begin_scan(const dict_table_t *table,
                                const dict_index_t *index,
                                const unsigned char *query_vector,
                                uint32_t query_vector_len,
                                const innobase_vector_search_request &options,
                                innobase_vector_query_cursor *cursor,
                                const Read_view_interface *read_view = nullptr,
                                trx_t *trx = nullptr);

/** Advance to the next scan candidate, performing backend work as needed.
This gives handler code a uniform way to consume scan results while keeping
cursor-position handling inside the shared cursor helpers.
@param[in, out] cursor    Cursor initialized by innobase_vector_begin_scan().
@param[in,out]  key       Caller-owned typed descriptors for the clustered key.
                         Field bytes are borrowed until the next advance or
                         end_scan, as specified by scan_source::next_candidate.
@param[out]     score     Receives the backend's internal selection score, not
                         necessarily the distance to the visible base row.
@return READY for one candidate, END for exhaustion or a closed cursor, ERROR
        for invalid arguments or a backend failure. ERROR must propagate to SQL;
        it is not exhaustion. After END or ERROR, close the cursor before using
        it for another scan. Outputs are usable only on READY; the previous
        borrowed key expires on every advance. */
innobase_vector_scan_result innobase_vector_next_candidate(
    innobase_vector_query_cursor *cursor, dtuple_t *key, double *score);

/** Release all candidate state held by a scan cursor and reset it for reuse.
This gives handler cleanup paths one operation that remains valid if scan
state later acquires resources beyond the currently materialized candidates.
@param[in, out] cursor  Cursor to reset; nullptr is accepted as a no-op.
@note nullptr is accepted as a no-op. */
void innobase_vector_end_scan(innobase_vector_query_cursor *cursor);

/** @} */

#endif /* !UNIV_HOTBACKUP */
