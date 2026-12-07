IVF_AUX_TABLE correctness fuzzer â€” version 2
============================================

Python 3.10+. Based on the supplied demo and selected improvements from the
comparison tool. The initial delivery was developed without live server testing.
Subsequent integration fixes have been tested against IVF_AUX_TABLE; the
two Python implementations remain separate. Campaign artifacts record exact
server checkpoints and exercised coverage; see ../CONTINUOUS.txt.

QUICK START

  python -m pip install -r requirements.txt
  python -m unittest discover -v
  python vector_fuzzer.py --dry-run
  python vector_fuzzer.py --database scratch --clients 4 --records 2048 --dimensions 3

Use an existing scratch database. Set MYSQL_PWD, select another variable with
--password-env NAME, or use --ask-password. Passwords are not stored in artifacts.
TLS: --ssl-ca CA.pem, optionally --ssl-cert CERT.pem --ssl-key KEY.pem.
Unix socket: --socket PATH. Use --help for the complete parameter list.

The default run creates a uniquely named table. No DROP/TRUNCATE is performed.
Tables, committed changes and logs remain after success or failure. Clean up
manually. The log directory must be new.

Exception: explicit --lifecycle-rounds permits instant ADD/DROP of the helper
column and rebuilding an existing vector index on this tool's owned table.
See ../README.txt for filtered completeness, bounded empty-result witnesses,
long-key, structured-history and lifecycle options introduced in November2026.

WHAT CHANGED

* Compare revision and ALL raw vector columns, not just scalar distance/payload.
* Complete PRIMARY and IGNORE INDEX oracles by default; validate oracle sorting,
  duplicates and finite distances; batch PRIMARY point lookups.
* Heterogeneous columns, retaining multiple metric/encoding indexes per column.
* Upserts, PK moves, explicit all-column updates, weighted DML, dedicated readers,
  hot-key contention controls, and optional sampled checks after own writes.
* Separate MVCC scenarios for each DML: dirty writes, writer rollback and commit.
* force/ignore/auto access paths, accurate plan matching and coverage counters,
  correct LIMIT 0/known-empty plan exemptions.
* Bounded retries, cancellation rollback, progress reports, TLS, batched loading,
  verified table reuse, binary/nonfinite-safe evidence, optional ANN row logging.

Preserved: strict repeatability, exhaustive own-write checks, forced per-index
preflight, complete untruncated scans, float32-rounded generated inputs, payload-only
updates, and globally sequenced SQL logs written BEFORE execution.

Version 2 adds a revision column and ownership marker. Create a fresh v2 table;
version 1 and comparison-tool tables cannot be reused directly.

EXAMPLES (each command is one line)

Demo-shaped configuration:
  python vector_fuzzer.py --database scratch --columns 1 --implementations IVF_AUX_TABLE --metrics EUCLIDEAN --encodings sq8 --probes 1,4 --limits 10

Heterogeneous columns with multiple indexes on the same column:
  python vector_fuzzer.py --database scratch --implementations IVF_AUX_TABLE --column image:8:EUCLIDEAN,DOT:sq8 --column text:32:DOT:sq8 --clients 8 --readers 3

Each --column is NAME:DIM:METRICS:ENCODINGS. Metrics/encodings accept comma lists.
Repeated --column overrides the common schema options. --implementations applies
to all columns. Without --column, defaults create two 3D columns, each with
IVF_AUX_TABLE x EUCLIDEAN x sq8: 2 indexes total. IVF_AUX_TABLE supports SQ8 only. Test DOT using
--implementations IVF_AUX_TABLE --metrics EUCLIDEAN,DOT --encodings sq8;
explicit unsupported combinations are reported as SQL failures, not skipped.

Focused mutations:
  python vector_fuzzer.py --database scratch --dml update,pk_update,upsert --dml-weights update:5,pk_update:2 --read-ratio 0.7 --hot-rows 16 --hot-probability 0.9

Optimizer routing and filters:
  python vector_fuzzer.py --database scratch --access-paths force,ignore,auto --queries plain,bucket,range,label,empty --limits 0,1,10,4096

Read-only after setup:
  python vector_fuzzer.py --database scratch --dml none --clients 6 --repeats 5

Initialize once and reuse:
  python vector_fuzzer.py --database scratch --table vf_campaign --mode init --implementations IVF_AUX_TABLE --column image:8:EUCLIDEAN:sq8 --column text:32:DOT:sq8
  python vector_fuzzer.py --database scratch --table vf_campaign --mode run --implementations IVF_AUX_TABLE --column image:8:EUCLIDEAN:sq8 --column text:32:DOT:sq8 --seed 42

--mode all (default): create, load, build, verify, test.
--mode init: stop after setup/verification; no correctness checks claimed.
--mode run: reuse a matching v2 table. Supply the original schema options/order.
Reuse verifies both marker and actual column types/dimensions/nullability, PK,
engine, and vector indexes including implementation, metric, encoding and lists.
Only one fuzzer process should write a reused table at a time: ID allocation is
synchronized inside one process. Initialization commits every --batch-size rows.

CORRECTNESS

Each client uses a separate connection, REPEATABLE READ and explicit consistent
snapshots. Each check:
1. EXPLAIN the selected ANN path and the IGNORE-index exact path.
2. Read ALL matching exact rows, without LIMIT, ignoring every vector index.
3. By default also scan all matching PRIMARY rows, validate both oracles and
   compare complete membership, row versions and scalar distances.
4. Run ANN; reject duplicates, invisible/predicate-ineligible IDs, wrong metadata,
   revision or raw vectors, nonfinite/incorrect distances, and incorrect ordering.
5. Recheck returned IDs through PRIMARY in batches (--point-batch, default 256),
   preserving the predicate and snapshot.
6. Repeat ANN (--repeats, default 3) with pauses, requiring identical ordered rows
   and distance values by default. --ann-stability diagnostic records changes to
   approximate membership/order instead, while retaining every row-level oracle
   check and requiring common rows to retain their values/scores. Repeat complete
   oracle(s) and require an unchanged snapshot in either mode.

For unfiltered queries probing all lists, require min(LIMIT, visible row count)
results. Otherwise there is no recall threshold: missing rows, even empty ANN,
can be legal. IVF_AUX_TABLE are checked
independently, never required to agree or equal exact top-K. Coverage counts expose
empty ANN against nonempty oracles and the number of validated ANN rows.

The scalar function evaluated through PRIMARY is the distance reference. This tests
index reporting, not the mathematical scalar implementation. It avoids guessing
DOT sign or EUCLIDEAN vs squared-EUCLIDEAN semantics. The default function is VECTOR_DISTANCE.
Candidate queries use FETCH APPROXIMATE; full-scan and point-lookup oracles
remain exact.

ANN/oracle tolerances default to --atol 1e-6 --rtol 1e-5 (set both to 0 for exact
numerical equality). Ordering checks do not use tolerance. Repeated reads require
exact value equality. Equal exact-distance ties may permute within an individually
valid result; repeated order is strict by default. --allow-tie-reorder relaxes only
repeated tie ordering, not membership, values or distinct-distance rank order.
No SQL ID tie-breaker is added, because it could change index eligibility.

--oracle ignore removes the redundant full PRIMARY scan but retains the complete
IGNORE-index oracle and batched PRIMARY point checks. Full scans are intentionally
expensive in memory and time, especially with all raw vector columns projected.

PLANS AND COVERAGE

--access-paths force forces the selected index; ignore excludes all other vector
indexes; auto allows the optimizer to choose. Comma lists randomize those paths.
--plan-check required (default) fails ANN fallback; record records it; off disables
plan inspection. --skip-plan-check is an alias for off. --plan-pattern adapts the
default 'Index distance scan' operator regex. Index names must occur on scan lines.
In auto mode any configured index can satisfy the check. An inspected exact plan
must not use a vector index, even in record mode.

LIMIT 0 and the built-in known-empty predicate may skip index access. Such plans
are exemptions, not falsely credited vector coverage. Before random work, every
index gets a forced, positive-LIMIT, unfiltered preflight regardless of the random
query subset. Coordinated MVCC also uses broad forced queries. Thus an empty-only
or auto-only random workload still includes broad forced preflight queries.
Filtered queries are opt-in because only unfiltered ANN is demonstrated. Empty
reused tables may need --plan-check record to inspect fallback without failing.

MVCC AND WORKLOADS

One coordinated reader/writer scenario runs per enabled DML kind. It captures all
index baselines in one old reader snapshot, changes an ANN-returned row (or visible
fallback), checks while dirty and after rollback, repeats the write and checks while
dirty and after commit, then checks a fresh snapshot. Mutations are isolated so
later DML cannot mask intermediate effects. The committed attempt uses the same RNG
state; PK destinations can differ because rolled-back IDs are not reclaimed.
--skip-coordinated disables this phase; --dml none skips it automatically.

DML choices: insert, update (random nonempty subset of vector columns), update_all,
delete, replace, payload, upsert, pk_update. Updates change revision. --dml restricts
the subset; --dml-weights provides positive relative weights for enabled operations
(unspecified weights are 1). --read-ratio controls SELECT probability. --readers N
reserves reader clients; remaining clients are mixed. To disable post-setup writes,
use --dml none: setting all clients to readers alone still permits coordinated DML.

Every index is checked after each own DML and savepoint rollback by default.
--own-write-checks sample checks one random index instead. Fresh baselines after
own changes avoid comparing across the transaction's own writes. Transactions
randomly commit/rollback. --hot-rows and --hot-probability concentrate contention;
other targets include later allocated IDs. Gaps mean some DML affects zero rows.

Deadlocks (1213), lock timeouts (1205), and statement-local INSERT/PK_UPDATE duplicate
races (1062) roll back the whole transaction and retry up to --retries. Retry attempts
can generate different operations. Exhaustion fails; other SQL errors and correctness
violations are never silently skipped. --transactions bounds transactions per client;
conflict retries are additional and bounded. --seconds adds a per-client cap checked
between random transactions, excluding setup/MVCC. It is not a hard deadline.

--query-timeout is a socket I/O timeout, not a server execution deadline; large
builds/scans may need 300 or more. --lock-timeout controls InnoDB waits.
--progress-seconds controls random-workload reports (0 disables). Ctrl+C/SIGTERM
requests a stop; active checks finish or time out, unfinished worker transactions
roll back, and no new DML starts after cancellation is noticed.

ARTIFACTS

config.json: parameters, seed and column/index configuration; no password.
schema.sql: verified server-reported DDL.
events.jsonl: sequence numbers, clients, SQL starts before execution, parameters,
              completion hashes/counts/timings, plans and check counts.
failure-*.json: error, traceback, query and expected/actual rows where available.
summary.json: outcome, transaction/DML counts, observed and unobserved indexes,
              validated results/rows, empty-result counts and plan exemptions.

--log-results also stores initial/repeated ANN rows. Binary vectors use base64;
nonfinite values use explicit JSON objects. Successful full oracle rows are hashed,
not stored. Logs can grow large. Seeds reproduce initial data and per-client input
streams under the same execution path, not OS/server scheduling or lock outcomes.
Traces are diagnostic, not a deterministic replay engine. Old MVCC snapshots cannot
be restored after disconnect. Narrow operation/index/query subsets to isolate bugs.

Exit codes: 0 completed, 1 failure, 2 invalid CLI/existing log directory, 130 interrupted.
Non-init runs with no completed worker transaction fail. Exit 0 does not prove
nonempty ANN coverage: inspect validated_rows and unobserved_indexes. Init mode
explicitly reports no correctness checks.

VALIDATION AND LIMITS

Offline tests cover validators, fake SQL protocols, transaction control, schema
reuse, serialization, retries and cancellation. Live integration campaigns use
IVF_AUX_TABLE with EUCLIDEAN/COSINE/DOT and SQ8. Unsupported combinations remain visible failures. Compatibility with another
server version still requires validation. The standalone tool never starts a
server; the separate continuous controller manages isolated test servers.

No crash/restart injection, DDL concurrency, index rebuilds, NULL/malformed-vector
testing, or recall/performance assertions are included. The initial --records count
changes as DML runs. This is a correctness workload, not a throughput benchmark.
# Candidate-capacity coverage

--lists 1 --probes 1 --limits 499,500,501,1000 --max-neighbors 10
--max-expansion-postings 1000000 (or 0) exercises K greater than the candidate cap.
The tool leaves the cap independent of LIMIT (default 500). IVF_AUX_TABLE must respect
that cap even when LIMIT is larger. Full-probe, unfiltered cardinality checks
require enough candidate capacity; deliberately capped queries may underfill.
