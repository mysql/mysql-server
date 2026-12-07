Independent vector-index correctness fuzzers
===========================================

vector_fuzzer/ comes from vector_fuzzer.zip.
vector-fuzzer/ comes from vector-fuzzer.zip.
Keep them separate: they have independent workload generators and validators.
Each directory retains its own documentation, requirements and offline tests.
FOLLOWUP.txt identifies the original archive and the compatibility corrections.

Use Python 3.10+ and a dedicated test database/server. Install each requirements
file in a virtual environment. Run offline tests in separate processes:

  python -m unittest discover -s vector_fuzzer -v
  python -m unittest discover -s vector-fuzzer -v

Small comparable live runs (the database must already exist):

  python vector_fuzzer/vector_fuzzer.py all --database test --table vf_a --implementations IVF_AUX_TABLE --records 2048 --columns 2 --distance EUCLIDEAN --encoding sq8 --clients 2 --iterations 10 --output runs/a
  python vector-fuzzer/vector_fuzzer.py --database test --table vf_b --implementations IVF_AUX_TABLE --records 2048 --columns 2 --metrics EUCLIDEAN --encodings sq8 --clients 2 --transactions 10 --log-dir runs/b

Choose new table/output names for each run. The tools retain tables and logs and
do not start servers. Unix socket flags differ: --unix-socket for vector_fuzzer,
--socket for vector-fuzzer. See each README for authentication and TLS options.

Both tools accept --optimizer hypergraph (the default) or --optimizer traditional.
The choice is set and checked on every connection, including coordinated MVCC
readers and writers, and recorded in connection events and the summary. Actual
ANN-plan checks remain required: a correct full scan is not ANN coverage.
Use separate tables/output directories for the two optimizer runs. The continuous
supervisor runs each scheduled configuration with both optimizers before moving
to the next fuzzer/build/workload; it does not require equal approximate result
sets across optimizers or between independently scheduled concurrent runs.

Current capability boundaries:
- IVF_AUX_TABLE supports EUCLIDEAN, COSINE and DOT, with SQ8.
  Both tools accept per-column matrices, for example
  --column image:3:EUCLIDEAN,DOT:sq8. The hyphen tool also has --metrics EUCLIDEAN,DOT.
- Existing-row centroid training requires the ScaNN-enabled build, and TAB has
  minimum training-row requirements. The 2048-row examples satisfy these.
Unsupported explicit combinations fail visibly; they are not silently skipped.

The tools compare ANN rows with full PRIMARY/IGNORE-index oracles in the same
snapshot, including every vector's stored bytes via HEX. They verify actual ANN
plans and exercise own writes, rollback/savepoints and concurrent MVCC. They do
not require exact nearest-neighbor recall. With all lists probed, no row
predicate, sufficient --max-neighbors for LIMIT and no own writes, they require
min(LIMIT, visible rows) results. Intentionally capped, filtered or partial-probe
searches retain subset semantics. Use
--probes equal to --lists (or lists=1/probes=1) for dense cardinality coverage.
Add --exhaustive-mvcc to check the complete visible rowset through every vector
index in the coordinated dirty-write, rollback and commit scenarios. This uses
all lists and a LIMIT above the snapshot row count, with a correspondingly
larger heap. It is intentionally more expensive than the usual bounded queries.
Random workload queries still exercise selective predicates and partial probes.

Both fuzzers accept --max-expansion-postings (0 disables expansion) and
--max-neighbors. IVF_AUX_TABLE may prepare two groups of centroid IDs when expansion
is enabled, but --probes still controls the number of posting lists scanned
per group. Neither tool doubles --probes or assumes that enabling expansion
must change a result set. Full-probe cardinality checks require sufficient
candidate capacity; partial-probe ANN retains subset semantics.
The continuous runner's expansion profile uses 2048 rows, eight lists,
--probes 1,2,3,8, --limits 1,250,750,4096, --max-neighbors 4096 and
--max-expansion-postings 1000000 with both fuzzers and optimizers. This exercises
first/second-group delivery and later continuation without requiring a
particular random training layout. Deterministic MTR fixtures check the exact
cache/reload boundaries. Existing zero-expansion and small-capacity profiles
continue to check stopping and underfilled results.

By default, --scalar-oracle python independently checks SQL's EUCLIDEAN and negative
DOT scores using the returned vector bytes and a float32-rounded query. This
also detects a shared distance-function bug in ANN and both SQL full scans.
The independent calculation uses the existing floating-point tolerances.
--scalar-oracle sql explicitly disables this additional check; the SQL row and
distance comparisons remain. Summaries record the selected mode and the number
of rows checked by Python. Neither mode requires exact nearest-neighbor recall.

Always inspect nonzero validated-row counts and observed-index coverage before
treating a successful run as useful evidence. Their default strict repeated-ANN
checks are stronger than SQL's unspecified tie ordering; retain failures and
investigate the query/plan before classifying a server correctness defect.

Both tools also offer --allow-tie-replacement for SQL's unspecified choice of
rows within equal-distance groups. It permits repeated ANN results to exchange
keys only where the full exact oracle assigns exactly equal distances, keeping
cardinality and the exact-distance rank sequence unchanged. Every returned row,
all vector bytes and reported scores still undergo the original checks. Exact
oracle snapshots still require identical keys and values. Floating-point
tolerances never merge distinct oracle ranks. The original strict repeatability
mode remains the default; this option is useful for parallel scans with ties.
It does not suppress changes between unequal ranks or establish ANN recall.

Parallel IVF_AUX_TABLE caveat: its bounded SQ8 candidate heap can select different
keys with equal quantized scores. Those keys need not have equal exact vector
distances. Applying SQL predicates after candidate selection can also change
the returned row count. Both effects reproduced without DML on the original
Google Release implementation and on this branch (50 repeats per setting,
serial/parallel and iterative/non-iterative). The exact-tie option deliberately
does not accept these changes. A strict repeatability failure therefore needs
classification against the exact oracle; it is not by itself evidence of an
MVCC visibility error. Use serial scans for repeatability campaigns and retain
parallel failures for diagnosis. Do not disable row/version/score validation.

Passing finite campaigns is evidence for the exercised workloads, not a proof
that either implementation is free of all correctness bugs.

2026-11: Stronger, complementary coverage
--------------------------------------
Both tools support --filtered-completeness on a fresh `all` run with required
plan checks. Before any DML, every index is checked with bucket, label and range
predicates, all lists, and LIMIT greater than the TOTAL initial row count. The
heap therefore cannot discard any of the freshly built postings. Every matching
row must be returned, with the usual visibility, uniqueness, contents and scalar
distance checks. This is intentionally not inferred from max-neighbors alone:
that knob caps overfetch and is not a guarantee that H equals its value. The
phase is rejected on reused tables, where historical postings invalidate the
fresh-posting bound. The dedicated test table must have no external writers.

Ordinary selective/partial-probe ANN still has no minimum recall requirement.
For nonempty exact/empty ANN results, --empty-witnesses N (default 3 per
connection, 0 disables) records effective search settings, query, matching PK
samples, a forced unfiltered ANN query/plan, and how many of those candidates
match the original exact oracle. The surrounding SQL journal contains the
transaction history. These are diagnostic witnesses, not causal proof: removing
WHERE can change heap sizing and nondeterministic tied candidate selection.
Witness queries also undergo row/score validation; failures are not swallowed.

Both tools support --label-length 600 with --primary-key composite to exercise
long, differently sized physical keys. Defaults preserve each tool's previous
schema and fingerprint. Nondefault lengths change both the schema fingerprint
and generated values. Use heterogeneous --column dimensions (e.g. 1024 and129)
to exercise larger postings. This increases workload; it does not certify that
any particular split/retirement path actually executed.

The hyphen tool additionally supports opt-in --history-rounds N. It pins a
reader snapshot, alternates A->B and A->B->A vector changes, then reuses the
same current physical key/vector through DELETE+INSERT, alternating savepoint
and full writer rollback. Finally it tests reader-own PK moves and DELETE,
including rollback to savepoint. All foreign writes finish before the reader
takes record locks: InnoDB retains those locks after savepoint rollback.
Every boundary checks all configured indexes against the
visible base rows; old exact snapshots must remain unchanged outside own writes.
Values/targets/query vectors are seeded; SQL event ordering is explicit. Vector
changes do not themselves prove that the trained centroid assignment changed.
Required DML kinds must be enabled; this cannot silently turn a read-only run
into a write run. Existing --exhaustive-mvcc cases remain independently useful.

The hyphen tool's opt-in --lifecycle-rounds N performs instant ADD/DROP of a
dedicated extra column and rebuilds a seeded choice of vector index, checking
all indexes and unchanged exact rows after each boundary. This explicitly
permits dropping that helper column/index on its OWN test table. Failure leaves
the table at the failing stage for diagnosis. It runs before random workers,
not concurrently with DDL, and requires a write workload. Crash injection,
coordinated purge completion, joins/fanout and internal debug-sync page cuts
remain separate future extensions; no coverage is claimed for those here.

The continuous controller rotates ordinary, capacity-off/on, overfetch,
history, structural, restart and expansion profiles. Overfetch uses K=1/10/50
with --max-neighbors 500 and --max-expansion-postings 1000000. Capacity profiles
include LIMITs both within and above --max-neighbors 10 to check full and capped
results. History/lifecycle scenarios run in the hyphen implementation;
that profile substitutes the new schedules for its older coordinated suite.
The hyphen structural profile focuses DML on vector updates and deletes;
other profiles keep the full DML mixture. Both implementations retain their
own random generators and validators. The
restart profile hashes all committed base rows across a CLEAN shutdown, then
reopens the same table and revalidates ANN/MVCC. It is not a crash-recovery test.
Actual commands, hashes, seeds, settings and per-phase outcomes are retained.
New working artifacts and temporary files belong under /export/home/tmp/scratch.
No continuous run is started merely by installing these changes.

Offline oracle fault tests inject early EOF and stale snapshot results and
require rejection. They also test diagnostic bounds and schedule construction.
These tests do not claim mutation-testing coverage of a modified MySQL binary.

MTR sources for these scenarios (relative to mysql-test/suite/innodb_vector):
include/ann_candidate_capacity.inc; t/type_vector_ivf_own_pk_update_visibility.test;
include/ivf_mvcc_reuse_rollback.inc; include/ivf_scan_growth.inc;
t/type_vector_ivf_instant_ddl.test and t/type_vector_ivf_ddl_locking.test.
The baseline mysql-trunk-2026-05 resolves to8a4b20070f1c. The fuzzers borrow
scenario ideas, not the tests' expected result files or their implementation.

Example bounded workloads on an existing dedicated test server/database
(choose new table/output names; neither command starts a server):
  python vector_fuzzer/vector_fuzzer.py all --database test --table stronger_random --output runs/stronger_random --filtered-completeness --max-expansion-postings 1000000 --max-neighbors 500 --limits 1,10,50 --ann-stability diagnostic --clients 2 --iterations 5
  python vector-fuzzer/vector_fuzzer.py --database test --table stronger_history --log-dir runs/stronger_history --filtered-completeness --history-rounds 2 --lifecycle-rounds 1 --skip-coordinated --ann-stability diagnostic --clients 2 --transactions 5
For page-oriented stress add --primary-key composite --label-length 600 and
--column image:1024:EUCLIDEAN:sq8 --column text:129:EUCLIDEAN:sq8. Keep the fresh-table phase
separate from reuse mode and budget for the more expensive full-row oracles.
