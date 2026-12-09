<!-- Copyright (c) 2026, Oracle and/or its affiliates. -->

# Traditional ANN sorting and expression preservation

**For:** Optimizer team review

**Updated:** 2026-11-20

The traditional optimizer supports two ways of sorting ANN survivors:

```text
Simple expressions:
ANN -> WHERE / joins -> K survivors -> filesort -> output

Expressions requiring preservation:
ANN -> WHERE / joins -> K survivors
    -> evaluate into temporary fields -> filesort on those fields -> output
```

Both routes keep ANN and share the same placement of the survivor limit.
The second route usually uses `Stream results`, rather than writing an entire
intermediate table. If filesort needs row IDs, the existing executor can
materialize the intermediate table instead. These are execution choices made
by the existing temporary-table machinery, not additional ANN iterators.

For example, `ORDER BY distance, tags.label` can sort directly, retaining the
joined field values. But `SELECT ..., RAND() AS s ORDER BY distance,s` needs
to save the evaluated `s`: remembering the input columns cannot reconstruct
that particular random value. Sort and output must use the saved value.

## What `simple_order` means here

Ordinarily, `simple_order` describes whether ORDER BY can be handled with the
first non-constant table, considering dependencies and expression properties.
It does not claim that an index supplies the requested order. Index ordering
is represented separately, including by `m_ordered_index_usage`.

ANN's direct filesort can retain fields from all tables in the supported
streaming join. Merely referring to an inner table therefore does not require
an intermediate table. `JOIN::optimize()` sets `simple_order=true` for this
selected ANN path, then applies the expression-preservation checks. It clears
the flag for an ORDER BY item that:

- has `RAND_TABLE_BIT`;
- contains a stored program;
- is classified as expensive by `CostOfItem`;
- contains a subquery and is projected (`in_field_list && has_subquery()`).

The RAND/stored-program checks mirror hypergraph. The other checks preserve
traditional's existing protections, including the projected-subquery rule in
`remove_const()`. A subquery can hide a stored function's properties from the
outer item; preserving the projected subquery value still matters.

This is deliberately narrower than rejecting every function call: ordinary
arithmetic and cheap deterministic builtins can use direct sorting. Conversely,
a stored function is protected even when declared deterministic. Repeated
execution can be expensive, and the established Server policy is conservative.

The ANN exception still extends the meaning of `simple_order` for joined
fields. A larger cleanup could separate dependency analysis from sort placement
with a named predicate or enum. This implementation adds no independent flag:
it derives ANN placement from the selected access path and reuses the existing
expression/temporary-table decisions. Existing ANN shape restrictions remain.

## What ANN needs, independently of that flag

ANN supplies a bounded, approximate candidate stream. InnoDB fetches the
visible base row and suppresses repeated own-written row proposals before
returning it to Server; SQL then evaluates filters and supported streaming joins.
The ANN survivor limit counts up to K surviving **SQL output rows**, not K
raw proposals and not K distinct vector-table primary keys.

The chosen survivors are sorted by SQL distance using the visible base vector.
An index's posting score, especially with quantization or an older posting
version, does not justify claiming that final SQL ordering is already met.

For direct sorting of ordinary field values, the essential execution tree is:

```mermaid
flowchart TD
  S["SortingIterator: SQL ORDER BY over survivors"]
  L["LimitOffsetIterator: ANN survivor limit K"]
  F["FilterIterator and streaming NestedLoopIterator subtree"]
  A["IndexDistanceScanIterator: unique visible base rows"]
  I["Inner table access paths"]
  H["InnoDB handler: visible clustered lookup and bounded own-key set"]
  V["Vector engine cursor: candidate postings"]
  S --> L
  L --> F
  F --> A
  F --> I
  A --> H
  H --> V
```

Edges show parent-to-child pull dependencies and the calls into InnoDB and
the vector engine. There is no admission-feedback edge from the survivor limit to the scan.
Some predicates are
attached within the join subtree rather than in one top-level FilterIterator.
The diagram omits any redundant outer row-limit iterator and other wrappers that do
not change this ordering.

This placement matters for three separate reasons:

1. **Filtering:** limiting raw proposals can underfill the result because some
   proposals fail WHERE or have no qualifying inner match.
2. **Join fanout:** a document with three qualifying tags contributes three
   SQL rows. All three count toward K. Deduplicating these joined rows by
   document PK would be wrong.
3. **Early stopping:** sorting below the survivor limit would drain its input
   before the limit could stop candidate production. InnoDB deduplication does
   not depend on this placement, but bounded candidate consumption does.

The final sort orders the selected approximate subset. It does not promise the
globally exact nearest K rows, and secondary sort keys do not retroactively
select among rows that the ANN survivor boundary never admitted.

### Current ownership of duplicate suppression

The handler contract is to return a visible base row at most once per scan
execution. The current InnoDB implementation uses the transaction ID of the
**reconstructed visible clustered version**, obtained during the lookup it
already needs for that row's visible vector and other columns.

If the query transaction has a nonzero ID and that visible version belongs
to it, InnoDB inserts the returned row's key into the scan-private
`m_nn_seen_own_keys` set. A repeated key is rejected. The key comes from the
visible row, not from the vector engine's proposed spelling. Snapshot-only
rows do not enter this set; the backend contract requires that those rows
are not repeated.

The set is capped by `m_nn_options.tuning.max_neighbors`, which is the
effective `vector_search_max_neighbors` after the administrator's maximum
is applied. Once full, InnoDB rejects further own-written proposals. It
does not remove a key when a later WHERE predicate or join rejects the row.
This bounds memory but can reduce recall for selective queries over own
writes. Allocation failures propagate as errors rather than allowing an
unremembered own-written row through.

Neither `IndexDistanceScanIterator` nor `LimitOffsetIterator` owns this set.
There is no `AcceptCurrentCandidate()` callback. A single base-row visit can
still produce multiple legitimate joined rows; the survivor limit counts
those SQL rows independently.

## A concrete query where the meanings differ

Assume `documents.embedding` has a compatible vector index `vi`, and `tags`
can have zero, one or several rows per document:

```sql
SELECT d.id, t.id AS tag_id, t.label,
       VECTOR_DISTANCE(d.embedding, @q, EUCLIDEAN) AS distance
FROM documents AS d FORCE INDEX (vi)
STRAIGHT_JOIN tags AS t ON t.document_id = d.id
WHERE t.enabled = 1
ORDER BY distance, t.id
FETCH APPROXIMATE FIRST 5 ROWS ONLY;
```

`STRAIGHT_JOIN` is used here only to make the driving-table relationship
explicit. Eligible unhinted queries can also be considered for ANN; the
ordinary plan remains a cost-based alternative.

The second ORDER BY item needs the inner table's value. It cannot generally
be evaluated by sorting the document table before the join. Nevertheless,
the complete joined rows can be sorted directly after the survivor limit,
provided filesort saves/restores the required fields or row IDs from **both**
tables. A separately materialized intermediate table is not inherently
necessary for that supported shape.

For example, if the first surviving document produces three enabled tags and
the next produces three, the survivor limit of five admits three rows from the first visit and
two from the second. Sorting orders those five rows. Later duplicate ANN
proposals for the same own-written document are rejected inside InnoDB before
Server can repeat its join fanout; the remaining rows of the current visit
are legitimate.

### What storage this avoids, and what it does not

Filesort already saves evaluated sort keys. It also saves the required row
fields (addon fields) or row references used to retrieve the output later.
Comparisons use the saved keys; they do not rerun the join or fetch a joined
column for every comparison. With row-reference sorting, output retrieval
can fetch the referenced rows after their order has been established.

For ordinary columns from both joined tables, supplying those tables to
Filesort can therefore avoid first converting the join output into a separate
temporary-table row representation. It does **not** avoid keeping the sort
records themselves, and those records can still spill to disk.

An intermediate representation need not accumulate the whole result either:
a `Stream results` iterator can construct one temporary row at a time and
feed it directly to filesort. Avoiding that representation is a potential
saving in evaluation/copying and executor work, not necessarily elimination
of an entire temporary-table write/read pass. No performance saving from
this proposed refactor has been measured.

Expressions introduce a separate requirement. Saving an expression in a
filesort key does not automatically make that value available to later SELECT
evaluation. When its evaluated value must be reused, preserve it in an
intermediate field and have both sorting and output refer to that field.

## How the two routes are assembled

The common boundary is in `JOIN::create_root_access_path_for_join()`, after
`ConnectJoins()` has assembled filtering and the complete joined stream.
For a live ANN path, `NewAnnSurvivorLimit()` is attached there once, for both
single-table and joined queries. A constant-false path can be `ZERO_ROWS` and
needs no ANN survivor node.

After that boundary:

- If the first QEP_TAB owns a direct filesort descriptor, attach it immediately.
  Filesort retains fields or row IDs from the original table(s).
- Otherwise, the ordinary temporary-table loop below that point builds the
  streaming/materialization stage and its sort. Filesort uses the temporary
  table's fields, including the saved expression values.

`QEP_TAB::access_path()` supplies the ANN scan but does not attach its filesort
or a separate survivor limit. Filtering is attached by the normal join-building
logic. Thus the limit cannot accidentally disappear when sorting moves from
the original table to a temporary row, and joined predicates still run before
we decide that K survivors have been found.

| Location | Responsibility |
|---|---|
| `JOIN::consider_vector_scan()` | Select an eligible ANN-driven streaming plan. It does not decline ANN merely because expressions need preservation. |
| `JOIN::optimize()` | Allow direct sorting of supported joined fields, then clear `simple_order` when expression properties require preservation. |
| `JOIN::make_tmp_tables_info()` | Prepare the ordinary temporary fields and expression references when required; arrange the sort descriptor on the original or temporary QEP_TAB. |
| `JOIN::add_sorting_to_table()` | Direct joined ANN sorts collect all primary tables. A sort on a temporary table collects that temporary table only. |
| `QEP_TAB::access_path()` | Return ANN access without attaching its local sort. The ANN table need not own a filesort when preservation is required. |
| `JOIN::create_root_access_path_for_join()` | Attach the common K-survivor limit, then direct sort or the existing temporary-row/sort route. |
| `NewAnnSurvivorLimit()` | Create the limit and set the scan's post-filter hint based on the subtree below it. |

Changing only `simple_order` would not be sufficient. The direct sort used to
be required by the ANN table's access-path assertion, and single-table limiting
was installed inside that local sort block. Joined sorting also assumed its
payload was in the original tables. These consumers now support both routes.

## How this relates to hypergraph

Hypergraph's `ApplyOrderBy()` already attaches `NewAnnSurvivorLimit()` to the
filtered/joined ANN path, then calls `GetSafePathToSort()` using
`ForceMaterializationBeforeSort()`, then constructs SORT. The preservation
choice can introduce STREAM or MATERIALIZE between the survivor limit and SORT.
Traditional now follows the same broad pipeline, using its existing QEP_TAB
and temporary-field setup rather than introducing another finalization system.

## Regression examples and remaining limits

The shared `mysql-test/suite/innodb_vector/include/ann_sort_expressions.inc`
is run by both IVF and IVF_AUX_TABLE wrappers, under both optimizers. It checks:

- Distance alone, base/joined field tiebreakers, and cheap arithmetic retain ANN
  without an expression-preservation stage.
- Direct RAND and stored-function tiebreakers retain ANN with preservation,
  including deterministic stored functions, joined output and prepared queries.
- With more than K eligible rows, expression evaluation is limited to K
  survivors. Joined fanout counts as SQL rows, not distinct vector-table PKs.
- Ordinary-access controls check expression values independently of ANN.

The tests also force row-ID filesort in Debug traditional execution, require a
materialized plan, and verify that expression evaluation stops at K joined
survivors. The public vector fixture contains the passing ANN regression cases.

The following standalone example exposes the original traditional ANN issue.
Before preservation was added, the sort evaluated `audit_seq()` for its key,
then output reevaluated it: three rows could display -4,-5,-6 despite ascending
ORDER BY. Correct preservation displays -3,-2,-1 and makes three calls.

### Standalone reproducer

Use a disposable schema on a build supporting IVF_AUX_TABLE. The fixture
loads enough rows to train the index, then restricts the example to the three
equal-distance rows. For an exact control, replace only
`FETCH APPROXIMATE FIRST 3 ROWS ONLY` with `LIMIT 3`.
Run the SELECT under both optimizer settings, resetting `@calls` each time.
Creating a stored function requires the usual privileges and, where binary
logging is enabled, the applicable stored-function creation policy.

```sql
CREATE DATABASE ann_sort_probe;
USE ann_sort_probe;
CREATE TABLE t(id INT PRIMARY KEY, v VECTOR(3) NOT NULL) ENGINE=InnoDB;
INSERT INTO t WITH RECURSIVE seq(n) AS
  (SELECT 1 UNION ALL SELECT n+1 FROM seq WHERE n<1000)
  SELECT n,TO_VECTOR(CONCAT('[',IF(n<=3,1,n),',0,0]')) FROM seq;
CREATE VECTOR INDEX vi ON t(v)
  USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists=1,encoding=sq8);

DELIMITER //
CREATE FUNCTION audit_seq(i INT) RETURNS INT NOT DETERMINISTIC NO SQL
BEGIN
  SET @calls=COALESCE(@calls,0)+1;
  RETURN -@calls;
END//
DELIMITER ;

SET @q=TO_VECTOR('[0,0,0]');
SET vector_search_probes=1, vector_search_max_neighbors=1000,
    vector_search_max_expansion_postings=0;
SET optimizer_switch='hypergraph_optimizer=off';
SET @calls=0;
SELECT id, VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d, audit_seq(id) AS s
FROM t FORCE INDEX(vi) WHERE id<=3 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS ONLY;
SELECT @calls;

SET optimizer_switch='hypergraph_optimizer=on';
SET @calls=0;
SELECT id, VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d, audit_seq(id) AS s
FROM t FORCE INDEX(vi) WHERE id<=3 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS ONLY;
SELECT @calls;

DROP DATABASE ann_sort_probe;
```

## An alternative approach

A smaller, conservative alternative is to decline traditional ANN whenever an
ORDER BY expression needs its evaluated value preserved. The optimizer would
keep the ordinary access plan and use its existing expression-preservation
machinery, rather than supporting preservation in the ANN execution path.

This could be implemented by adding the following guard inside
`JOIN::consider_vector_scan()`, before selecting an ANN access path:

```cpp
for (ORDER *ord = order.order; ord != nullptr; ord = ord->next) {
  Item *item = *ord->item;
  if ((item->used_tables() & RAND_TABLE_BIT) != 0 ||
      item->has_stored_program() || item->cost().IsExpensive() ||
      (ord->in_field_list && item->has_subquery())) {
    return false;  // Keep ordinary access; do not select ANN for this query.
  }
}
```

Here, returning `false` declines ANN; it does not reject the SQL statement or
report an error. For example, `ORDER BY distance, RAND()` would use ordinary
access, while `ORDER BY distance, tags.label` could still use ANN. The latter
only needs the joined field values preserved by filesort, not a separately
saved evaluation of a nondeterministic expression.

The advantage is a small eligibility check, without changes to ANN's sort
placement. The cost is losing ANN for the affected queries: ordinary access
may require scanning the entire table and computing exact distances for all
qualifying rows, even with a small requested row count. It can also select a different set of
rows, since it is no longer choosing from a bounded ANN candidate stream.

The preservation route described in this document instead retains ANN, stops
after K surviving SQL rows, and then preserves their expression values before
sorting. It requires cooperation between the optimizer, temporary-field setup
and executor, but keeps ANN's bounded candidate processing for these queries.

Neither approach is a general fix for the independent baseline expression bugs.
Neither changes vector-engine ranking, InnoDB visibility/deduplication, ANN
costing, or hypergraph's execution. The fallback narrows traditional ANN
eligibility; the preservation route retains it for these expressions. No
performance gain is claimed for expression preservation; its purpose is correct
values while keeping ANN's bounded candidate processing.

Relevant surrounding fixtures include `ann_optimizer_joins.inc`,
`ann_optimizer_outer_joins.inc`, `ann_joins.inc`, and
`ann_optimizer_composition.inc`. They cover filtering/refill, fanout, inner
payloads, row-ID filesort, NULL-complemented joins, prepared execution and the
boundary around an explicitly limited ANN subquery.

## Source map

- `JOIN::optimize()` and `JOIN::remove_const()` in `sql/sql_optimizer.cc`
- `JOIN::make_tmp_tables_info()` and `JOIN::add_sorting_to_table()` in `sql/sql_select.cc`
- `JOIN::create_root_access_path_for_join()`, `QEP_TAB::access_path()` and
  `JOIN::create_intermediate_table()` in `sql/sql_executor.cc`
- `NewAnnSurvivorLimit()` in `sql/join_optimizer/vector_index_access.cc`
- `ApplyOrderBy()`, `GetSafePathToSort()` and `ForceMaterializationBeforeSort()`
  in `sql/join_optimizer/join_optimizer.cc`
- `StreamingIterator::DoRead()` in `sql/iterators/composite_iterators.cc`
- `copy_funcs()` in `sql/sql_executor.cc`
