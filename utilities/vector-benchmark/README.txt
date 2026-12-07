Copyright (c) 2026, Oracle and/or its affiliates.

Google / IVF_AUX_TABLE query comparison
================================

Run the same ANN workload against two exact Git revisions, using one matched
physical dataset. The default workload is 1M rows, 768 dimensions, 5000 lists,
SQ8 and EUCLIDEAN. Google uses its original CREATE/APPROX_DISTANCE syntax; the integrated
branch uses IVF_AUX_TABLE and VECTOR_DISTANCE. Both must build without source patches.
The runner detects whether the integrated server recognizes APPROXIMATE and uses
FETCH APPROXIMATE FIRST ... ROWS ONLY on those revisions; older revisions retain
LIMIT. Each trial records the chosen syntax in query-syntax.json and verifies
both the ANN plan and the ANN execution counter, preventing an accidental KNN
comparison. The benchmark metric is EUCLIDEAN, not DOT/DOT_PRODUCT.

Quick start
-----------
For the complete setup from an empty VM, including SSH, directory creation,
repository transfer/cloning and platform-specific commands, see RUNBOOK.txt.

Replace USER@HOST and /path/to/vector-bench with your SSH destination and the
absolute workspace path on that host. Use the same path in your site file.

The developer supplies four changing inputs:

  python utilities/vector-benchmark/bench.py run \
    --host USER@HOST \
    --path /path/to/vector-bench \
    --google GOOGLE_COMMIT \
    --two-ivfs TWO_IVFS_COMMIT

On first use, configure the host/workspace once:

  1. Make both Git revisions available in a repository on that host. This can
     be a normal checkout or a bare mirror; it is only read by the runner.
     Fetch new revisions there before requesting them. The runner resolves
     refs to full immutable commit IDs and creates isolated detached clones.
  2. Install the ordinary MySQL build prerequisites, the desired C/C++ compiler,
     CMake, Ninja, Python >=3.9 and PyMySQL. No credentials belong in site.json.
  3. Copy site.example.json, set repository/compiler/CMake paths and any ordinary
     platform-specific CMake arguments. Use the same toolchain for both builds.
     This file is a build recipe, not a way to apply source patches.
  4. Register it:

  python utilities/vector-benchmark/bench.py configure \
    --host USER@HOST \
    --path /path/to/vector-bench \
    --site my-site.json

Use --ssh "C:/Program Files/PuTTY/plink.exe" on Windows with Pageant, if desired.
Use --bootstrap-python /usr/bin/python3.11 when the host's default Python is old.
Those transport options apply to configure, run, status and fetch.

The remote workspace must be on a filesystem with sufficient local disk and
memory. The example refuses a new build below 40 GiB free; two full builds plus
the million-row seed can need substantially more. Budget for the actual build
configuration. Cached-build runs require at least 3 GiB free initially and keep
a 2 GiB timing reserve, but must also have room for their writable clones.
Datadir copies use cp --reflink=never followed by sync before server startup.
Budget for full copies: neither reflinks nor hardlinks are used. This avoids
deferring copy-on-write work or copy writeback into the measured workload.

Session settings and matched-heap controls
-----------------------------------------
To run the 105-scenario comparison with an 8 MiB sort buffer on both backends,
add these options to the run command:

  --session sort_buffer_size=8388608 --heap-matched

--session NAME=VALUE is repeatable. It sets SESSION variables on each measured
connection before warmup, not GLOBAL variables or settings for seed creation.
Use literal values: integer byte counts, ON/OFF, or the server's canonical
string value. Do not add SQL quotes or expressions such as 8*1024*1024.
Values are sent as bound SQL parameters. The server must accept the setting
without warnings and return the requested value; clamping/coercion fails the
trial rather than silently changing the experiment. Unknown, global-only or
unsupported variables also fail explicitly.

Backend-specific settings override shared settings. For example:

  --session sort_buffer_size=8388608 \
  --google-session sort_buffer_size=4194304 \
  --two-ivfs-session join_buffer_size=524288

This uses a 4 MiB sort buffer for Google and 8 MiB for IVF_AUX_TABLE; only IVF_AUX_TABLE
gets the specified join buffer. Both IVF_AUX_TABLE optimizers receive the same
IVF_AUX_TABLE overrides. Duplicate names within a scope are errors (case-insensitive).
The optimizer switch, vector search controls and measurement timeout belong
to the benchmark protocol and cannot be overridden this way. Requested and
read-back values are saved in each trial's session-variables.json, alongside
the full settings snapshot. Session settings do not affect seed/build identity.

--heap-matched retains the 78 standard scenarios (IDs 0..77) and appends 27
controls (IDs 78..104). For each non-expanding filtered/join scenario, the
control sets IVF_AUX_TABLE's vector_search_max_neighbors to SQL LIMIT. Google is
unchanged: outside its iterative path its heap already uses LIMIT. This is a
capacity control, not a claim of identical stopping, visibility or sorting.
Older IVF_AUX_TABLE revisions whose minimum max_neighbors exceeds a requested LIMIT
fail the read-back check; choose supported cases rather than silently clamp.
The full expanded matrix is 45,360 timed SELECTs at default repetition settings.

--cases selects IDs from the chosen matrix. For a focused comparison of the
three-probe, LIMIT 100, even-filter scenario and its matched-heap control:

  --heap-matched --cases 21,93 --session sort_buffer_size=8388608

All selected cases and policies are recorded in case-definitions.json and the
reports. Without these options the standard matrix and server session defaults
are retained; there is no implicit 8 MiB sort-buffer setting.

Seed policy
-----------
* No existing seed: generate a new one automatically.
* Same two full commits, workload parameters and recipe version: reuse it.
* Different commits/workload/recipe: stop before building and ask the developer
  to choose a policy via the command line.
* --reuse-seed: use the newest verified seed with the SAME workload/recipe even
  if its generating commits differ. Record both requested and seed commits.
  Each trial checks hashes, cold startup, CHECK TABLE, dimensions, list count,
  population, ANN plans and actual ANN execution. Reuse does not waive these
  checks or silently upgrade the golden; only disposable copies are started.
* --regenerate-seed: create a fresh seed with the requested commits. It does not
  delete or overwrite old seeds. The spelling --regenarate-seed is also accepted.

Rows, dimensions, lists and the random seed are part of seed identity. Reuse
cannot turn an 8D seed into a 768D seed. Changing build/compiler settings retains
commit identity but is separately recorded in runtime/seed provenance. Reuse of
a common trained model is intentional for comparisons of query implementation.

Seed generation is automatic, but deliberately fail-closed:
* Generate deterministic float32 points on a sphere, random join keys, and 16
  query vectors. Persist exact input files and representative byte checks.
* Initialize each branch's own DD. Observe engine and SDI object identities;
  consume any differences with ordinary dummy tables/indexes, not binary edits.
* Load the same values and create both indexes. Google explicitly requests SQ8;
  IVF_AUX_TABLE's SQ8 default is checked in its resulting SHOW CREATE output.
* Cleanly stop both servers. Check all physical columns/B-trees, engine IDs and
  SDI keys. Advance the receiver's transaction and redo horizons through real
  committed writes. Fully purge/stop before replacing files.
* Copy Google's identical vectors.ibd, joined.ibd and auxiliary .ibd into the
  independent receiver datadir. The DD, undo and redo stay branch-specific.
* Validate cold copies, rollback and ALTER/DROP, then freeze complete manifests.

This is a controlled benchmark construction recipe, NOT general tablespace
transport. Arbitrary future revisions can change IDs, layouts, metadata or
syntax. Unsupported differences cause an explicit failure with evidence; the
tool does not attempt heuristic ID/checksum rewriting. It requires 16 KiB pages,
unencrypted file-per-table data, the expected single auxiliary table and the
known Google/IVF_AUX_TABLE dialects. A new format may require a new seed recipe.

Measurement method
------------------
The full matrix has 78 configurations:
* probes = 1, 3, 100; LIMIT = 1, 10, 100;
* iterative OFF: plain, 50% WHERE, join, join plus 50% WHERE;
* iterative ON: plain, 50% WHERE, join plus 50% WHERE, 1% WHERE;
* six additional plain/iterative-ON cases: probes/LIMIT 1/150, 1/250,
  1/1000, 3/500, 3/750 and 3/1500, with max_neighbors=1000. These exercise
  queries near and beyond the first/second posting-group boundary on the
  default seed. Actual group counts depend on the trained distribution.

The base table is vectors(id BIGINT PRIMARY KEY,v VECTOR(768) NOT NULL).
joined(pk BIGINT AUTO_INCREMENT PRIMARY KEY,a BIGINT NOT NULL,KEY(a)) has 1M
uniformly random a values in [1,1M]. A base row can have zero, one or several
joined rows. The predicates are MOD(v.id,2)=0 and MOD(v.id,100)=0.

Each variant uses a fresh server and writable seed clone. A trial uses exactly
one optimizer: Google/traditional, IVF_AUX_TABLE/traditional or IVF_AUX_TABLE/hypergraph.
Three blocks rotate their order. For every configuration, all 16 vectors are
warmed first; three shuffled passes are measured. The default is 33,696 timed
SELECTs. No retraining or DML occurs between measured variants.

Parallel vector search is OFF. max_neighbors=500 except for the six additional
cases above. Google uses cloudsql_vector_iterative_filtering and
cloudsql_vector_iterative_filtering_max_neighbors. Current IVF_AUX_TABLE uses
vector_search_max_neighbors and vector_search_max_expansion_postings:
iterative OFF maps to zero expansion, ON to the base population. Older IVF_AUX_TABLE
revisions use vector_search_iterative_filtering, detected at runtime.

These settings do not imply identical work. Google can retain only LIMIT
candidates outside its iterative path, and does not expand plain queries.
Current IVF_AUX_TABLE bounds the collector by max_neighbors, expands only after a
group without overflow, and counts examined expansion postings. With expansion
enabled it caches up to 2*probes centroid IDs, still scans probes lists per
group, and requests the remaining order only after those cached IDs run out.
Caching centroid IDs does not authorize scanning a second group. No benchmark
setting changes probes to 2*probes. Compare output counts alongside timings;
the tool does not require Google and IVF_AUX_TABLE to return identical results.
Per-case controls are checked against actual session values before timing and
recorded with plans and samples. Changed or clamped controls fail the trial.

Buffer pool defaults to 12 GiB. Redo is
min(512 MiB,max(64 MiB,BP/8)); both implementations use the same settings. This is
a warmed-query benchmark, not an OS-cache-flushing or cold-I/O experiment.

PFS statement time is primary. Client wall time, statement CPU, rows examined,
full output PKs, plans and settings are retained. Statement CPU is not aggregate
parallel-worker CPU. Returned joined identities and base rows are checked after
timing, as is actual float32-base-vector EUCLIDEAN order with a double oracle/tolerance.
Google ordering differences are recorded rather than silently treated as the
integrated branch's stronger real-rescoring contract. This is not a recall test.
Per-query SORT_ROWS and SORT_MERGE_PASSES are also retained. A nonzero merge
count identifies a sort that spilled; the report counts such queries and sums
the merge passes. The actual session sort-buffer budget is recorded even when
no override was requested.

Results
-------
The command waits, fetches compact evidence and prints the table. It also writes
summary.html, summary.csv, summary.json and summary.txt under the local output
directory (default vector-benchmark-results/RUN_ID).

Each scenario/optimizer row includes:
* case ID, heap policy, max-neighbors settings and actual sort-buffer budget;
* Google and IVF_AUX_TABLE median PFS duration (means are also in CSV/JSON);
* average number of SQL output rows for both;
* query speed gain: sum(Google time)/sum(IVF_AUX_TABLE time)-1;
* result throughput gain: (IVF_AUX_TABLE rows/time)/(Google rows/time)-1;
* ranges of per-block query and result-throughput gains;
* equal output-count, identical ordered-result and identical result-set pairs;
* spilled-query counts (HTML/text), plus sort-row/merge-pass totals (CSV/JSON);
* average SQL rows examined (not quantized postings visited).

Positive percentages mean IVF_AUX_TABLE is faster. Empty-result queries contribute
their time. If an entire side returns zero rows, result throughput is n/a.
More output rows are different work, not automatically better recall. Ratios
use total paired times; they are not ratios of the displayed median durations.
The block range exposes variability but is not a confidence interval or a
claim of statistical significance. No inference is made from tiny noisy gains.
Older evidence without sort counters is still readable; missing measurements
are n/a, not zero. Per-block result-throughput values are retained in CSV/JSON;
their min/max are n/a if any block has zero output on either side.

Lifecycle and recovery
----------------------
Use --detach to return after launch. It survives SSH disconnect/laptop reboot:

  python utilities/vector-benchmark/bench.py status --host HOST --path PATH --run RUN_ID
  python utilities/vector-benchmark/bench.py fetch  --host HOST --path PATH --run RUN_ID

A machine-wide flock covers building, generating and measuring. The worker
refuses to overlap a visible mysqld/build/MTR/perf process. It does not kill other
work. Agree on the same lock with other developers and use an otherwise idle VM;
process-name checks cannot rule out every possible source of interference.

Failures leave logs and their disposable datadirs for investigation. Successful
trial datadirs are removed; seed/build caches and concise evidence stay. A failed
build directory is not reused automatically. SIGTERM requests worker cleanup;
hard-killing a worker or rebooting the host can leave a child to inspect manually.
Never delete a datadir while its server is running. There is no blind retry or
resume halfway through an incomplete timing block; start another run instead.

Review the configuration and failed logs on the host. No source changes, branch
updates, source patches, commits, pushes or external messages are made by this
tool. Building a requested revision is not a claim that its correctness suites
passed. This first version measures ANN queries only, not creation or DML timing.

Development / quick smoke
-------------------------
  python -m unittest discover -s utilities/vector-benchmark -p test_benchmark.py -v

For a fast runtime check, use --rows 2048 --dimensions 8 --lists 10
--buffer-pool-gib 0.5 --query-count 2 --repeats 1 --blocks 1 --cases 8,11,41.
That is a smoke test, not a meaningful performance comparison.

Validation evidence for this version is recorded separately; do not confuse
small runtime smoke checks with a new full Release build or a million-row
timing run.
