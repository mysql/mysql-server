@page PAGE_INNODB_VECTOR_SEARCH_CONTROLS ANN search controls

<!-- Copyright (c) 2026, Oracle and/or its affiliates. -->

For the backend classes and their integration with InnoDB and Server, see
@ref PAGE_INNODB_VECTOR_INDEX_INTERFACE.

This specification describes the ANN search controls for `IVF_AUX_TABLE`
in this branch. It covers their SQL syntax, administrator ceilings, candidate
capacities, and search-expansion rules. The controls apply to each ANN scan;
they do not limit an exact base-table scan that does not use a vector index.

An ANN scan searches groups of centroid lists. It finishes scanning a group
before offering that group's candidates to InnoDB and Server. If SQL still
needs results after consuming those candidates, the scan may search another
group under the conditions below.

Request approximate retrieval with `FETCH APPROXIMATE FIRST K ROWS ONLY`.
An ordinary `LIMIT K` does not enable ANN. An ANN scan can return fewer than
`K` rows. It must not report the same
visible base row repeatedly because its index contains multiple postings.
A join may legitimately produce multiple SQL output rows for one base row;
those output rows count individually toward `K`.

@section ivf_aux_table_tunables_settings_defaults_and_ranges Settings, defaults, and ranges

| System variable | Default | Allowed values before administrator ceilings | Meaning |
| --- | --- | --- | --- |
| `vector_search_probes` | `0` | `0` through `4294967295` | Requested number of centroid lists per group. `0` selects the backend's default number. |
| `vector_search_max_neighbors` | `500` | `1` through `4294967295` | Maximum candidates retained per group; also the maximum distinct own-written keys remembered per scan. |
| `vector_search_max_expansion_postings` | `0` | `0` through `18446744073709551615` | Posting-work threshold for starting further groups. The first group is excluded. `0` prevents expansion. |
| `vector_search_parallel` | `OFF` | `OFF`, `ON` | Enables parallel posting-list scanning in `IVF_AUX_TABLE`. |

Each variable in this table supports a GLOBAL default, a SESSION value, and a
per-statement `SET_VAR` hint. A new session inherits the current GLOBAL value.
Changing a GLOBAL value does not change an existing session's SESSION value.
A `SET_VAR` hint overrides the SESSION value for that statement and restores it
afterward.

`innodb_parallel_read_threads` separately supplies the requested parallel-reader
thread count when `vector_search_parallel=ON`. It is an existing InnoDB session
setting, not a vector-specific setting. Its effective default follows InnoDB's
initialization, including container-aware configuration. Actual parallelism
also depends on available reader threads and work; a request does not reserve
that many workers. Enabling parallel scanning does not enlarge the group's
candidate capacity.

For example:

```sql
-- Administrative defaults for subsequently created sessions:
SET GLOBAL vector_search_probes = 3;
SET GLOBAL vector_search_max_neighbors = 500;
SET GLOBAL vector_search_max_expansion_postings = 0;

-- Settings for the current session:
SET SESSION vector_search_probes = 3;
SET SESSION vector_search_max_neighbors = 1000;
SET SESSION vector_search_max_expansion_postings = 10000;
SET SESSION vector_search_parallel = ON;
SET SESSION innodb_parallel_read_threads = 4;

-- Statement-local settings for a Euclidean index on vectors(v):
SELECT /*+ SET_VAR(vector_search_probes=3)
           SET_VAR(vector_search_max_neighbors=1000)
           SET_VAR(vector_search_max_expansion_postings=10000) */ id
FROM vectors
WHERE MOD(id, 2) = 0
ORDER BY VECTOR_DISTANCE(v, @q, EUCLIDEAN)
FETCH APPROXIMATE FIRST 10 ROWS ONLY;
```

A hint supplies settings; it does not by itself force the optimizer to use ANN.

@section ivf_aux_table_tunables_privileges_and_administrator_ceilings Privileges and administrator ceilings

Changing GLOBAL defaults requires the appropriate system-variable
administration privilege. An ordinary user can change their own SESSION values
and use the supported `SET_VAR` hints, within the permitted bounds.

The administrator can lower the numeric bounds with MySQL startup options:

```text
--maximum-vector-search-probes=100
--maximum-vector-search-max-neighbors=2000
--maximum-vector-search-max-expansion-postings=100000
```

These are startup options, not dynamically settable GLOBAL or SESSION system
variables named `maximum_vector_search_*`. A session cannot raise or replace
these ceilings. The GLOBAL value of `vector_search_max_neighbors`, for example,
is a default; it is not the ceiling. A session may choose a larger value than
that GLOBAL default if the startup ceiling permits it.

MySQL's normal assignment validation applies to out-of-range values: depending
on the assignment context, the value can be rejected or adjusted with a warning.
The ANN scan also clamps its effective numeric settings to the startup ceilings.

For ANN on a nonempty index, configure `--maximum-vector-search-probes` to at
least `1`. The startup ceiling applies even when `vector_search_probes=0` and
the backend chooses the requested group size.

@section ivf_aux_table_tunables_inputs_and_effective_values_for_one_scan Inputs and effective values for one scan

The following notation defines the values used in the formulas below:

| Symbol | Definition |
| --- | --- |
| `K` | Positive, finite row count in `FETCH APPROXIMATE FIRST K ROWS ONLY`, passed to the ANN scan. Join output rows count individually toward this limit. |
| `U` | Conservative upper bound on the querying transaction's own changes, supplied by InnoDB. Currently the transaction's undo count when it has modified this table, otherwise `0`. It can overestimate the number of distinct modified rows. |
| `post_filter` | Whether subsequent SQL filtering or joins may discard a base-row candidate. |
| `L` | Number of centroid lists in the index. |
| `C_probes` | Startup ceiling from `--maximum-vector-search-probes`. |
| `C_neighbors` | Startup ceiling from `--maximum-vector-search-max-neighbors`. |
| `C_expansion` | Startup ceiling from `--maximum-vector-search-max-expansion-postings`. |
| `N` | `min(vector_search_max_neighbors, C_neighbors)`. |
| `B` | `min(vector_search_max_expansion_postings, C_expansion)`. |
| `G` | Effective number of lists per group, resolved as below. |

SESSION values, including any statement-local overrides, supply the
`vector_search_*` values in these formulas.

```text
requested_group_size = backend_default if vector_search_probes == 0
                       else vector_search_probes
G = min(requested_group_size, C_probes, L)
```

The backend default is resolved before applying `C_probes`. For a nonempty
index, `G` must be positive. An empty index is exhausted without scanning a
group. The final available group can contain fewer than `G` lists.

Each scan captures its controls and owns its counters. Two ANN cursors in one
statement have separate capacities and counters, as do scans in different
sessions.

@section ivf_aux_table_tunables_candidate_capacity_and_own_written_row_admission Candidate capacity and own-written-row admission

The candidate collector has capacity `H`:

```text
post_filter == false: H = min(N, K + U)
post_filter == true:  H = N
```

`K + U` is computed without arithmetic overflow. Neither a large `K`
nor a large transaction undo count can make `H` exceed `N`. Filtered scans use
`N` independently of any numeric selectivity estimate.

InnoDB also maintains a per-scan set of distinct own-written keys, with capacity
`A = N`. For each candidate, it fetches the base-row version visible to the
query, including the querying transaction's own writes. If no such row is
visible, the candidate is rejected.

If the visible row's transaction ID equals the querying transaction's nonzero
transaction ID, InnoDB applies this admission rule:

```text
if own_written_keys.size() >= A:
    reject the candidate
else if inserting the visible row's key finds it already present:
    reject the candidate
else:
    offer the visible row to Server
```

Rows whose visible version does not belong to the querying transaction do not
enter this set. Their eligibility is unaffected by the set being full.

Admission happens before SQL WHERE and join processing. Rejection by a WHERE
condition or a join does not remove the remembered key. Consequently, selective
SQL filtering can fill the set with keys that never produce SQL output. Further
own-written candidates are then omitted, even if they would pass that filtering.
This is an intentional consequence of bounding the set independently of `K`
and `U`.

@section ivf_aux_table_tunables_processing_one_group Processing one group

A group starts with an empty collector of capacity `H`. The backend selects up
to `G` previously unvisited centroid lists in its search order and scans those
lists completely. Cancellation and errors can interrupt the scan.

The backend applies its posting-level MVCC eligibility checks and retains up
to `H` eligible postings, preferring better posting scores. These checks are
conservative: a proposed posting can still fail InnoDB's visible-base-row check.
Posting scores can be based on quantized vectors; they are not the final SQL
distances to the visible base vectors.

The collector records whether it discarded any eligible posting:

- Exactly `H` eligible postings does not constitute overflow.
- Rejecting an additional eligible posting by score constitutes overflow.
- Replacing a retained posting constitutes overflow because the replaced
  posting was discarded.
- Rejecting a posting by the backend's MVCC checks does not constitute overflow.
- Later InnoDB or SQL rejection cannot undo a collector overflow.

The backend orders its retained candidates by posting score and offers them to
InnoDB. InnoDB performs base-row validation and own-written-key admission.
Server applies filters and joins, collects up to `K` surviving SQL output rows,
and sorts those outputs by real vector distance.

Completing the selected lists gives their eligible postings a chance to compete
for the collector, regardless of their physical position within a list.

@section ivf_aux_table_tunables_expansion_work_accounting Expansion work accounting

Each scan owns an `expansion_postings` counter, initially `0`. The first group's
postings do not contribute to this counter. Only subsequent groups contribute.

The counting unit depends on the backend:

| Backend | What contributes during an expansion group |
| --- | --- |
| `IVF_AUX_TABLE` | Every in-range physical auxiliary posting record examined, counted before MVCC reconstruction. |

These postings count regardless of whether they pass the backend's MVCC checks,
enter the collector, survive replacement, pass InnoDB validation, or produce SQL
output.

For `IVF_AUX_TABLE`, undo-chain versions are not counted as separate postings.
Physical traversal revisits count again as work. Page sentinels and the first
record beyond a list's range are excluded. Parallel workers count their own
work; after they finish, the scan combines those counts. Arithmetic is
overflow-safe, and the cumulative counter may saturate at `B`: only whether
`expansion_postings < B` matters for starting another group.

@section ivf_aux_table_tunables_when_another_group_may_start When another group may start

Expansion is considered only after the current group's candidate cache has
drained and the caller requests another candidate. All three conditions must
hold:

1. The current group did not discard any eligible posting.
2. `expansion_postings < B`.
3. The backend's centroid schedule has unvisited lists.

An admitted expansion group scans up to `G` lists completely. Crossing `B`
during that group does not interrupt it or discard its results.

```text
expansion_postings = 0
current_group = scan_next_group_completely(G, H, count_expansion=false)

on each request for another candidate:
    while current_group has no cached candidate left:
        if current_group.overflowed:
            return END
        if expansion_postings >= B:
            return END
        if the centroid schedule has no unvisited lists:
            return END

        current_group = scan_next_group_completely(G, H, count_expansion=true)
        // Each examined posting in this expansion group contributes to
        // expansion_postings, including postings rejected by MVCC checks.

    return the next cached candidate
```

The presence of WHERE or JOIN does not itself enable expansion. It affects `H`
and whether the caller needs more candidates; the three conditions above decide
whether expansion is permitted. Empty groups advance the list position, so a
scan terminates when its centroid schedule is exhausted even if its counter
has not reached `B`.

Every expansion group uses the same `G`, except when fewer scheduled lists
remain. An overflowing group is still completed and delivered, but cannot be
followed by another group.

@section ivf_aux_table_tunables_centroid_preparation_in_ivf_aux_table Centroid preparation in IVF_AUX_TABLE

`IVF_AUX_TABLE` initially requests `G` ordered centroid IDs when `B=0`, or
`min(2*G, L)` when `B>0`. The latter caches IDs for a possible second group;
it does not scan that group's postings upfront. Each posting group still has
at most `G` lists. SQL must request more candidates, and the heap-overflow and
expansion-work checks must pass before the second group starts.

When the cached centroid IDs are exhausted, an allowed continuation acquires a
short runtime S-latch and requests up to `L` centroid IDs. Normally this is
needed only to form the third group. If necessary, `IVF_AUX_TABLE` reloads the
persisted partitioner first. It then releases the latch and removes every ID
already scanned from the initial cache. Exclusion is by ID, rather than by
position: ties can make a Top-N result differ from the prefix of the full
order. Subsequent groups consume this cached remaining schedule without
further centroid-selection requests. No full-order request is needed if the
initial cache already contains all `L` IDs.

The partitioner's routing policy still applies. In particular, a two-level
partitioner can restrict the available leaf centroids; requesting up to `L`
centroid IDs does not override that routing policy.

A query satisfied within the initial cache makes only one centroid-selection
request. With `B>0`, this trades a larger initial selection and up to `G` extra
cached IDs for avoiding repeated centroid scoring when two groups suffice.
A query needing more groups pays for scoring centroids again and retains the
remaining schedule. The cursor owns its normalized query coordinates for that
deferred request; it does not hold a runtime latch while scanning postings or
delivering candidates to Server. These caches contain IDs, not centroid
coordinates or posting records. Selection ties can affect which lists appear
in the first group; ANN does not promise identical results for different
centroid-selection request sizes.

@section ivf_aux_table_tunables_examples Examples

These examples assume the configured values are within the startup ceilings.

| Configuration and situation | Behavior |
| --- | --- |
| `vector_search_max_expansion_postings=0` | Finish and deliver the initial group; never expand. |
| `vector_search_max_expansion_postings=1000`; successive expansion groups examine `400`, `500`, and `700` postings | If SQL keeps requesting candidates and no group overflows, finish all three expansion groups. Actual expansion work is `1600` postings; no fourth group starts. |
| The initial group overflows and every retained candidate fails WHERE | Return no survivors. A positive `vector_search_max_expansion_postings` does not permit expansion after overflow. |
| The initial group is underfilled and SQL still needs rows | Expand if effective `vector_search_max_expansion_postings` is positive and the centroid schedule has more lists. |
| An expansion group contains many invisible postings | Those postings consume the expansion allowance without occupying collector slots. |
| `K` exceeds effective `vector_search_max_neighbors`, and a dense unfiltered group overflows | Retain at most effective `vector_search_max_neighbors` candidates. After delivering them, stop; fewer than `K` rows can result. |
| Own-written keys fill the admission set but fail WHERE | Omit further own-written proposals. Expansion does not reset the admission set. |

@section ivf_aux_table_tunables_resource_bounds_and_tuning_implications Resource bounds and tuning implications

`vector_search_max_neighbors` limits candidate and own-written-key counts. It is
not a byte budget or a limit on total query memory. Memory also includes key
bytes, scores, container and allocation overhead, and temporary representations.
Prepared vectors, centroid schedules, parallel-worker storage, and Server's
result and sort storage are additional. Concurrent scans multiply these costs.
The principal candidate-storage bound depends on `vector_search_max_neighbors`,
not on `vector_search_probes`.

`vector_search_max_expansion_postings` is a threshold for starting groups, not a
hard bound on total postings examined, CPU time, elapsed time, or I/O. It excludes
the initial group, and a final expansion group can overshoot it substantially.
There is no fixed relative overshoot bound because list sizes can be uneven.
The counter also does not measure all centroid scoring, undo traversal, or
empty-list lookup work.

Increasing `vector_search_max_neighbors` can retain more candidates and avoid
an overflow that would otherwise prevent expansion. Increasing
`vector_search_probes` searches more lists in each group, but can cause overflow
where smaller groups would permit continuation. Neither result count nor recall
is guaranteed to increase monotonically with `vector_search_probes`.

The startup ceilings constrain individual settings. They do not reserve memory,
cap total memory across connections, or impose a strict statement time limit.
Future vector backends must document their work unit and how they apply the
controls; they need not implement IVF-style lists internally.
