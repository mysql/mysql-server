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

/** @file vector0interface.h
The abstract contract implemented by each vector-index backend.

For an introduction to the classes, lifecycle, and SQL integration, see
@ref PAGE_INNODB_VECTOR_INDEX_INTERFACE. For the SQL search controls,
resource bounds, and expansion rules, see
@ref PAGE_INNODB_VECTOR_SEARCH_CONTROLS.

Only backend-specific virtual methods belong here. Shared argument/result types
live in vector0types.h; registration and common engine helpers are declared
separately in vector0common.h. This contract does not depend on those helpers.

@section vector_backend_boundary Responsibilities and ownership

The SQL algorithm selects a concrete backend. IVF_AUX_TABLE maintains ordinary
InnoDB auxiliary tables. Server code recognizes the common option names and
types, while the selected backend validates supported
values and combinations. Logical options belong to DD index options; physical
storage details belong to storage-engine private metadata. Query tuning is a
per-search input, not a persistent index option.

A process-lifetime innobase_vector_backend creates an innobase_vector_index
owned exclusively by one dictionary descriptor. A scan has a separate source
owned by innobase_vector_query_cursor. Neither ownership arrangement replaces
the caller's protection of the native table, index and transaction lifetimes.
In particular, descriptor destruction releases disposable state; it is not DROP.
Durable cleanup is performed through the DDL and reclamation callbacks.

Foreground writes carry both an execution context and a mutation identity.
The execution context is borrowed only for the callback; the identity describes
the original row change and must survive retries, undo and purge unchanged.
Native-page backends use these callbacks to maintain posting lifetimes.
An auxiliary-table backend can rely on the auxiliary rows' ordinary InnoDB undo
and purge, and must not undo the same change again through the base-row
callback.

@section vector_backend_search Candidate production and SQL semantics

A backend produces bounded ANN proposals, not final SQL result rows. It owns
partition selection, encoded postings, collector capacity and continuation.
The immutable request supplies LIMIT, post-filter information, a conservative
own-change bound and resolved tuning. These inputs do not promise K results,
exact nearest neighbours, or identical ANN membership on repeated searches.

next_candidate() exports only a borrowed typed clustered key and an internal
score. The posting representation and quantization remain private. InnoDB
fetches the base-row version visible to the pinned read view and checks the
proposed key against that version. The Server then evaluates predicates and
joins. InnoDB deduplicates own-written visible base rows before offering them
to Server, using a per-scan key set capped by vector_search_max_neighbors.
After the cap, further own-written proposals are omitted; snapshot-only rows
still pass. Rejected SQL candidates consume this allowance too, so selective
queries can underfill LIMIT. Legitimate join fanout from one visit is retained.
Finally, SQL distance evaluation and filesort order the surviving outputs by
their visible vectors, rather than trusting the backend's internal score.

Backend MVCC filtering is therefore a prefilter: own writes can make a posting
obsolete or leave repeated proposals even when its recorded transaction IDs
pass the read view. The common base-row check and bounded own-key deduplication
remain necessary. No callback exports a posting code for comparison with the
base vector, and this interface does not promise that a proposal's encoded
vector equals the encoding of the visible base-row vector.

The detailed callback comments below specify locking, borrowing and error
conventions. A storage error must reach SQL even after earlier candidates were
returned; it must never be translated into ordinary end of scan.
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "db0err.h"
#include "vector0metadata.h"
#include "vector0types.h"

struct dict_table_t;
struct dict_index_t;
struct dtuple_t;
struct trx_t;
class KEY;
class KEY_CREATE_INFO;
class THD;
namespace dd {
class Properties;
class Index;
}  // namespace dd

#ifndef UNIV_HOTBACKUP

class innobase_vector_index;

/** Process-lifetime algorithm metadata and instance factory. SQL option
validation precedes construction of a dictionary descriptor. Runtime operations
belong to its owned innobase_vector_index instead of this singleton.
All boolean callbacks return true on success. */
class innobase_vector_backend {
 public:
  /** Destroy a vector backend implementation through the interface. */
  virtual ~innobase_vector_backend() = default;

  /** Initialize process-wide state before dictionary/index use. On failure,
  on_failed_startup() is called after startup threads stop, including for this
  backend even if initialization only partially completed. */
  virtual dberr_t on_startup() const { return DB_SUCCESS; }
  /** Release process-wide state after dictionary close at normal shutdown. */
  virtual void on_shutdown() const {}
  /** Release partially initialized state after startup threads have stopped. */
  virtual void on_failed_startup() const {}

  /** Return the persisted algorithm identifier handled by this backend.
  @return Persisted vector algorithm identifier. */
  virtual enum_vector_index_algorithm algorithm_id() const = 0;

  /** Return the case-insensitive SQL algorithm name used for DDL selection.
  @return Null-terminated SQL algorithm name. */
  virtual const char *algorithm_name() const = 0;

  /** Storage reclaimed through a format-specific DDL log record. Backends
  using ordinary auxiliary tables leave their reclamation to ordinary DDL. */
  virtual innobase_vector_storage_kind reclamation_kind() const {
    return innobase_vector_storage_kind::NONE;
  }

  /** Replay reclamation without a live dictionary descriptor. Must be
  idempotent and verify the physical owner's identity before freeing storage.
  Return false when this backend cannot handle such storage; callers must not
  discard the cleanup record in that case. */
  virtual bool reclaim_storage(uint32_t /*space_id*/, uint32_t /*root_page*/,
                               uint64_t /*index_id*/) const {
    return false;
  }

  /** Validate and normalize complete vector DDL key attributes.
  @param[in]  thd         Thread executing the DDL statement.
  @param[in]  create_info CREATE/ALTER key attributes and typed options.
  @param[out] key         Normalized SQL key metadata to populate.
  @return true on success; false after reporting a DDL error. */
  virtual bool prepare_ddl_key(THD *thd, const KEY_CREATE_INFO &create_info,
                               KEY *key) const = 0;

  /** Validate typed options and physical metadata after common DD decoding.
  Do not supply defaults on reopen. Return true on success. */
  virtual bool validate_dd_definition(const dd::Index &, const KEY *) const = 0;

  /** Decode normalized SQL KEY options into an independent definition.
  @param[in]  key   Normalized SQL key metadata.
  @param[out] definition Validated options (dimensions supplied by caller).
  @return true on success; false denotes unsupported or invalid metadata. */
  virtual bool fill_metadata_from_key(
      const KEY *key, innobase_vector_metadata *definition) const = 0;

  /** Create disposable state owned by this dictionary descriptor. The owner
  may still be a temporary descriptor: do not open storage or retain its heap
  bytes or publish partial state. Return nullptr or throw std::bad_alloc on
  allocation failure; common initialization converts either to a SQL error. */
  virtual innobase_vector_index *create_index_state(
      dict_index_t *index,
      const innobase_vector_metadata &definition) const = 0;

  /** May a table rebuild create or retain this backend's index? This also
  applies to proposed indexes before a dictionary instance exists. */
  virtual bool supports_table_rebuild() const { return true; }

  /** Can this backend implement the separate destination-table COPY build
  protocol? This does not imply that every caller's partition/rebuild path is
  implemented, or that a backend-owned scan supports table replacement. */
  virtual bool supports_copy_build() const { return false; }
};

/** Per-dictionary-descriptor vector implementation. The descriptor exclusively
owns this object; callers borrow it for an already protected index lifetime.
It may reference separately shared runtime state, but descriptor eviction must
not destroy durable storage or invalidate another descriptor's runtime.
Callback arguments are borrowed unless their contract explicitly says otherwise.
Boolean callbacks return true on success; failures set the applicable SQL error.
*/
class innobase_vector_index {
 public:
  explicit innobase_vector_index(
      dict_index_t *index, const innobase_vector_metadata &definition) noexcept
      : m_owner(index), m_metadata(definition) {}
  virtual ~innobase_vector_index() = default;
  innobase_vector_index(const innobase_vector_index &) = delete;
  innobase_vector_index &operator=(const innobase_vector_index &) = delete;

  dict_index_t *owner() const noexcept { return m_owner; }
  const innobase_vector_metadata &metadata() const noexcept {
    return m_metadata;
  }

  /** Consume the source descriptor's ownership without changing the logical
  index. Destination identity, fields, table and root are initialized, but it
  is unpublished and has no vector instance. Algorithm metadata moves with
  this instance. Source can be freed immediately after success. Return
  DB_SUCCESS after moving ownership: source becomes null and destination owns
  the equivalent instance. A backend may first allocate or transform disposable
  state; on failure it must retain the source unchanged and leave destination
  empty. No durable change occurs. The default retains this object and rebinds
  it without allocation. Called under exclusive descriptor-construction
  ownership. No cursor, worker or other borrower may retain the source
  descriptor or its heap, even while idle. Independently shared runtime
  references may survive.
*/
  virtual dberr_t transfer_to(dict_index_t *destination) noexcept;

 private:
  dict_index_t *m_owner;
  const innobase_vector_metadata m_metadata;

 public:
  /** Prepare an index for the DDL loader's build protocol. The cached
  dict_index_t has its final identity and fields. Called once, without the
  dictionary mutex, under exclusive DDL ownership, before build workers start.
  Initialize input collection and any required backend storage. The index is
  not usable yet. A self-scanning backend then receives build_with_scan(); a
  row-supplied backend receives append_build_entry() and finish_build().
  False aborts the DDL; partial preparation must remain cleanable. */
  virtual bool prepare_build(trx_t *trx) const = 0;

  /** Release DDL-loader preparation resources before an unpublished index is
  removed or marked aborted. Called under the dictionary mutex and DDL operation
  lock, after build workers have stopped. Must be idempotent and must not
  perform durable DROP: the enclosing atomic DDL rollback owns newly created
  storage. Native runtime cleanup remains in on_index_free(). COPY destination
  cleanup follows table-drop/dictionary-release paths, not this callback. */
  virtual void abort_build() const noexcept {}

  /** Reopen backend-owned metadata after the native index identity is decoded.
  Called without the dictionary mutex. No query or bulk-build work occurs here.
*/
  virtual bool open_from_dd(const dd::Properties & /*metadata*/) const {
    return true;
  }

  /** Finalize a winning DD open after its table joins the dictionary cache and
  recovered dynamic metadata has been applied. Called under the dictionary
  mutex, before exposing the table to its caller. Unlike open_from_dd(), this
  phase may persist newly discovered index corruption. All fallible runtime
  allocation and storage opening must already have completed in open_from_dd.
  Not called for a discarded concurrent-open copy or a newly created index. */
  virtual void on_index_open_complete() const {}

  /** Describe storage already owned by this index in an in-memory
  dd::Properties object. Valid after storage preparation, even while a COPY
  build is unfinished, and again after completion to refresh physical metadata.
  Do not put logical options here. The enclosing DDL persists these properties;
  this callback does not perform I/O or retain the borrowed object. */
  virtual void set_storage_dd_properties(dd::Properties *) const {}

  /** Describe a completed index's effective logical options in memory.
  Called only after successful empty creation or build completion, never for
  an unfinished COPY destination. Include values chosen during construction so
  SHOW CREATE describes the actual index. The enclosing DDL persists these
  properties; this callback does not perform I/O or retain the borrowed object.
*/
  virtual void set_effective_dd_options(dd::Properties *) const {}

  /** Create an empty index ready for ordinary DML and scans. No build-entry
  stream or finish callback follows. Called for the actual cached dict_index_t
  during ordinary table creation, without the dictionary mutex. Unsupported
  empty creation must report an SQL error and return false. This is distinct
  from an initially empty COPY destination that will receive build entries. */
  virtual bool create_empty_index(trx_t *trx) const = 0;

  /** Complete the DDL loader's row-supplied build. All append workers have
  stopped. Consume their input and perform any remaining training/construction.
  Success means the index is ready, but the enclosing DDL has not committed.
  Preserve the caller's dictionary-mutex ownership on every return path.
  Not called after build_with_scan(), which completes its own build. */
  virtual bool finish_build(trx_t *trx, bool dict_locked) const = 0;

  /** Whether this backend owns its bulk scan rather than consuming the common
  row stream. The loader omits its ordinary builder, avoiding a redundant scan.
  Used by auxiliary-table backends that bulk-build several ordinary indexes. */
  virtual bool uses_own_build_scan() const { return false; }

  /** Build storage after any ordinary table rebuild and its flush have
  finished. No outer bulk-load flush observer is active. Implementations must
  preserve the caller's transaction, error state and DDL lifetime and finish
  their workers before returning. Success leaves the index ready; there is
  no subsequent finish_build() call. Requires prepare_build() and is called
  only when uses_own_build_scan() is true. */
  virtual dberr_t build_with_scan(
      const innobase_vector_build_context & /*execution*/) const {
    return DB_UNSUPPORTED;
  }

  /** Consume one borrowed typed secondary entry during a DDL-loader build.
  Requires successful prepare_build() and uses_own_build_scan()==false.
  Calls may run concurrently; the backend owns synchronization. Copy retained
  bytes before returning. This input defines the new index's initial contents,
  not an ordinary transactional mutation. Return true on success. */
  virtual bool append_build_entry(const dtuple_t *entry) const = 0;

  /** Prepare an unpublished destination index before base rows are copied.
  Requires backend.supports_copy_build(). Called without the dictionary mutex
  for the actual cached dict_index_t. Establish build state and physical
  ownership needed by transactional DD/DDL-log handling before copying starts.
  Success leaves an unfinished index; even an empty copy needs
  finish_copy_build. Caller protection and partial-failure cleanup are as for
  prepare_build(). */
  virtual bool prepare_copy_build(trx_t * /*trx*/) const { return false; }

  /** Consume one destination-layout entry while copying base rows. Requires
  prepare_copy_build(), not prepare_build(). This is not insert_entry(): there
  is no ordinary row mutation/undo identity. Borrowing and concurrency rules
  are the same as append_build_entry(). */
  virtual bool append_copy_build_entry(const dtuple_t * /*entry*/) const {
    return false;
  }

  /** Finish a destination-table COPY build, including an empty destination.
  All copied rows have been supplied and workers have stopped. Called under
  exclusive DDL ownership without the dictionary mutex, before publishing the
  destination. Success means ready for ordinary DML/scans; false aborts DDL.
  This is a separate protocol from finish_build(); implementations may share
  private helpers without requiring identical preparation/storage timing. */
  virtual bool finish_copy_build() const { return false; }

  /** Release disposable process state when this dictionary object is freed,
  including after failed DDL. Does not drop or mutate durable storage. May run
  under the dictionary mutex: never acquire backend page or mutation latches
  here. */
  virtual void on_index_free() const noexcept {}

  /** DDL capabilities whose restrictions differ between storage backends. */
  virtual bool supports_truncate() const { return true; }
  virtual bool supports_cross_schema_rename() const { return true; }

  /** May foreground DML skip an already corrupted logical index?
  Defaults to failure so a backend's maintenance obligation is not lost.
  An opt-in backend must keep the index unavailable for searches until rebuilt.
  This does not skip undo/purge callbacks for operations already performed. */
  virtual bool skip_dml_when_corrupt() const { return false; }

  /** Does the vector column require an additional ordering-field undo value?
  This never controls normal changed-column undo or maintenance dispatch. */
  virtual bool needs_vector_ordering_undo() const { return true; }

  /** Does UPDATE need the new vector body? If false, field zero of new_entry
  is DATA_MISSING. Its key fields are still present. */
  virtual bool update_requires_new_vector(
      const innobase_vector_update_fields &) const {
    return true;
  }

  /** Refresh disposable runtime names after the dictionary table is renamed.
  Called under exclusive DDL ownership and the dictionary mutex, including
  rollback renames. Does not rename durable backend storage. */
  virtual void on_table_renamed() const {}

  /** Refresh backend-owned display metadata after the cached index is renamed.
  Called under the dictionary mutex and exclusive dictionary-operation lock;
  index->name already contains the new name. Must not load storage or acquire
  backend/page latches. */
  virtual void on_index_renamed() const {}

  /** Tear down backend-owned storage before the logical index is removed.
  Native page backends leave segment reclamation to the native DDL log;
  auxiliary-table backends drop their tables through ordinary InnoDB DDL.
  The caller retains exclusive DDL/index lifetime. Preserve its dictionary
  mutex ownership on return; backend runtime teardown must not acquire page or
  mutation latches while holding that mutex.
  @param[in,out] trx   DDL transaction.
  @param[in] dict_locked Whether the caller holds the dictionary mutex.
  @return true on success; false if runtime consumers have not drained. */
  virtual bool drop_index(trx_t *trx, bool dict_locked) const = 0;

  /** Insert a posting from a typed InnoDB index entry.
  All mutation callbacks release vector gates, latches, claims and workspace
  before returning. A failed pair may have committed its first half: retry or
  undo with the same native token, never repeat the clustered mutation.
  RESOURCE_ERROR is a statement failure for DML and a retained obligation for
  undo/purge. CORRUPTION must not be retried as resource pressure.
  @param[in] entry  Borrowed typed vector secondary-index entry.
  @param[in] mutation Transaction ID and clustered rollback pointer identifying
                       this exact change. Retries must reuse the same identity;
                       ordinary DML must not use the zero DDL-baseline identity.
  @param[in] execution Borrowed foreground query thread and transaction. Restore
                        temporarily changed query state before returning.
  @retval SUCCESS          A complete posting operation was applied.
  @retval NO_VECTOR_VALUE  The entry contains SQL NULL and needs no posting.
  @retval ERROR            Translation or backend mutation failed. */
  virtual innobase_vector_op_result insert_entry(
      const dtuple_t *entry, const innobase_vector_mutation_context &mutation,
      const innobase_vector_write_context &execution) const = 0;

  /** Replace an old posting and publish its replacement.
  Backend implementations should locate the old posting by its clustered key
  and the applicable operation identity, using the old vector's NULL state to
  distinguish legitimate absence. Old coordinate bytes are not a supported
  backend input. An explicit old-body facility may be added if a concrete
  implementation demonstrates a need and supplies tests; first consider using
  the backend's stored posting instead.
  @param[in] old_entry  Previous clustered key and vector NULL state.
  @param[in] new_entry  Replacement typed index entry; vector field may be
                         DATA_MISSING when update_requires_new_vector() returned
  false.
  @param[in] deletion   Identity of the clustered change retiring old_entry.
  @param[in] insertion  Identity of the clustered change creating new_entry.
                         This can differ from deletion for a primary-key move.
  @param[in] fields     Changed-field information from the UPDATE description;
                         backends need not compare vector bytes to derive it.
                         Both false requests a posting visibility refresh after
                         a current-read update outside the writer's snapshot;
                         retain stored values but publish an own MVCC version.
  @param[in] execution Borrowed foreground query thread and transaction.
  @return Typed completion/failure; see insert_entry. */
  virtual innobase_vector_op_result update_entry(
      const innobase_vector_entry_reference &old_entry,
      const dtuple_t *new_entry,
      const innobase_vector_mutation_context &deletion,
      const innobase_vector_mutation_context &insertion,
      const innobase_vector_update_fields &fields,
      const innobase_vector_write_context &execution) const = 0;

  /** Retire a posting without reading its old vector body. */
  virtual innobase_vector_op_result delete_entry(
      const innobase_vector_entry_reference &entry,
      const innobase_vector_mutation_context &mutation,
      const innobase_vector_write_context &execution) const = 0;

  /** Run backend-specific CHECK TABLE work after the clustered index was
  counted under the caller's consistent read. quick skips structural checking,
  not the backend's visible-row scan. The backend owns its count invariant,
  diagnostics and durable corruption marking; physical posting counts need
  not equal base-row counts. Return DB_INTERRUPTED without marking corruption
  when cancelled. The default preserves backends without a production checker;
  it does not claim that their physical storage was validated. */
  virtual dberr_t check_index(trx_t * /*trx*/, bool /*quick*/,
                              size_t /*max_threads*/,
                              uint64_t /*visible_base_rows*/) const {
    return DB_SUCCESS;
  }

#ifdef UNIV_DEBUG
  /** Validate physical backend invariants while excluding mutations.
  @return true if consistent; false on validation or page access failure.
  */
  virtual bool debug_validate() const = 0;
#endif /* UNIV_DEBUG */

  /** Purge one retired posting after native undo purge establishes eligibility.
  The backend serializes exact-version selection and removal with mutations.
  A newer live posting with identical values is a different lifetime and must
  neither prevent removal of this obsolete version nor be removed with it.
  @param[in] reference  Complete historical clustered-key reference from native
                         undo, in clustered unique-field order; no vector value.
                         Its bytes remain protected by the caller's undo record.
  @param[in] mutation   Transaction ID and rollback pointer of the deletion
                         represented by the purge undo record, not a new purge
                         transaction. Only that posting lifetime may be removed.
  This callback performs an exact deletion-token lookup even when the historical
  vector was SQL NULL or the undo record predates index creation. Absence is
  verified by the backend; a missing/malformed reference is an error.
  @return Typed completion/failure; SUCCESS includes an already absent target.
*/
  /* A backend whose ordinary auxiliary rows own their undo/purge obligations
  implements this callback as a successful no-op. It must not purge them again
  through the base-row logical callback. */
  virtual innobase_vector_op_result purge_deleted_entry(
      const dtuple_t *reference,
      const innobase_vector_mutation_context &mutation) const = 0;

  /** Undo an insertion using its exact original creation identity.
  @param[in] row Borrowed clustered row image.
  @param[in] mutation Original transaction ID and rollback pointer from undo,
                      including repeated values and savepoint boundaries.
  @return Typed completion/failure; see insert_entry().
  Auxiliary-table backends return success: their rows have their own undo. */
  virtual innobase_vector_op_result rollback_insert(
      const dtuple_t *row,
      const innobase_vector_mutation_context &mutation) const = 0;

  /** Undo a deletion using its exact original deletion identity.
  @param[in] row Borrowed clustered row image to restore.
  @param[in] mutation Original transaction ID and rollback pointer from undo,
                      not an identity allocated for the rollback itself.
  @return Typed completion/failure; see insert_entry().
  Auxiliary-table backends return success: their rows have their own undo. */
  virtual innobase_vector_op_result rollback_delete(
      const dtuple_t *row,
      const innobase_vector_mutation_context &mutation) const = 0;

  /** Apply the backend-specific inverse pair for one updated row.
  @param[in] current_row Required replacement row image (vector may be SQL
  NULL).
  @param[in] undo_row Required pre-update row image (vector may be SQL NULL).
  @param[in] mutation Identity of the original clustered update being undone;
                       never an identity allocated for the rollback itself.
  @return Typed completion/failure; see insert_entry. */
  /* Ordinary auxiliary-row undo backends likewise implement a successful
  no-op here; the same posting change must never be undone twice. */
  virtual innobase_vector_op_result rollback_update(
      const dtuple_t *current_row, const dtuple_t *undo_row,
      const innobase_vector_mutation_context &mutation) const = 0;

  /** Estimate without loading a model, doing I/O or mutating runtime state.
  The positive finite limit is a query demand hint. Defaults preserve the
  caller's existing estimate; backends may refine it without exposing storage
  details to SQL. */
  virtual innobase_vector_scan_cost estimate_scan_cost(
      uint64_t limit [[maybe_unused]],
      const innobase_vector_scan_cost &fallback) const {
    return fallback;
  }

  /** Initialize the caller-provided cursor for a bounded ANN scan.
  @param[in]  query_vector          Borrowed serialized query-vector bytes.
  @param[in]  query_vector_len      Length of query_vector in bytes.
  @param[in]  options               Query controls, copied for the scan
  lifetime.
  @param[out] cursor                Caller-owned cursor receiving candidates.
  @param[in]  execution             Borrowed transaction and pinned snapshot.
                                    execution.read_view is the snapshot,
                                    and must be non-null for these backends.
                                    Caller pins it until end_scan; a backend may
                                    borrow it for that cursor lifetime only.
  @retval true   Cursor initialized, possibly for an empty stream. Later
                 advances can perform more work or return a storage error.
  @retval false  Invalid input or a storage/validation error. The common scan
                 helper discards partial candidates.
  @note A false result must not be translated into normal scan exhaustion.
        Backends prefilter postings using the pinned read view. The common
        execution path always verifies the visible clustered row and suppresses
        repeated own-written keys within its bounded allowance. Prefiltering
  does not satisfy locking reads. */
  virtual bool begin_scan(
      const unsigned char *query_vector, uint32_t query_vector_len,
      const innobase_vector_search_request &options,
      innobase_vector_query_cursor *cursor,
      const innobase_vector_scan_context &execution) const = 0;
};

#endif /* !UNIV_HOTBACKUP */
