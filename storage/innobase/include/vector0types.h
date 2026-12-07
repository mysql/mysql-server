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

/** @file vector0types.h
Shared vector-index argument, result, and cursor types.

This header contains no backend behavior or common helper declarations. The
backend pointer in lifecycle descriptors is borrowed; a forward declaration
keeps these data types independent of the backend contract and its callers.
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class innobase_vector_backend;
class Read_view_interface;
struct que_thr_t;
struct dtuple_t;
struct trx_t;
struct TABLE;
class Alter_stage;

/** @name Shared backend contract types
@{ */

/** Durable storage formats with backend-specific DDL reclamation. These are
not SQL algorithm identifiers: recovery must select a format without opening
the dropped index or loading its dictionary metadata. */
enum class innobase_vector_storage_kind : uint8_t { NONE };

/** Result of constructing or applying one logical vector mutation. */
enum class innobase_vector_op_result : uint8_t {
  /** A complete operation was constructed or applied successfully. */
  SUCCESS,
  /** The indexed vector is SQL NULL, so no posting exists to maintain. */
  NO_VECTOR_VALUE,
  /** Retry the same operation after releasing all vector protection. */
  RETRY,
  /** Temporary workspace/allocation failure; undo and purge must retain work.
   */
  RESOURCE_ERROR,
  /** Validated persistent state or authoritative page identity is corrupt. */
  CORRUPTION,
  /** A cancellable foreground operation was interrupted. */
  INTERRUPTED,
  /** Invalid input, unsupported metadata, or an unrecoverable format limit. */
  ERROR
};

/** Only these two results acknowledge a mutation, including an idempotent
 * no-op. */
constexpr bool innobase_vector_op_succeeded(innobase_vector_op_result result) {
  return result == innobase_vector_op_result::SUCCESS ||
         result == innobase_vector_op_result::NO_VECTOR_VALUE;
}

/** Context of the base table row change that also changes vector postings. It
answers; "which transaction and which row operation caused the creation/deletion
of posting record". These values describe an operation; they are not pointers to
live trx objects. */
struct innobase_vector_mutation_context {
  /* Identifies the transaction and is used for posting visibility. */
  uint64_t trx_id{0};

  /* It distinguishes changes made by the same transaction, so rollback,
  retries, and purge target the correct posting. */
  uint64_t roll_ptr{0};

  /** InnoDB-local routing marker for a base row copied without undo.
  The secondary insertion dispatcher calls append_copy_build_entry(), not
  ordinary vector DML, when this is true. No mutation token is passed to that
  build callback. Ordinary row changes must provide both nonzero IDs. */
  bool is_ddl_index_build{false};
};

/** Borrowed foreground execution context. The query thread carries the caller's
transaction, lock-wait state and query graph. It is valid only during the
callback; a backend must restore any query-graph state it temporarily changes.
Historical undo/purge identities remain in innobase_vector_mutation_context and
must never retain this foreground context. */
struct innobase_vector_write_context {
  /** Non-null for foreground mutations; borrowed from the row operation. */
  que_thr_t *thr;
};

/** Fields present in the foreground UPDATE description for this index.
These flags come from upd_t, not from comparing vector coordinates. A false
flag guarantees that the corresponding input fields are unchanged. A true flag
can be conservative (for example, a changed PK column outside an indexed
prefix); it does not promise that the effective key/value differs bytewise.
Neither flag describes the operation identities used by undo/purge. */
struct innobase_vector_update_fields {
  bool vector_updated;
  bool primary_key_updated;
};

/** Borrowed identity of an existing posting. The key contains only clustered
unique fields, in clustered-key order. No old vector coordinates are supplied.
The NULL state distinguishes a row with no posting from a missing posting. */
struct innobase_vector_entry_reference {
  const dtuple_t *key;
  bool vector_is_null;
};

/** Borrowed scan execution context. The handler pins the transaction and read
view until end_scan. A backend may retain these pointers only in that cursor,
never in shared index state. The view is null for unsupported current/locking
reads; it must not be substituted with a newly created or different snapshot. */
struct innobase_vector_scan_context {
  trx_t *trx{nullptr};
  const Read_view_interface *read_view{nullptr};
};

/** Borrowed DDL context for a backend that performs its own bulk scan/build.
The caller holds the table's DDL lifetime. No pointers may escape this callback.
*/
struct innobase_vector_build_context {
  trx_t *trx;
  TABLE *mysql_table;
  Alter_stage *stage;
  size_t key_number;
  bool online;
  bool rebuilding{false};
};

/** Cost estimates use server cost units. Output rows precede SQL filters,
joins and LIMIT; total cost includes startup. */
struct innobase_vector_scan_cost {
  double startup_cost;
  double total_cost;
  double output_rows;
};

/** Resolved per-search controls. Backends do not read session settings. */
struct innobase_vector_search_tuning {
  /** Zero selects the backend's original probe heuristic. */
  uint32_t n_probes{0};
  /** Administrator ceiling, also applied after resolving a zero probe count. */
  uint32_t max_probes{UINT32_MAX};
  /** Expansion work allowance. The initial group is excluded; only group
  boundaries check this threshold, so a started group may exceed it. */
  uint64_t max_expansion_postings{0};
  /** Hard candidate-count cap for each group and for InnoDB's distinct
  own-written keys. This is not a byte or whole-query memory limit. */
  uint32_t max_neighbors{500};
  bool parallel_search{false};
  uint32_t parallel_read_threads{0};
};

/** Query facts captured once per cursor, independent of backend collectors. */
struct innobase_vector_search_request {
  /** Positive finite SQL LIMIT. Vector indexes offer bounded ANN only. */
  uint64_t limit{0};
  /** SQL filters or joins may reject candidates. No selectivity estimate is
  used: filtered searches use the full candidate capacity. */
  bool post_filter{false};
  /** Conservative table-specific own-change bound supplied by InnoDB. */
  uint64_t own_row_changes_upper_bound{0};
  innobase_vector_search_tuning tuning;
};

enum class innobase_vector_scan_result { READY, END, ERROR };
/** Owns the admitted index lifetime and scan position across candidate batches.
The caller retains native table/index lifetime and the same pinned read view.
ERROR must propagate to SQL even if earlier batches returned rows. */
class innobase_vector_scan_source {
 public:
  virtual ~innobase_vector_scan_source() = default;
  /** Advance and expose one candidate's clustered key and internal score.
  The caller owns key and its field descriptors, initialized with the unique
  clustered-key field count/order/types. The backend sets field data/lengths;
  it must not change the tuple shape or types. Fields contain complete inline
  InnoDB key values (not NULL, external references, or backend serialization).

  Field bytes remain backend-owned and read-only to the caller. They remain
  valid until the NEXT invocation of this method or destruction of this source,
  including throughout clustered lookup, lock-wait retries and key validation.
  Advancing may invalidate the previous view even on END or ERROR. Neither
  output may be used unless READY is returned. No posting-page latch may be
  retained merely to keep these bytes alive. Backend batching and continuation
  are private; READY always denotes exactly one candidate, never an empty batch.
  Calls on one cursor are serialized. A caller retaining a key across advances
  must deep-copy its fields; copying dtuple_t alone does not own field bytes.

  Proposals may be invisible or repeat a row whose visible clustered version
  belongs to the scanning transaction. Snapshot-only rows must not repeat.
  The common path checks clustered visibility and deduplicates own-written
  keys with a bounded set before SQL filtering; rejection does not refund
  the backend's private search allowance. The returned score is an internal
  selection score, not a promise of SQL distance ordering or an exact distance
  to the visible base-row vector. */
  virtual innobase_vector_scan_result next_candidate(dtuple_t *key,
                                                     double *score) = 0;
};

/** Cursor state for vector index scans.

The source owns all candidate storage and exposes one borrowed typed key at a
time. Serialized posting keys and candidate batches are private to the backend.
*/
struct innobase_vector_query_cursor {
  std::unique_ptr<innobase_vector_scan_source> source;
};

/** @} */
