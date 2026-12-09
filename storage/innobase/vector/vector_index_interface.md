@page PAGE_INNODB_VECTOR_INDEX_INTERFACE Introduction to the vector-index interface

<!-- Copyright (c) 2026, Oracle and/or its affiliates. -->

InnoDB owns the integration with SQL and transactions. Each vector algorithm
has an `innobase_vector_backend` implementation; its per-index objects,
`innobase_vector_index`, manage storage and maintenance. For each search, an
`innobase_vector_scan_source` proposes clustered keys. InnoDB turns those
proposals into visible base-table rows, and Server applies the remaining SQL
semantics.

This introduction describes the common interface and its IVF_AUX_TABLE
implementation. The interface separates SQL integration from storage and
search algorithms so that a future backend can reuse the ANN iterator and
optimizer integration. Capability callbacks state which creation and
maintenance protocols a backend actually supports.

@section vector_index_interface_three_classes_and_three_different_lifetimes Three classes and three different lifetimes

| Abstract class | What one instance represents | Lifetime |
|---|---|---|
| `innobase_vector_backend` | One supported algorithm, such as IVF_AUX_TABLE; creates its per-index `innobase_vector_index` objects | Process lifetime |
| `innobase_vector_index` | State for one index, owned through `dict_index_t::vector_index` | Owning `dict_index_t` lifetime |
| `innobase_vector_scan_source` | One execution of a search against an index | Scan lifetime |

The first two are declared in
@ref storage/innobase/include/vector0interface.h "vector0interface.h". The scan
source and shared argument/result types are in
@ref storage/innobase/include/vector0types.h "vector0types.h".

@dot
digraph vector_index_ownership {
  graph [rankdir=TB, ranksep=0.35, nodesep=0.4,
         fontname="Helvetica", labeljust=l];
  node [shape=box, style=rounded, fontname="Helvetica"];
  edge [fontname="Helvetica", fontsize=10];

  registry [label="Compiled-in backend registry"];
  backend [label="innobase_vector_backend\nAlgorithm implementation"];
  index [label="innobase_vector_index\nPer-index state"];
  descriptor [label="dict_index_t"];
  handler [label="ha_innobase\nOne scan execution"];
  cursor [label="innobase_vector_query_cursor"];
  source [label="innobase_vector_scan_source\nPrivate search state"];
  candidate [label="Borrowed typed clustered key\n+ internal score"];

  registry -> backend;
  backend -> index [label="create_index_state()"];
  descriptor -> index [label="owns through\nvector_index"];
  handler -> cursor;
  index -> source [label="begin_scan() installs"];
  cursor -> source [label="owns through unique_ptr"];
  source -> candidate [label="next_candidate()"];
}
@enddot

A dictionary descriptor, `dict_index_t`, is an in-memory representation of an
index. Freeing that `dict_index_t` does **not** mean dropping the durable index.
This distinction explains several otherwise similar-looking callbacks.

Here, **backend** means the algorithm-level `innobase_vector_backend` object.
Its **per-index state** implements `innobase_vector_index`, and a **scan source**
implements `innobase_vector_scan_source`. These are three different objects,
not interchangeable names for the same object.

@section vector_index_interface_the_backend_object_which_implementation_is_this The backend object: which implementation is this?

To support a new algorithm, implement a subclass of `innobase_vector_backend`.

Its essential responsibilities are:

- Supply its algorithm identifier and name through `algorithm_id()` and `algorithm_name()`.
- Prepare a proposed index definition through `prepare_ddl_key()`: validate
  the supplied `KEY_CREATE_INFO` options, supply algorithm-specific defaults,
  and populate the output SQL index description, `KEY`.
- Validate an existing data-dictionary definition, `dd::Index`, and its
  decoded SQL index description, `KEY`, through `validate_dd_definition()`.
- Convert normalized SQL index metadata, `KEY`, through
  `fill_metadata_from_key()` to a simple `innobase_vector_metadata` struct.
  It holds fields such as `distance`, `encoding`, `lists`, and `dimensions`;
  this callback fills the options, and its caller supplies `dimensions`.
- Construct a per-index object implementing `innobase_vector_index` through
  `create_index_state()`. The common code attaches it to the owning
  `dict_index_t` through `dict_index_t::vector_index`.

For example,
`innobase_vector_ivf_aux_table_backend_impl::create_index_state()` returns a
new `innobase_vector_ivf_aux_table_index`. Both classes are defined in
@ref storage/innobase/vector/vector0tab.cc "vector0tab.cc".

There are also optional process startup/shutdown callbacks and
storage-reclamation callbacks. IVF_AUX_TABLE starts and stops its runtime
registry through the process callbacks. Its auxiliary tables use ordinary
InnoDB DDL cleanup, so it leaves `reclamation_kind()` at `NONE` and does not
implement format-specific `reclaim_storage()`.

A future backend with its own durable page format would also need a durable
cleanup/recovery path. The reclamation callback can free storage without a
live `dict_index_t`, but implementing that callback alone does not add a DDL-log
record or its replay integration. Such a backend must supply those pieces and
ensure that replay verifies the physical owner's identity before freeing it.

Boolean backend operations that report success return `true` on success.
The Server-facing preparation adapter converts that result to Server's
`true`-on-error convention. Boolean capability queries instead answer the
question in their name, such as `supports_table_rebuild()`.
`validate_dd_definition()` checks an already persisted definition on reopen;
it does not silently invent missing persistent options.

`innobase_vector_resolve_backend()` selects the `innobase_vector_backend`
during index creation or opening. It does not create a per-index object;
`create_index_state()` does that. Ordinary DML and searches call the
`innobase_vector_index` already attached to `dict_index_t::vector_index`,
without repeatedly resolving the algorithm.

Here, "normalized" means that SQL option names and value types have been
checked, aliases have been resolved, and backend preparation has supplied
applicable defaults. The typed options live in `KEY::vector_options`, a
`Vector_index_options` value. It does not mean training is finished: IVF_AUX_TABLE
can still carry `lists=0` to request automatic list-count selection.

For index attachment, `innobase_fill_vector_metadata_from_key()` calls
`fill_metadata_from_key()`, checks the vector key-part length, and derives
`dimensions` from that length. It then calls
`innobase_vector_create_instance()`, which passes the completed
`innobase_vector_metadata` to `create_index_state()` and attaches the result
to `dict_index_t::vector_index`.

The list of supported backends is explicit, compiled-in C++, in
@ref storage/innobase/vector/vector0common.cc "vector0common.cc". This is an
internal extension interface, not currently a dynamically loadable plugin API.

@section vector_index_interface_the_per_index_object_maintain_this_particular_index The per-index object: maintain this particular index

Each backend supplies a per-index class derived from `innobase_vector_index`.

The base class retains its owning `dict_index_t` and a copied, validated
`innobase_vector_metadata` definition. The concrete subclass supplies whatever
additional state its implementation needs. IVF_AUX_TABLE's per-index class,
`innobase_vector_ivf_aux_table_index`, holds a shared reference to its runtime
information, `ib_vector::VectorIndexInfo`. A different backend would provide
its own per-index state without inheriting the IVF_AUX_TABLE runtime classes.

This object covers several groups of operations:

| Area | Principal callbacks | Meaning |
|---|---|---|
| Empty creation and reopen | `create_empty_index()`, `open_from_dd()` | Create an empty usable index, or reopen existing storage |
| Storage metadata | `set_storage_dd_properties()` | Describe allocated storage, including during COPY preparation; the DDL transaction persists the in-memory properties |
| Effective logical options | `set_effective_dd_options()` | Describe a completed index, including options selected during construction; the DDL transaction persists the in-memory properties |
| DDL-loader build | `prepare_build()`, `append_build_entry()`, `finish_build()`; alternatively `build_with_scan()` | Build an unpublished index from existing rows |
| Destination COPY build | `prepare_copy_build()`, `append_copy_build_entry()`, `finish_copy_build()` | Build an index while rows are copied into a new table or partition |
| DDL-loader cancellation | `abort_build()` | Release temporary preparation resources; enclosing atomic DDL retains durable cleanup responsibility |
| Foreground DML | `insert_entry()`, `update_entry()`, `delete_entry()` | Maintain postings alongside base-row changes |
| Rollback and purge | `rollback_insert()`, `rollback_delete()`, `rollback_update()`, `purge_deleted_entry()` | Reverse or retire the correct historical posting |
| Search | `begin_scan()` | Create a private candidate source implementing `innobase_vector_scan_source` |
| Optimizer costing | `estimate_scan_cost()` | Optionally refine the generic estimate |
| Checking | `check_index()`, debug-only `debug_validate()` | Validate backend-specific invariants |
| Teardown | `on_index_free()`, `drop_index()` | Release disposable state versus remove durable storage |

Not every callback needs substantial code. Some have default implementations;
some must be overridden but can legitimately be no-ops. The important example
is rollback.

IVF_AUX_TABLE modifies ordinary auxiliary-table rows. Those rows acquire their own
ordinary InnoDB undo records. Therefore, its base-row rollback and purge
callbacks return success without repeating the auxiliary-table operation.

A future backend that maintains its own posting versions would instead need
these callbacks to undo and purge those versions. The common contract allows
either ownership model, but requires that each change be undone exactly once.
See IVF_AUX_TABLE's explicit no-ops in
@ref storage/innobase/vector/vector0tab.cc "vector0tab.cc".

The rollback callbacks have separate meanings: `rollback_insert()` removes
the posting created by the identified change; `rollback_delete()` reverses
that change's deletion; `rollback_update()` reverses the replacement pair.
Each receives the original mutation identity, not a new rollback identity.
Purge calls `purge_deleted_entry()` later to reclaim an eligible historical
deletion. These operations are not interchangeable.

`innobase_vector_index::transfer_to()` moves the per-index object from its
current owner, a `dict_index_t`, to another `dict_index_t`. Its default
implementation clears the source's `vector_index`, assigns the destination's
`vector_index`, and updates `owner()`, without allocation. A per-index
subclass needing extra adjustments can override that method; failure must
leave ownership unchanged.

@section vector_index_interface_creation_protocols_empty_creation_ddl_loader_and_destination_copy Creation protocols: empty creation, DDL loader, and destination COPY

The caller chooses a protocol from the operation it is performing and the
backend's declared capabilities. It does not branch on algorithm identity.
These protocols have distinct entry points even where a backend can share
their private implementation. In particular, an initially empty COPY
destination is not an ordinary empty index: build input will arrive later.

@subsection vector_index_interface_creating_an_empty_usable_index Creating an empty usable index

Ordinary `CREATE TABLE` with an inline vector index, and `CREATE TABLE LIKE`,
call `create_empty_index(trx)` for the actual cached `dict_index_t` through
`row_create_index_for_mysql()`. Success means that ordinary DML and scans can
use the index; no append or finish callback follows. Later inserts, including
rows supplied by a supported `CREATE TABLE ... AS SELECT`, are ordinary DML.
The enclosing DDL transaction still controls publication.

IVF_AUX_TABLE reports that the table must be populated before creating its
vector index. This restriction is implemented by the backend, not by an
algorithm-specific caller branch. The empty-creation protocol is available
for a future backend that can create a usable index without training rows.

@subsection vector_index_interface_building_through_innodb_s_ddl_loader Building through InnoDB's DDL loader

`CREATE VECTOR INDEX` / `ALTER TABLE ... ADD VECTOR INDEX`, and supported
INPLACE table rebuilds, construct unpublished destination `dict_index_t`
objects. `ddl::create_index()` calls `prepare_build(trx)` once, after the
descriptor receives its identity and before build workers start. This prepares
temporary input state and any backend-owned storage; it does not make the
index usable.

For a backend with `uses_own_build_scan()==false`:

```text
prepare_build(trx)
    ddl::Builder supplies append_build_entry(entry) for each source row
    all build workers finish; outer loader pages are flushed
finish_build(trx, dict_locked) during ALTER commit preparation
    set_storage_dd_properties() describes its storage
    set_effective_dd_options() describes the completed index
    enclosing DDL commits
```

`append_build_entry()` borrows a typed secondary entry containing the vector
and clustered-key fields in the destination layout. Parallel loader workers
may call it concurrently; the backend protects shared state and copies any
bytes it retains. These entries describe the initial index contents, not
ordinary transactional mutations. `finish_build()` consumes the input and
does any remaining construction needed to leave the index ready.

This row-fed protocol is an extension point; IVF_AUX_TABLE uses the separate
self-scanning route described next. Neither the callback names nor the common
caller prescribe training, centroids, posting lists, graph edges, or
incremental insertion.

For a backend with `uses_own_build_scan()==true`:

```text
prepare_build(trx)
    outer loader finishes and releases its flush observer
build_with_scan(execution) in ddl::Context::build()
    set_storage_dd_properties() describes its storage
    set_effective_dd_options() describes the completed index
    enclosing DDL commits
```

This backend receives neither `append_build_entry()` nor `finish_build()`.
`build_with_scan()` must join its workers and leave the index ready before
returning success. IVF_AUX_TABLE uses this route for its own base-table scan and
parallel auxiliary-table bulk load. Each index in a multi-index ALTER has its
own preparation and completion; shared table scanning does not share their
backend build state.

@subsection vector_index_interface_building_a_destination_table_or_partition_during_copy Building a destination table or partition during COPY

The separate COPY family preserves the earlier storage-ownership timing needed
when a new table's DD objects are created before its rows are copied:

```text
prepare_copy_build(trx)
    establish build state and any storage ownership required before copying
    set_storage_dd_properties() describes allocated storage
    copy base rows, calling append_copy_build_entry(entry)
finish_copy_build()
    set_storage_dd_properties() refreshes completed storage metadata
    set_effective_dd_options() describes the completed index
    enclosing DDL publishes the completed destination
```

The caller checks `innobase_vector_backend::supports_copy_build()` before
creating destination storage. It is independent of `uses_own_build_scan()`:
owning an ADD INDEX scan does not establish support for table replacement.
IVF_AUX_TABLE does not support table rebuild or COPY build and therefore does
not receive these callbacks. The following describes the common protocol for
a future backend that explicitly opts in; it does not advertise an additional
IVF_AUX_TABLE DDL capability.

At the Server-facing `ha_innobase::create()` and `ha_innopart::create()`
entry points, `HA_CREATE_INFO::m_hidden` identifies the hidden replacement
created for whole-table COPY. These entry points translate that signal into
an explicit `copy_build` argument. InnoDB's partition-reorganization caller
supplies copy intent directly. Lower-level creation code uses only this
argument, without interpreting DD visibility.

The table-creation path marks the destination before creating its indexes.
`row_create_index_for_mysql()` consequently calls `prepare_copy_build()`
instead of `create_empty_index()`. During row copying, InnoDB's secondary
insertion dispatcher calls `append_copy_build_entry()` directly. Ordinary
`insert_entry()` does not receive a fabricated zero-identity DML mutation to
ask it to recognize a build. The no-undo marker remains local to that InnoDB
dispatch decision.

Whole-table COPY finishes through `ha_innobase::finish_copy_build()` or
`ha_innopart::finish_copy_build()`, only after every source row was copied
successfully. Bulk-insert cleanup still runs after a failed copy, but it does
not train or complete vector indexes. In-place partition reorganization explicitly
announces copy intent before creating new partitions and finishes their vector
indexes after `copy_partitions()` succeeds. Every new destination is finished,
including those receiving no rows; unchanged partitions are not rebuilt.
Partitioned ANN scanning is a separate capability and remains disabled.

@subsection vector_index_interface_metadata_failures_and_ownership Metadata, failures and ownership

`set_storage_dd_properties(se_private_data)` and
`set_effective_dd_options(options)` modify borrowed in-memory `dd::Properties`
objects. Neither performs I/O, retains the object, or commits the DDL.

Storage identity can be needed before construction finishes. A backend that
allocates durable storage during COPY preparation must describe its ownership
then, rather than waiting until the build succeeds. The storage callback is
also called after completion to describe additional completed metadata.
IVF_AUX_TABLE implements it through `VectorIndexInfo::write_to_dd()`, which
records its auxiliary-table and model metadata.

Logical options describe the completed index, including automatically selected
settings such as IVF_AUX_TABLE's trained list count. `set_effective_dd_options()` is
called only after successful empty creation or build completion. An unfinished
COPY destination keeps its proposed DD options; it does not invoke this callback.

`dd_write_table()` receives the caller's build stage. Ordinary creation and
DDL-loader commit preparation assign both categories. COPY destination creation
assigns storage metadata only. After successful whole-table COPY, Server passes
its mutable `dd::Table` to `handler::ha_end_bulk_insert()`. After bulk-insert
cleanup succeeds, the wrapper calls `finish_copy_build()` to finish the indexes
and refresh completed vector metadata. If row copying failed, Server passes
nullptr instead: cleanup still runs, but no build completion is attempted.
A completion error also aborts the DDL. This handoff matters because the DD
object may not yet be stored in the dictionary; InnoDB must neither look up a
different object nor retain a pointer from preparation. Partitioned COPY updates
every destination partition. In-place partition reorganization refreshes each
completed replacement's DD metadata during commit preparation.

All boolean build callbacks return true on success. Failure aborts the
enclosing DDL; a partially prepared object must remain cleanable. A successful
finish means ready, not committed: another index or a later DDL step can still
fail. For a DDL-loader build, `abort_build()` releases preparation-only
resources after workers stop. A failed COPY destination is cleaned up through
the table-drop and dictionary-release paths instead. Neither replaces
transactional rollback or durable DDL-log reclamation.
`on_index_free()` releases descriptor-owned runtime state. `drop_index()` and
the backend's reclamation mechanism handle durable storage removal.

Preparation and COPY completion run without the dictionary mutex. The
DDL-loader `finish_build(trx, dict_locked)` preserves the caller's mutex
ownership; a backend may temporarily release it around heavy work. The caller
continues to protect the exact `dict_table_t`, `dict_index_t` and transaction
for each call. Storage must never be rediscovered merely by an index name:
old and replacement indexes may coexist under that name.

@section vector_index_interface_the_scan_source_which_candidate_should_we_try_next The scan source: which candidate should we try next?

The third subclass implements:

```cpp
innobase_vector_scan_result next_candidate(
    dtuple_t *key, double *score);
```

It returns one of:

- `READY`: one candidate is available.
- `END`: normal exhaustion.
- `ERROR`: a failure that must reach SQL.

`begin_scan()` installs this source into the caller's
`innobase_vector_query_cursor`, which owns it through a `unique_ptr`. Ending
the scan destroys the source.

The current concrete implementation is:

| Backend | Per-index implementation | Per-scan implementation |
|---|---|---|
| IVF_AUX_TABLE | `innobase_vector_ivf_aux_table_index` | `ivf_aux_table_scan` |

The candidate key is a **typed InnoDB clustered-key tuple**, `dtuple_t`, not an SQL row,
arbitrary serialized string, or posting pointer.

InnoDB supplies the tuple's field descriptors and types. The backend supplies
the field bytes and lengths. Those bytes remain backend-owned and must stay
valid until the next `next_candidate()` call or source destruction, including
while InnoDB retries the clustered lookup.

A shallow copy of `dtuple_t` does not extend that lifetime. Also, the backend
must not keep a posting-page latch merely to preserve the returned bytes.

The `score` output is the backend's internal selection score. It may come from
quantized coordinates. It is not a promise of the final SQL distance or global
SQL ordering.

@section vector_index_interface_what_happens_after_a_candidate_crosses_the_interface What happens after a candidate crosses the interface?

@dot
digraph vector_candidate_flow {
  graph [rankdir=TB, ranksep=0.35, nodesep=0.4,
         fontname="Helvetica", labeljust=l];
  node [shape=box, style=rounded, fontname="Helvetica"];
  edge [fontname="Helvetica", fontsize=10];

  subgraph cluster_backend {
    label="Vector backend";
    next [label="scan_source::next_candidate()\nSearch postings; apply backend MVCC prefilter"];
    proposal [label="Typed clustered key + internal score"];
    next -> proposal;
  }
  subgraph cluster_innodb {
    label="InnoDB";
    read [label="ha_innobase::read_next_nn_candidate()"];
    lookup [label="index_read_innodb_tuple()\nrow_search_mvcc()\nFetch visible base-row version"];
    validate [label="Check proposed key against visible key;\ndeduplicate own-written visible rows"];
    read -> lookup -> validate;
  }
  subgraph cluster_server {
    label="Server";
    iterator [label="IndexDistanceScanIterator\nReceives a base-table row"];
    filter [label="Evaluate filters and joins"];
    limit [label="Limit the surviving output stream"];
    sort [label="Final sort using SQL distance\nfrom visible vector values"];
    iterator -> filter -> limit -> sort;
  }
  proposal -> read;
  validate -> iterator;
}
@enddot

This depicts responsibilities; the precise iterator tree depends on the query.

@subsection vector_index_interface_who_calls_whom_in_a_join_plan Who calls whom in a JOIN plan

This is a representative nested-loop JOIN plan, with ANN on the outer side
and a WHERE filter above the join. Every arrow means **calls**, including
calls through the iterator `Read()` or handler dispatch wrappers. Rows return
through those calls; there are no data-flow or return arrows in this chart.
Filters can be placed elsewhere in other plans.

@dot
digraph vector_join_calls {
  graph [rankdir=TB, ranksep=0.35, nodesep=0.4,
         fontname="Helvetica", labeljust=l];
  node [shape=box, style=rounded, fontname="Helvetica"];
  edge [fontname="Helvetica", fontsize=10];

  subgraph cluster_server {
    label="Server";
    init [label="SortingIterator::DoInit()"];
    sort [label="SortingIterator::DoSort()"];
    filesort [label="filesort()"];
    read_all [label="read_all_rows()"];
    limit [label="LimitOffsetIterator::DoRead()"];
    filter [label="FilterIterator::DoRead()"];
    join [label="NestedLoopIterator::DoRead()"];
    inner [label="Inner-side iterator::Read()"];
    ann [label="IndexDistanceScanIterator::DoRead()"];
    init -> sort -> filesort -> read_all;
    read_all -> limit [label="source_iterator->Read()"];
    limit -> filter [label="m_source->Read()"];
    filter -> join [label="m_source->Read()"];
    join -> inner [label="m_source_inner->Read()"];
    join -> ann [label="m_source_outer->Read()\nwhen another outer row is needed"];
  }
  subgraph cluster_innodb {
    label="InnoDB handler";
    first [label="ha_innobase::index_read_map()"];
    index_read [label="ha_innobase::index_read()"];
    prepare [label="ha_innobase::prepare_nn_scan()"];
    later [label="ha_innobase::index_next_same()"];
    next [label="ha_innobase::read_next_nn_candidate()"];
    first -> index_read -> prepare -> next;
    later -> next;
  }
  ann -> first [label="First read:\nha_index_read_map()"];
  ann -> later [label="Later reads:\nha_index_next_same()"];
}
@enddot

The join retains its current outer row while reading inner matches. It asks
ANN for another base row only when it needs another outer row. The limit
counts surviving SQL output rows, which can include several matches for one
base row. Filesort consumes that limited stream and sorts it by SQL distance.

@subsection vector_index_interface_inside_read_next_nn_candidate Inside read_next_nn_candidate()

Conceptually, one call does this. `lookup_visible` includes both the read
view and the transaction's own writes; errors propagate to the caller.

```kotlin
while (true) {
  pk = vector_scan_source.next_candidate()
  if (!pk) {
    return null
  }
  row = lookup_visible(pk, trx)
  if (!row || !binary_equal(pk, row.pk)) {
    continue
  }
  if (trx.id != 0 && trx.id == row.DB_TRX_ID) {
    if (m_nn_seen_own_keys.size() >= m_nn_options.tuning.max_neighbors) {
      continue  // Cannot remember another own-written row safely.
    }
    if (!m_nn_seen_own_keys.insert(row.pk).second) {
      continue  // Already returned this visible base row.
    }
  }
  return row  // Includes the raw vector and other requested columns.
}
```

The own-key set belongs to this scan and is populated **before** WHERE and
JOIN processing. Its purpose is to handle a difficulty caused by InnoDB's
read view including the scanning transaction's own writes. For the same PK,
the vector index may propose both a posting visible to the snapshot and a
posting created by the scanning transaction. Those postings can reside in
unrelated places in the index. They are two proposals for a base row, not two
base-row versions that SQL should return.

Recognizing this duplication inside the vector engine can require remembering
previously proposed keys. InnoDB can instead use the visible clustered row's
`DB_TRX_ID` to identify rows written by the scanning transaction and remember
only their keys in this bounded set. See the
@ref vector_candidate_correctness_obligations "two correctness obligations" below for
the division of responsibility: the backend must still avoid repeating
snapshot-only rows.

A rejected SQL row does not remove its key from the set.
Legitimate join fanout is preserved: several inner matches for one outer row
do not trigger another ANN read, nor another insertion into the set.

`Read()` returns a status, not a separate row object. The requested columns,
including the visible raw vector, are accessed through the table row buffer
and its `Field` objects (or through materialized fields when a plan needs a
temporary table). As filesort consumes surviving rows, the SQL distance
expression reads those vector values to construct the sort key. It does not
use the vector engine's quantized posting score. Thus the raw vector is
available to final rescoring without another clustered lookup for that
purpose.


The backend does not evaluate an arbitrary `WHERE` clause or join. InnoDB's
clustered lookup supplies the requested base-row columns, so Server can
evaluate those expressions using the returned row.

The current handler explicitly ignores the backend score for SQL rescoring:
see `read_next_nn_candidate()` in
@ref storage/innobase/handler/ha_innodb.cc "ha_innodb.cc".

@anchor vector_candidate_correctness_obligations

Two correctness obligations are especially important for someone implementing
a new backend:

- Posting visibility is a **prefilter**. InnoDB still verifies that a base-row
  version is visible, including the query transaction's own changes.
- The current contract permits repeated proposals for a row whose visible
  base version belongs to the querying transaction. InnoDB handles those with
  a bounded per-scan set. **Snapshot-only rows must not repeat.**

That second requirement matters for a future graph backend: it cannot assume
the common layer will eliminate every duplicate arising from graph traversal.
It must satisfy the candidate-source contract itself.

Deduplication happens in `ha_innobase::read_next_nn_candidate()`, before SQL
filtering and joins.

@section vector_index_interface_information_supplied_to_a_search Information supplied to a search

For SQL syntax, defaults, administrator ceilings, and expansion rules, see
@ref PAGE_INNODB_VECTOR_SEARCH_CONTROLS.

`innobase_vector_search_request` supplies:

```cpp
limit
post_filter
own_row_changes_upper_bound
tuning
```

The `limit` member holds the requested survivor count `K` from
`FETCH APPROXIMATE FIRST K ROWS ONLY`.

The `tuning` member, an `innobase_vector_search_tuning`, contains the resolved
probe settings, expansion-posting allowance,
candidate cap, and parallel-search settings. The handler obtains these from
the session settings and administrator ceilings in `configure_vector_scan()`
in @ref storage/innobase/handler/ha_innodb.cc "ha_innodb.cc".

Separately, `innobase_vector_scan_context` supplies the transaction, `trx_t`,
and pinned read view, exposed through `Read_view_interface`. The handler
establishes the snapshot before candidate collection,
even if the scan ultimately returns no rows.

This separation is deliberate: the request describes what the search should
do; the execution context identifies the transaction and snapshot in which it
operates.

IVF_AUX_TABLE uses the common `innobase_vector_ivf_capacity()` helper.
Filtered searches use the candidate cap; unfiltered searches use
`K + own-change allowance`, capped safely. The abstract interface does not
expose a heap or require a particular heap implementation; a future backend
may interpret the search request using its own internal structures.

Likewise, top-2G caching is private to IVF_AUX_TABLE's scan implementation. The Server
does not know whether the next candidate comes from an existing cache, another
posting group, or another centroid search.

@section vector_index_interface_dml_integration DML integration

The integration points are the existing InnoDB row-operation paths:

- @ref storage/innobase/row/row0ins.cc "row0ins.cc" dispatches insertion.
- @ref storage/innobase/row/row0upd.cc "row0upd.cc" dispatches update or deletion.
- @ref storage/innobase/row/row0uins.cc "row0uins.cc" and
  @ref storage/innobase/row/row0umod.cc "row0umod.cc" invoke the common vector
  rollback helpers.
- @ref storage/innobase/row/row0purge.cc "row0purge.cc" dispatches historical
  posting reclamation.

Foreground maintenance receives two different contexts:

| Context | Purpose |
|---|---|
| `innobase_vector_write_context` | Borrows `que_thr_t` through its `thr` member, providing the executing InnoDB query thread, transaction and lock-wait machinery |
| `innobase_vector_mutation_context` | Stable identity of the original change: transaction ID and clustered rollback pointer |

The mutation identity must remain unchanged across retries, rollback and purge.
"Delete the posting for this PK" is insufficient when a transaction modifies
the same row repeatedly: the backend must identify the correct posting
lifetime.

Updates also receive changed-field flags, `innobase_vector_update_fields`.
The old-entry reference, `innobase_vector_entry_reference`, contains
the clustered key and vector NULL state, **not the old vector coordinates**.
A backend is expected to locate its existing posting from that identity. The
new vector can be omitted when the backend's `update_requires_new_vector()` says it is
unnecessary.

Mutation results, `innobase_vector_op_result`, distinguish retry, resource
failure, corruption
and interruption. An error must not silently become "no candidate" or
"nothing to maintain."

@section vector_index_interface_sql_options_and_dd SQL options and DD

There are three representations to distinguish:

1. **SQL index kind and algorithm:** `KEYTYPE_VECTOR`, `HA_VECTOR`, and
   `HA_KEY_ALG_IVF_AUX_TABLE`.
2. **Typed logical options:** `Vector_index_options`, currently containing
   optional distance, encoding and list count.
3. **InnoDB's normalized definition:** `innobase_vector_metadata`, copied into
   the backend index instance.

In `innobase_vector_metadata`, `distance` and `dimensions` describe the
required search semantics. `lists` and `encoding` are optional: a backend
defines what their absence means and whether it needs them at all. The
IVF option-conversion helpers used by IVF_AUX_TABLE require their effective
values when converting to SQL/DD options. That is a requirement of these
helpers, not one imposed on every future algorithm.

`innobase_vector_metadata` uses `enum_vector_index_algorithm` for `algorithm`,
`enum_vector_index_distance` for `distance`, and
`std::optional<Vector_index_encoding>` for `encoding`. SQL/DD and InnoDB share
the distance and encoding enums declared in
@ref vector-common/vector_index_types.h "vector_index_types.h". The backend ID
also stays typed through `algorithm_id()` and backend lookup.

These enums describe logical options. Each backend validates its supported
subset and explicitly maps options to its private runtime or storage format.
The integer fields `version`, `lists`, and `dimensions` represent a version
number or counts. This struct is a trivially copyable in-memory value, not an
on-disk record layout.

Common SQL code checks option names, types, aliases and duplicates. The
selected backend checks supported values and combinations and supplies
appropriate defaults.

Effective logical options go into `dd::Index::options()`. Physical/model
metadata goes into `dd::Index::se_private_data()`. Both expose
`dd::Properties` objects. For example, the effective trained list
count belongs to the logical description; the auxiliary table's identity
belongs to physical storage.

The typed SQL structure is in @ref sql/key_spec.h "key_spec.h".

Adding an HNSW-specific option such as `nbrs` would therefore require extending
the common typed option schema and its parsing/persistence code. Backends do
not currently accept arbitrary private option dictionaries.

@section vector_index_interface_ivf_aux_table_s_internal_runtime_is_not_the_common_interface IVF_AUX_TABLE's internal runtime is not the common interface

`ib_vector::KMeansIndex` is the concrete K-means runtime used by IVF_AUX_TABLE. It
owns the partitioners, quantizer, configuration, statistics and diagnostic
names. It is not an abstract extension point for other algorithms.

`ib_vector::VectorIndexInfo` holds the shared runtime reference and its
eviction/latch machinery. `ib_vector::KMeansSearcher` performs posting search
using prepared scan inputs. A scan must not retain unprotected pointers
into evictable model storage.

A future HNSW or Vamana backend should implement the
`innobase_vector_backend`,
`innobase_vector_index` and `innobase_vector_scan_source` contract instead.
The IVF_AUX_TABLE runtime-cache registry is likewise separate from the common
list of supported `innobase_vector_backend` objects.

@section vector_index_interface_adding_another_backend Adding another backend

There are three categories of integration work:

| Category | Examples |
|---|---|
| Identify and select the new algorithm | SQL/handler algorithm enum, DD enum/schema and conversion, parser recognition, `SHOW CREATE`, backend registration |
| Implement the backend contract | `innobase_vector_backend` subclass, per-index implementation, scan source, mutation/build/check callbacks |
| Integrate its storage model | Ownership, persistence, rollback, recovery, reclamation and validation appropriate to that model |

The ANN iterator and the SQL candidate-processing pipeline remain shared.
However, **three subclasses alone are not sufficient to introduce an arbitrary
durable storage format**. A backend that introduces a new page format must
also integrate its pages with buffering, flushing, recovery and durable DDL
cleanup. A backend using ordinary auxiliary tables can reuse much more
existing InnoDB infrastructure, as IVF_AUX_TABLE does.

A practical implementation sequence for another backend would be:

1. Add its SQL/DD identity and option validation.
2. Register its `innobase_vector_backend` object and implement
   `create_index_state()` to construct an `innobase_vector_index` owned by
   `dict_index_t`.
3. Implement creation, reopening, build, drop and checking.
4. Implement foreground maintenance and decide explicitly who owns undo and
   purge.
5. Implement a private scan source with the typed-key, lifetime, visibility and
   error contracts.
6. Test rollback, recovery, own-write visibility, duplicate proposals,
   cancellation and allocation failures, not only nearest-neighbor quality.

The most useful reading order is
@ref storage/innobase/include/vector0types.h "vector0types.h", then
@ref storage/innobase/include/vector0interface.h "vector0interface.h", followed
by @ref storage/innobase/vector/vector0tab.cc "vector0tab.cc". The first two
explain the contract; the third shows a relatively compact implementation
adapting an existing vector engine to it.
