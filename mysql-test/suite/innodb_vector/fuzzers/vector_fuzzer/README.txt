# IVF_AUX_TABLE correctness fuzzer

A standalone Python 3.10+ tool built from the supplied SQL demo. It connects to a server you specify. It never starts a server, reads server source, drops a table, or creates a database.

## Quick start

Use an existing database on your test server and a **new, dedicated table name**. If `--table` is omitted, `init`/`all` generate a unique name and save it in `config.json`. `all` creates the table, loads data, builds indexes, checks every index in preflight, runs coordinated MVCC scenarios, and starts concurrent clients. It leaves the table and committed changes available for investigation.

```sh
python -m pip install -r requirements.txt
python vector_fuzzer.py all --host 127.0.0.1 --port 3306 --user root --database test --ask-password --table vf_trial_01 --records 2048 --dimensions 3 --columns 2 --encoding sq8 --distance EUCLIDEAN --implementations IVF_AUX_TABLE --clients 6 --seed 123 --output runs/trial_01
```

Supply the password through the prompt or the environment variable named by `--password-env` (default `MYSQL_PWD`). Passwords are not CLI arguments and are not included in artifacts. For TLS, use `--ssl-ca CA.pem`; client certificates additionally use `--ssl-cert CERT.pem --ssl-key KEY.pem`. Unix socket connections use `--unix-socket PATH`.

To exercise candidate-capacity boundaries, use --lists 1 --probes 1
--limits 499,500,501,1000 --max-neighbors 10 --max-expansion-postings 1000000 (or 0).
The candidate cap defaults to 500 and is never increased to the query LIMIT
by the tool. Full-probe cardinality is asserted only for unfiltered scans whose
LIMIT fits the cap and whose transaction has no own writes. Larger LIMITs may
legitimately return fewer rows. Visibility, uniqueness and distance checks
remain enabled. The dedicated fresh-table filtered-completeness check explicitly
raises the cap above the table population.

These commands need no server:

```sh
python vector_fuzzer.py --help
python vector_fuzzer.py ddl --column image:3:EUCLIDEAN:sq8 --column text:16:DOT:flat
python -m unittest -v test_vector_fuzzer
```

`ddl` only prints SQL; it neither imports the driver nor creates files. The offline tests use synthetic rows and protocol fixtures; they never connect to MySQL.

## What is checked

See ../README.txt for --filtered-completeness, --empty-witnesses and
--label-length. These add fresh-table filtered cardinality checks, bounded
empty-result diagnostics and long-key workloads without changing normal ANN
recall expectations. The second independent tool supplies structured-history
and DDL scenarios; this tool retains its own random workload and validators.

Every worker owns a separate connection with `REPEATABLE READ`, `hypergraph_optimizer=on`, and explicit `START TRANSACTION WITH CONSISTENT SNAPSHOT`. For each randomized query, the tool sets a query vector with `STRING_TO_VECTOR` and chooses a column/index, LIMIT, and probe count.

1. It reads all predicate-matching rows and their scalar distances with `FORCE INDEX(PRIMARY)`.
2. By default it also runs exact KNN with `IGNORE INDEX` listing **every** vector index. Both full oracles must agree on membership, row contents, distances, and ascending distance order. The oracle LIMIT is the full snapshot row count plus one, so a valid approximate neighbor cannot be rejected merely for ranking beyond a truncated KNN prefix.
3. It runs ANN using the selected access path and checks that every result is in the oracle. IDs must be unique, all projected row fields must match, and distances must match within `--atol`/`--rtol`. The projection includes metadata and **all raw vector columns**, catching wrong-column and stale-version errors even when distances happen to match.
4. It checks that ANN is an ascending subsequence of the full exact ranking. For an unfiltered query probing every list, it also requires exactly min(LIMIT, visible row count) results. Other queries have no minimum recall requirement; empty ANN results over a nonempty oracle are counted explicitly.
5. It verifies ANN rows again through batched PRIMARY-key point lookups with the same predicate and distance expression.
6. It repeats identical ANN queries, holding the same snapshot and parameters while other clients write. The default --ann-stability strict requires candidate membership and order to repeat. --ann-stability diagnostic records changes to approximate membership/order, while still requiring every returned row to satisfy the current complete oracle and common rows to retain their values and scores. Exact scans must repeat in both modes. The final repeat also rechecks the complete oracle.

Different implementations are checked independently. Their results are never required to agree. SQ8 candidates must report distances to the visible original vectors, rather than quantized approximations.

The distance oracle is the server's scalar function evaluated through PRIMARY. This detects vector-index distance errors without assuming whether EUCLIDEAN means squared EUCLIDEAN or Euclidean EUCLIDEAN, or which DOT sign convention is used. It does not independently prove the scalar function's mathematical implementation. The default function is `VECTOR_DISTANCE`. Candidate queries use `FETCH APPROXIMATE`; full-scan and point-lookup oracles remain exact.

**Ties and repeatability:** SQL with only `ORDER BY distance` does not specify ID order within equal distances, so ANN and the independent exact oracle may order ties differently. However, **repeated executions of the same ANN query require identical row order and values by default**, including distances and ties at the LIMIT boundary. `--repeatability tolerant` restores the earlier policy: distance roundoff and permutations of exactly tied rows are permitted, while membership must remain unchanged. `--strict-ties` can require stable tie order even in tolerant mode. Tolerances apply when comparing ANN against the oracle; they do not permit reversing distinct oracle ranks or descending reported distances. The tool does not append an ID tie-breaker, which could change vector-index eligibility.

## Workloads and parameters

Common settings:

| Parameter | Meaning |
| --- | --- |
| `--records 2048` | Initial rows loaded by `init`/`all` |
| `--dimensions 3 --columns 2` | Dimensions and count of vector columns |
| `--distance EUCLIDEAN` | `EUCLIDEAN` or `DOT` |
| `--encoding sq8` | `flat` or `sq8` |
| `--metrics EUCLIDEAN,DOT --encodings sq8` | Cartesian index matrix on each column; overrides corresponding column fields |
| `--implementations IVF_AUX_TABLE` | The IVF_AUX_TABLE implementation, indexed on every vector column |
| `--column image:3:EUCLIDEAN,DOT:flat,sq8` | Repeat for heterogeneous dimensions and per-column metric/encoding matrices |
| `--lists 8 --probes 1,4` | Index lists and randomly chosen probe counts; probes must be <= lists |
| `--limits 1,10,50` | Randomly chosen ANN LIMITs; zero and large limits are supported |
| `--distribution mixed` | `uniform`, `clustered`, `duplicates`, `zero`, or a random mix |
| `--clients 6 --readers 3` | Total clients and dedicated reader clients; remaining clients mix operations |
| `--iterations 100 --tx-size 4` | Maximum transactions per client and operations per transaction |
| `--duration 60` | Optional soft deadline for starting random transactions, in addition to iterations |
| `--repeats 3 --hold-ms 30` | Same-snapshot repeat count and approximate delay between repeats |
| `--rollback-rate 0.3` | Fraction of random transactions rolled back |
| `--savepoint-rate 0.15` | Fraction of DMLs wrapped in savepoints |
| `--savepoint-rollback-rate 0.5` | Probability of rolling back a selected savepoint; use 1 for guaranteed rollback coverage |
| `--read-after-write 0.5` | Probability of validating one index after DML in sampled mode |
| `--check-after-dml all` | Check every index after each DML and savepoint rollback; overrides read-after-write probability |
| `--repeatability exact` | Exact repeated values/order; use `tolerant` to relax numerical equality and tie order |
| `--hot-rows 32 --hot-probability 0.7` | Contended key group and probability of targeting it |
| `--seed 123` | Per-client seeded random generators |

By default half the clients are dedicated readers, while the rest mix SELECTs and DMLs. With one client the client is mixed. `--readers 0` makes every client mixed. Newly allocated insert IDs are shared safely between threads; transactions still contend through updates, deletes, replacements, upserts, and PK moves. IDs are not reclaimed after rollback.

Choose any subset of operations with optional relative weights:

```sh
python vector_fuzzer.py all --table vf_updates --operations select:10,update:3,update_all:1 --clients 8 --readers 4 --iterations 500 --seed 42
```

Supported operations: `select`, `insert`, `update` (one random vector column plus metadata), `update_all` (all vector columns plus metadata), `update_subset` (an arbitrary nonempty vector-column subset plus metadata), `vector_update` (an arbitrary nonempty vector-column subset **without changing metadata**), `payload` (label, bucket, and revision **without changing vectors**), `delete`, `replace`, `upsert`, and `pk_update` (move a row to a newly allocated ID). The default workload includes all these operations. After a DML, any comparison baseline is recaptured; equality across the transaction's own changes is not required. Optional reads before and after rollback-to-savepoint also check own-write visibility.

`--check-after-dml sampled` is the default and uses `--read-after-write`. `all` checks every configured index immediately after every DML and again after any rollback-to-savepoint. This applies only when `select` is enabled. Exhaustive checks are intentionally opt-in because a large index matrix multiplies the full-scan oracle cost.

`--operations select` produces a read-only **run** and skips coordinated writer scenarios. `init`/`all` still create and load the table. `--operations insert,delete --readers 0` exercises only DML during the workload and reports that no correctness queries were performed. Deadlocks (1213), lock timeouts (1205), and INSERT/PK-move duplicate-key races (1062) roll back the entire transaction and retry up to `--retries`. Exhausted retries fail the run; unrelated SQL errors are not ignored.

Choose query shapes with `--query-shapes plain,bucket,range,label,empty`. These exercise no filter, equality filters, ID ranges, metadata equality, and a guaranteed empty predicate. The default is `plain`, matching the demo's demonstrated ANN shape. Filtered queries can expose optimizer limitations: a fallback is a coverage failure by default, rather than a false claim that an ANN index was tested.

`--access-paths force,ignore,auto` selects among forcing one index, ignoring every other vector index, and letting the optimizer choose. In `auto` mode either implementation/encoding is acceptable for the same column and metric. `EXPLAIN FORMAT=TREE` must show the demo's `Index distance scan ... using INDEX_NAME` for the intended index. Index-name matching respects full name boundaries. LIMIT 0 and known-empty queries need not access an index. The initial PRIMARY and IGNORE-index oracle plans are also checked to ensure no vector index is used. `--plan-pattern REGEX` adapts the vector operator spelling while preserving index-name checks. Use `--plan-check record` to retain unexpected plans without failing, or `off` to disable plan checks. Summary coverage lists indexes actually observed in vector scan plans.

Preflight checks each configured index before the MVCC suite and random workload, including read-only runs. It respects the selected query shapes, paths, limits, and probes, so configurations consisting solely of empty queries or LIMIT 0 may still show no actual vector scan coverage. `--skip-preflight` disables it. DML-only workloads skip both preflight and MVCC scenarios, preserving the requested operation subset.

## Coordinated MVCC scenarios

Before the random workload, two connections test four rounds by default:

1. Capture ANN and exact results for every configured vector index in an old reader snapshot.
2. Have a writer change an ANN-returned row, where possible, while keeping its transaction uncommitted. Check the reader again.
3. Roll the writer back and check the old snapshot again.
4. Repeat the change and commit the writer; check that the old reader still returns identical results.
5. Start a fresh reader snapshot and validate ANN against the newly visible PRIMARY rows.

The default rounds cover update-all-columns, delete, insert, and replace. The suite selects only DMLs enabled by `--operations`; it also uses the selected query shapes and access paths. Set `--mvcc-rounds 0` to disable it, or increase the count to cycle through all enabled DML kinds. Pure SELECT and pure DML workloads skip the suite. If ANN is empty, the suite targets an existing PRIMARY row where available. Changes committed by this suite remain in the test table.

## Separate initialization, reuse, and mixed schemas

```sh
python vector_fuzzer.py init --table vf_mixed --records 4096 --column image:8:EUCLIDEAN:sq8 --column text:32:EUCLIDEAN:sq8 --output runs/mixed_init
python vector_fuzzer.py run --table vf_mixed --column image:8:EUCLIDEAN:sq8 --column text:32:EUCLIDEAN:sq8 --clients 12 --iterations 1000 --seed 99 --output runs/mixed_run
```

For SQ8 coverage (two columns, EUCLIDEAN), with exhaustive own-write checks:

```sh
python vector_fuzzer.py all --database test --ask-password --columns 2 --implementations IVF_AUX_TABLE --metrics EUCLIDEAN --encodings sq8 --check-after-dml all --savepoint-rollback-rate 1 --clients 6 --seed 123 --output runs/matrix
```

Per-column matrices can differ, for example `--column image:8:EUCLIDEAN,DOT:sq8 --column text:32:EUCLIDEAN:sq8`. The global `--metrics` and `--encodings` flags override only their corresponding fields on every column. A single metric/encoding configuration retains the original index names and schema fingerprint, so previously initialized managed tables remain usable with the same schema options. Matrix support is opt-in; the default remains two indexes (two columns, IVF_AUX_TABLE/EUCLIDEAN/sq8).

For `run`, provide the table name and same effective column/matrix definitions, implementation list/order, and list count used during initialization. `run` retains the legacy default table name `vector_fuzz` if omitted. The tool checks its schema fingerprint, actual column dimensions, vector index implementations/options, and projection before writing. This intentionally supports its own dedicated tables rather than arbitrary existing application tables. Re-running `init`/`all` against an existing table fails without deleting it. The database must already exist. A partial initialization is left intact for inspection.

Useful small/boundary configurations include `--limits 0,1,2049`, `--distribution duplicates`, `--distribution zero`, `--probes 8`, `--encoding flat`, and either implementation on its own. The server may impose minimum training rows or dimension limits; those are not specified by the demo, so unsupported configurations surface as SQL failures with their statements recorded.

## Artifacts and interpreting results

Each invocation that connects creates a new output directory. It contains:

- `config.json`: seed and options, without passwords.
- `schema.sql`: server-reported schema after verification.
- `events.jsonl`: one shared, globally sequenced event stream. Every statement is logged **before execution** as `sql_start`; its `sql_end` or `sql_error` references the start sequence. A start without a completion identifies an in-flight/interrupted statement. Successful SELECTs include row counts and SHA-256 result hashes. Sequence numbers order observations, not the server's internal commit or execution order.
- `setup.jsonl`, `preflight.jsonl`, `mvcc-*.jsonl`, `client-*.jsonl`: per-connection copies with the same global sequence numbers, including statements, parameters, boundaries, timings, plans, and query descriptions. `--trace-results ann` additionally retains full successful ANN rows; by default successful results are hashed. Full relevant ANN/oracle rows remain in failure evidence regardless of this setting.
- `failure.json`: first failure, client, traceback, relevant query, and expected/actual rows when available. Raw vectors use base64; non-finite distances remain reportable.
- `summary.json`: completion status, counters, checked rows, observed index plans, and coverage gaps.

Exit status is `0` for completed work, `1` for a correctness/coverage/SQL failure, `2` for invalid CLI options or an existing output directory, and `130` for interruption. A run configured with positive `--iterations` fails if no random transaction completes, or if SELECTs are enabled and no correctness query is validated. `--iterations 0` explicitly allows preflight/MVCC-only runs. `completed` means no failure was found in the exercised workload; check `correctness_checks_performed`, `ann_rows_checked`, and unobserved indexes before interpreting coverage. Outside the strict unfiltered/full-probe cardinality check, empty ANN results can be legal; a run with no ANN rows cannot establish row-level correctness. Ctrl+C requests an orderly stop; active database calls finish or hit their socket timeout. Unfinished transactions are rolled back when connections close.

The seed reproduces data and per-client random choices under the same execution path, not thread scheduling. Retries and interleavings can change the subsequent workload. Traces record each connection's actual SQL with timestamps for investigation; this is not a deterministic concurrency replay engine. Only one fuzzer process should write a given managed table at a time, since ID allocation is coordinated within one process.

Full exact scans are intentionally expensive: they provide a complete correctness oracle. Start small, then scale records, dimensions, and clients. `--oracle primary` removes the redundant IGNORE-index scan while retaining complete PRIMARY scans and point lookups. `--duration` applies to the random workload, excluding initialization, preflight, and coordinated MVCC rounds, and is checked between transactions; it is not a hard wall-clock limit.

## Validation performed for this delivery

The included offline tests exercise valid subsets, wrong distances, fabricated/invisible IDs, duplicate IDs, reversed ranks, strict/tolerant repeatability, stale vectors and versions, membership/oracle drift, complete-oracle limits, point-lookup SQL, ANN/exact plan verification, configurable operator matching, matrix schemas, isolated updates, exhaustive savepoint checks, read-only preflight, zero-work guards, concurrent global trace sequencing, SQL-before-execution logging, serialization of non-finite values, seeded generation, and whole-transaction deadlock retries. Subsequent integration work has run this tool against IVF_AUX_TABLE. These bounded runs establish coverage of the tested checkpoints, not compatibility with every server version or the absence of defects. The continuous controller records exact source/binary hashes and per-campaign results; see ../CONTINUOUS.txt.

Live capability note: IVF_AUX_TABLE supports EUCLIDEAN, COSINE and DOT_PRODUCT (CLI DOT),
with SQ8 encoding. Explicit matrices
can describe unsupported combinations, which remain visible SQL failures.
