# Copyright (c) 2026, Oracle and/or its affiliates.
# Licensed under GPLv2; see the repository LICENSE file.
"""Linux worker. Owns the machine lock for build, seed preparation and timing."""
import argparse
import csv
import gzip
import itertools
import json
import os
from pathlib import Path
import random
import shutil
import signal
import struct
import subprocess
import sys
import time
import traceback

from common import (apply_session_variables, cases, check_common, manifest, query, require,
                    save, search_controls, session_variables, sha, trial_order, validate_rows,
                    verify_files, uses_approximate_fetch)


def idle():
    forbidden = {"mysqld", "mysqltest", "ninja", "ninja-build", "cc1plus", "cc1",
                 "clang", "clang-21", "ctest", "perf", "make", "gmake"}
    for p in Path("/proc").glob("[0-9]*/comm"):
        try:
            name = p.read_text().strip()
            command = p.with_name("cmdline").read_bytes()
        except OSError:
            continue
        require(name not in forbidden and b"mysql-test-run.pl" not in command,
                f"Conflicting process {p.parent.name}: {name}")


def command(args, log, cwd=None, env=None, timeout=7200):
    save(str(log) + ".command.json", dict(argv=list(map(str, args)), cwd=cwd))
    with Path(log).open("wb") as out:
        proc = subprocess.Popen(list(map(str, args)), cwd=cwd, env=env, stdout=out,
                                stderr=subprocess.STDOUT, start_new_session=True)
        try:
            require(proc.wait(timeout=timeout) == 0, f"Command failed; inspect {log}")
        except BaseException:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGTERM)
                try:
                    proc.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
            raise


def output(args, **kwargs):
    return subprocess.check_output(list(map(str, args)), **kwargs).decode().strip()


def space(root, reserve_gib):
    require(shutil.disk_usage(root).free >= reserve_gib * 1024**3,
            f"Need {reserve_gib} GiB free on {root}; no automatic deletion of old runs")


def clean_clone(path, trial):
    path, trial = Path(path), Path(trial).resolve()
    require(not path.is_symlink() and path.resolve().parent == trial and
            path.name in ("data", "tmp"), f"Unsafe cleanup target: {path}")
    shutil.rmtree(path)


def clone(seed, target):
    require(not Path(target).exists(), f"Clone already exists: {target}")
    # Shared extents can defer copy-on-write work into the timed workload.
    # Finish a full physical copy and its writeback before starting mysqld.
    subprocess.run(["cp", "-a", "--reflink=never", str(seed), str(target)], check=True)
    subprocess.run(["sync"], check=True)


def build(root, site, backend, commit):
    config = dict(common=site.get("cmake_args", []),
                  backend=site.get("backend_cmake_args", {}).get(backend, []),
                  environment=site.get("environment", {}), cmake=site.get("cmake", "cmake"))
    env = dict(os.environ, **config["environment"])
    import re
    tools = {"CC": env.get("CC", "cc"), "CXX": env.get("CXX", "c++"), "cmake": config["cmake"]}
    for arg in config["common"] + config["backend"]:
        match = re.fullmatch(r"-DCMAKE_(C|CXX)_COMPILER(?::[^=]+)?=(.+)", arg)
        if match:
            tools["CC" if match[1] == "C" else "CXX"] = match[2]
    config["tools"] = {}
    for name, executable in tools.items():
        resolved = shutil.which(executable, path=env.get("PATH"))
        require(resolved is not None, f"Tool not found: {executable}")
        config["tools"][name] = dict(path=resolved, sha256=sha(resolved),
                                    version=output([resolved, "--version"], env=env))
    import hashlib
    key = hashlib.sha256(json.dumps([commit, config], sort_keys=True).encode()).hexdigest()[:20]
    dest = root / "builds" / (backend + "-" + key)
    if (dest / "ready.json").exists():
        ready = json.loads((dest / "ready.json").read_text())
        require(ready["commit"] == commit and ready["config"] == config, "Build cache mismatch")
        verify_files(dest, ready["files"], allow_symlinks=True)
        require(not output(["git", "-C", dest / "source", "status", "--porcelain",
                            "--untracked-files=no"]), "Cached source has tracked changes")
        return ready
    require(not dest.exists(), f"Incomplete build retained at {dest}; use a new workspace or inspect it")
    space(root, site.get("minimum_free_gib", 40))
    dest.mkdir(parents=True)
    source, binary = dest / "source", dest / "build"
    command(["git", "clone", "--shared", "--no-checkout", "--", site["repository"], source],
            dest / "clone.log", env=env)
    command(["git", "-C", source, "-c", "core.autocrlf=false", "checkout", "--detach", commit],
            dest / "checkout.log", env=env)
    require(output(["git", "-C", source, "rev-parse", "HEAD"]) == commit, "Wrong checkout")
    require(not (source / ".gitmodules").exists(), "Submodule checkout requires an explicit recipe")
    cmake = config["cmake"]
    command([cmake, "-S", source, "-B", binary, "-G", site.get("generator", "Ninja"),
             *config["common"], *config["backend"], "-DCMAKE_BUILD_TYPE=Release",
             "-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG", "-DWITH_LTO=OFF"],
            dest / "configure.log", env=env)
    command([cmake, "--build", binary, "--parallel", str(site.get("build_jobs", 4))],
            dest / "build.log", env=env, timeout=site.get("build_timeout_seconds", 21600))
    require(not output(["git", "-C", source, "status", "--porcelain", "--untracked-files=no"]),
            "Build modified tracked source")
    cache = (binary / "CMakeCache.txt").read_text()
    require("CMAKE_BUILD_TYPE:STRING=Release" in cache, "Not a Release build")
    tracked = [binary / "CMakeCache.txt", binary / "runtime_output_directory/mysqld",
               binary / "runtime_output_directory/ibd2sdi"]
    for directory in ("library_output_directory", "plugin_output_directory"):
        tracked.extend(p for p in (binary / directory).rglob("*") if p.is_file())
    ready = dict(root=str(dest), build=str(binary), source=str(source), commit=commit,
                 config=config, files={p.relative_to(dest).as_posix(): sha(p) for p in tracked})
    save(dest / "ready.json", ready)
    return ready


class Server:
    def __init__(self, runtime, backend, work, socket, bp, initialize=False):
        import pymysql
        self.work, self.proc, self.conn = Path(work), None, None
        self.work.mkdir(parents=True, exist_ok=True)
        (self.work / "tmp").mkdir(exist_ok=True)
        self.console = (self.work / "console.log").open("ab")
        b = Path(runtime["build"])
        env = dict(os.environ, **runtime.get("config", {}).get("environment", {}))
        env["LD_LIBRARY_PATH"] = str(b / "library_output_directory") + ":" + env.get("LD_LIBRARY_PATH", "")
        require(len(str(socket).encode()) < 104, "Use a shorter workspace path for the Unix socket")
        args = [str(b / "runtime_output_directory/mysqld"), "--no-defaults",
                "--basedir=" + str(b), "--datadir=" + str(self.work / "data"),
                "--tmpdir=" + str(self.work / "tmp"), "--socket=" + str(socket),
                "--pid-file=" + str(self.work / "mysqld.pid"),
                "--log-error=" + str(self.work / "mysqld.log"),
                "--lc-messages-dir=" + str(b / "share"),
                "--character-sets-dir=" + str(Path(runtime["source"]) / "share/charsets"),
                "--plugin-dir=" + str(b / "plugin_output_directory"), "--skip-networking",
                "--mysqlx=OFF", "--skip-log-bin", "--gtid-mode=OFF", "--local-infile=ON",
                "--innodb-buffer-pool-size=" + str(bp), "--innodb-buffer-pool-instances=1",
                "--innodb-buffer-pool-chunk-size=128M",
                "--innodb-redo-log-capacity=" + str(min(512*1024**2, max(64*1024**2, bp//8))),
                "--innodb-ddl-threads=4", "--innodb-parallel-read-threads=4",
                "--innodb-flush-method=O_DIRECT", "--innodb-flush-log-at-trx-commit=1",
                "--innodb-doublewrite=ON", "--innodb-buffer-pool-dump-at-shutdown=OFF",
                "--innodb-buffer-pool-load-at-startup=OFF",
                "--performance-schema-events-statements-history-size=20"]
        args += (["--cloudsql-vector=ON", "--cloudsql-vector-test-mode=OFF"] if backend == "google"
                 else ["--innodb-vector-tab-test-mode=OFF"])
        save(self.work / "server-command.json", args)
        try:
            if initialize:
                subprocess.run(args + ["--initialize-insecure"], env=env, stdout=self.console,
                               stderr=subprocess.STDOUT, check=True, timeout=300)
            self.proc = subprocess.Popen(args, env=env, stdout=self.console, stderr=subprocess.STDOUT)
            for _ in range(240):
                require(self.proc.poll() is None, f"Server exited; inspect {self.work}")
                try:
                    self.conn = pymysql.connect(unix_socket=str(socket), user="root", autocommit=True,
                                                read_timeout=3600, write_timeout=900, local_infile=True)
                    break
                except pymysql.err.OperationalError:
                    time.sleep(1)
            require(self.conn is not None, "Server startup timeout")
            require(int(self.sql("SELECT @@innodb_page_size")[0][0]) == 16384,
                    "Matched-seed recipe requires 16 KiB pages")
            save(self.work / "loaded-files.json", {
                p: sha(p) for p in sorted({line.split()[-1] for line in
                    Path(f"/proc/{self.proc.pid}/maps").read_text().splitlines()
                    if len(line.split()) >= 6 and line.split()[-1].startswith("/")})
                if Path(p).is_file()})
        except BaseException:
            self.abort()
            raise

    def sql(self, text, args=None):
        with self.conn.cursor() as cur:
            cur.execute(text, args)
            return cur.fetchall()

    def close(self):
        self.sql("SET GLOBAL innodb_fast_shutdown=0")
        self.sql("SHUTDOWN")
        self.conn.close()
        self.conn = None
        require(self.proc.wait(timeout=600) == 0, "Unclean server shutdown")
        self.console.close()

    def abort(self):
        if self.conn:
            self.conn.close()
            self.conn = None
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=120)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.console.close()

    def __enter__(self):
        return self

    def __exit__(self, typ, value, tb):
        try:
            if typ is None:
                self.close()
            else:
                self.abort()
        except BaseException:
            self.abort()
            raise


def check_data(server, fixture):
    sql = server.sql
    sql("USE bench")
    n, d = fixture["rows"], fixture["dimensions"]
    require(sql("SELECT COUNT(*),MIN(id),MAX(id),SUM(id),MIN(OCTET_LENGTH(v)),"
                "MAX(OCTET_LENGTH(v)) FROM vectors") == ((n, 1, n, n*(n+1)//2, 4*d, 4*d),),
            "Seed base-table dimensions/population mismatch")
    require(sql("SELECT COUNT(*),MIN(pk),MAX(pk),MIN(a)>=1,MAX(a)<=%s FROM joined", (n,))
            == ((n, 1, n, 1, 1),), "Seed join population mismatch")
    require(all(row[-1] == "OK" for row in sql("CHECK TABLE vectors,joined")), "CHECK TABLE failed")
    metadata = sql("SELECT dimension,num_leaves FROM information_schema.innodb_vector_indexes "
                   "WHERE table_name='bench.vectors' AND index_name='vi'")
    require(metadata == ((d, fixture["lists"]),), f"Index metadata mismatch: {metadata}")


def read_queries(fixture, count):
    p = Path(fixture["queries"]["path"])
    require(sha(p) == fixture["queries"]["sha256"], "Query file changed")
    with gzip.open(p, "rt") if p.suffix == ".gz" else p.open() as stream:
        queries = list(itertools.islice(csv.reader(stream), count))
    require(len(queries) == count and len({q[0] for q in queries}) == count, "Missing/duplicate queries")
    require(all(len(json.loads(q[1])) == fixture["dimensions"] for q in queries), "Query dimensions")
    return queries


def verify_outputs(sql, samples, queries, dimensions, backend):
    """Post-timing checks do not warm extra base/join pages between samples."""
    joins = {r[1]: r[0] for s in samples for r in s["rows"] if len(r) == 2}
    require(all(joins[r[1]] == r[0] for s in samples for r in s["rows"] if len(r) == 2),
            "Conflicting base PKs for the same joined row")
    for offset in range(0, len(joins), 1000):
        batch = sorted(joins)[offset:offset+1000]
        actual = dict(sql("SELECT pk,a FROM joined WHERE pk IN (" +
                          ",".join(["%s"]*len(batch)) + ")", batch))
        require(actual == {pk: joins[pk] for pk in batch}, "Wrong joined row")
    vectors = {}
    keys = sorted({r[0] for s in samples for r in s["rows"]})
    for offset in range(0, len(keys), 1000):
        batch = keys[offset:offset+1000]
        for pk, data in sql("SELECT id,HEX(v) FROM vectors WHERE id IN (" +
                            ",".join(["%s"]*len(batch)) + ")", batch):
            vectors[pk] = struct.unpack("<" + "f"*dimensions, bytes.fromhex(data))
    require(set(vectors) == set(keys), "Result contains missing base row")
    query_vectors = {q[0]: struct.unpack("<" + "f"*dimensions,
                     struct.pack("<" + "f"*dimensions, *json.loads(q[1]))) for q in queries}
    distances = {}
    inversions = []
    for sample in samples:
        values = []
        qid = sample["query_id"]
        for row in sample["rows"]:
            key = qid, row[0]
            if key not in distances:
                distances[key] = sum((a-b)**2 for a, b in zip(query_vectors[qid], vectors[row[0]]))
            values.append(distances[key])
        if any(a > b + 1e-5*max(1, a, b) for a, b in zip(values, values[1:])):
            inversions.append(dict(case=sample["case"], query_id=qid, repeat=sample["repeat"]))
    require(backend == "google" or not inversions, "IVF_AUX_TABLE real-distance ordering failed")
    return dict(base_rows_checked=len(keys), joined_rows_checked=len(joins), inversions=inversions,
                note="Float32 inputs, double L2-squared oracle, 1e-5 relative tolerance. "
                     "Google ordering differences are recorded, not silently treated as equality.")


def measure(root, run, runtime, backend, optimizer, block, fixture, request, workload):
    idle()
    work = run / f"trial-{block}-{backend}-{optimizer}"
    work.mkdir()
    seed = fixture["seeds"][backend]
    verify_files(seed["path"], seed["files"])
    clone(seed["path"], work / "data")
    verify_files(work / "data", seed["files"])
    queries = read_queries(fixture, request["query_count"])
    save(work / "case-definitions.json", workload)
    with Server(runtime, backend, work, root / "bench.sock", request["buffer_pool_bytes"]) as server:
        check_data(server, fixture)
        sql = server.sql
        sql("SET max_execution_time=30000")
        sql("SET optimizer_switch=%s", ("hypergraph_optimizer=" +
                                         ("on" if optimizer == "hypergraph" else "off"),))
        prefix = "cloudsql_vector_" if backend == "google" else "vector_search_"
        parallel = "parallel_search" if backend == "google" else "parallel"
        sql("SET " + prefix + parallel + "=OFF")
        applied = apply_session_variables(sql, session_variables(request, backend))
        save(work / "session-variables.json", applied)
        sort_buffer_size = int(sql("SELECT @@session.sort_buffer_size")[0][0])
        expansion_allowance = backend != "google" and bool(
            sql("SHOW VARIABLES LIKE 'vector_search_max_expansion_postings'"))
        approximate_fetch = backend != "google" and uses_approximate_fetch(sql)
        save(work / "query-syntax.json", dict(approximate_fetch=approximate_fetch))
        sql("UPDATE performance_schema.setup_consumers SET ENABLED='YES' WHERE NAME IN "
            "('events_statements_current','events_statements_history','events_statements_cpu')")
        sql("UPDATE performance_schema.setup_instruments SET ENABLED='YES',TIMED='YES' "
            "WHERE NAME LIKE 'statement/sql/%'")
        tid = sql("SELECT THREAD_ID FROM performance_schema.threads WHERE PROCESSLIST_ID=CONNECTION_ID()")[0][0]
        save(work / "settings.json", sql("SHOW VARIABLES"))
        require(int(sql("SELECT @@innodb_buffer_pool_size")[0][0]) == request["buffer_pool_bytes"],
                "Actual buffer pool differs from request")

        def configure(case, q):
            controls = search_controls(backend, case, fixture["rows"], expansion_allowance)
            sql("SET " + ",".join(name + "=%s" for name in controls), tuple(controls.values()))
            sql("SET @q=STRING_TO_VECTOR(%s)", (q[1],))
            return controls

        def ann_count():
            return int(sql("SELECT SUM(queries) FROM information_schema.innodb_vector_indexes")[0][0])

        plans = []
        for case in workload:
            controls = configure(case, queries[0])
            actual = sql("SELECT " + ",".join("@@session." + name for name in controls))[0]
            require(tuple(map(int, actual)) == tuple(controls.values()),
                    f"Search controls were clamped or changed: {controls}: {actual}")
            plan = sql("EXPLAIN FORMAT=TREE " + query(backend, case, approximate_fetch))
            expected = "vector index scan" if backend == "google" else "distance scan"
            require(expected in str(plan).lower(), f"ANN plan missing: {case}: {plan}")
            before = ann_count()
            for q in queries:
                configure(case, q)
                validate_rows(case, sql(query(backend, case, approximate_fetch)), fixture["rows"])
            require(ann_count() - before == len(queries), "Warmup did not execute ANN")
            plans.append(dict(case=case, sql=query(backend, case, approximate_fetch), plan=plan, controls=controls))
        save(work / "plans.json", plans)
        samples = []
        with (work / "samples.jsonl").open("x") as stream:
            for repeat in range(request["repeats"]):
                order = list(itertools.product(workload, queries))
                random.Random(2026110404 + repeat).shuffle(order)
                for case, q in order:
                    space(root, 2)
                    controls = configure(case, q)
                    before = ann_count()
                    tag = f"/* vb_{len(samples)} */ "
                    started = time.perf_counter_ns()
                    rows = sql(tag + query(backend, case, approximate_fetch))
                    wall = (time.perf_counter_ns() - started) / 1e9
                    pfs = sql("SELECT TIMER_WAIT,CPU_TIME,ROWS_SENT,ROWS_EXAMINED,MYSQL_ERRNO,"
                              "SORT_ROWS,SORT_MERGE_PASSES "
                              "FROM performance_schema.events_statements_history WHERE THREAD_ID=%s "
                              "AND SQL_TEXT LIKE %s ORDER BY EVENT_ID DESC LIMIT 1", (tid, tag + "%"))
                    require(len(pfs) == 1 and pfs[0][0] > 0 and pfs[0][1] > 0 and pfs[0][4] == 0,
                            f"Missing/error PFS sample: {pfs}")
                    require(ann_count() - before == 1, "Measured SELECT did not execute ANN")
                    validate_rows(case, rows, fixture["rows"])
                    require(pfs[0][2] == len(rows), "PFS ROWS_SENT mismatch")
                    status = Path(f"/proc/{server.proc.pid}/status").read_text()
                    require(next(line.split()[1] for line in status.splitlines()
                                 if line.startswith("VmSwap:")) == "0", "Server swapped during timing")
                    sample = dict(backend=backend, optimizer=optimizer, block=block, case=case["case"],
                                  query_id=q[0], repeat=repeat, wall_seconds=wall,
                                  pfs_seconds=pfs[0][0]/1e12, cpu_seconds=pfs[0][1]/1e12,
                                  rows_examined=pfs[0][3], rows=rows, controls=controls,
                                  sort_rows=pfs[0][5], sort_merge_passes=pfs[0][6],
                                  sort_buffer_size=sort_buffer_size)
                    stream.write(json.dumps(sample) + "\n")
                    stream.flush()
                    samples.append(sample)
        checked = verify_outputs(sql, samples, queries, fixture["dimensions"], backend)
        save(work / "output-checks.json", checked)
        save(work / "result.json", dict(passed=True, samples=len(samples)))
    verify_files(seed["path"], seed["files"])
    # Only successful, disposable copies are removed. Failed copies remain for diagnosis.
    clean_clone(work / "data", work)
    clean_clone(work / "tmp", work)


def main(root, run):
    import fcntl
    import resource
    root, run = Path(root).resolve(), Path(run).resolve()
    site = json.loads((run / "site.json").read_text())
    request = json.loads((run / "request.json").read_text())
    def interrupted(signum, frame):
        raise InterruptedError(f"Worker interrupted by signal {signum}")
    signal.signal(signal.SIGTERM, interrupted)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with Path(site.get("lock", root.parent / ".remote-tools.lock")).open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        idle()
        space(root, 3)
        commits = {backend: output(["git", "-C", site["repository"], "rev-parse", "--verify",
                                    "--end-of-options", request[backend] + "^{commit}"])
                   for backend in ("google", "two_ivfs")}
        save(run / "commits.json", commits)
        from seeds import seed_policy
        parameters = {key: request[key] for key in ("rows", "dimensions", "lists", "random_seed")}
        existing = [json.loads(p.read_text()) for p in sorted((root / "seeds").glob("*/fixture.json"))]
        seed_policy(existing, commits, parameters, request["seed_mode"])
        save(run / "machine.json", dict(host=output(["hostname"]), cpu=output(["lscpu"]),
                                        kernel=output(["uname", "-a"]),
                                        affinity=sorted(os.sched_getaffinity(0))))
        runtimes = {}
        for backend, commit in commits.items():
            save(run / "status.json", dict(phase="build-" + backend, pid=os.getpid()))
            runtimes[backend] = build(root, site, backend, commit)
        save(run / "runtimes.json", runtimes)
        caches = {backend: Path(rt["build"], "CMakeCache.txt").read_text()
                  for backend, rt in runtimes.items()}
        import re
        compilers = {backend: re.search(r"^CMAKE_CXX_COMPILER:[^=]+=(.*)$", cache, re.M)[1]
                     for backend, cache in caches.items()}
        require(len(set(compilers.values())) == 1, "Different C++ compilers in the two builds")
        save(run / "compiler.json", dict(paths=compilers,
                                         version=output([next(iter(compilers.values())), "--version"])))
        mem = dict((line.split(":")[0], int(line.split()[1])*1024)
                   for line in Path("/proc/meminfo").read_text().splitlines())
        require(mem["MemAvailable"] >= request["buffer_pool_bytes"] + 4*1024**3,
                "Insufficient memory for buffer pool and server overhead")
        from seeds import get_seed
        save(run / "status.json", dict(phase="seed", pid=os.getpid()))
        fixture = get_seed(root, run, runtimes, commits, request)
        check_common(fixture)
        save(run / "fixture.json", fixture)
        workload = cases(request.get("heap_matched", False))
        if request.get("case_ids") is not None:
            workload = [workload[i] for i in request["case_ids"]]
        save(run / "case-definitions.json", workload)
        queries = read_queries(fixture, request["query_count"])
        for block in range(request["blocks"]):
            for backend, optimizer in trial_order(block):
                save(run / "status.json", dict(phase="measure", backend=backend, optimizer=optimizer,
                                               block=block, pid=os.getpid()))
                measure(root, run, runtimes[backend], backend, optimizer, block, fixture, request, workload)
        for runtime in runtimes.values():
            verify_files(runtime["root"], runtime["files"], allow_symlinks=True)
        loaded = {}
        for p in run.glob("trial-*/loaded-files.json"):
            for name, digest in json.loads(p.read_text()).items():
                require(name not in loaded or loaded[name] == digest, f"Runtime drift during trials: {name}")
                loaded[name] = digest
        for name, digest in loaded.items():
            require(sha(name) == digest, f"Loaded executable/library changed: {name}")
        files = {p.relative_to(run).as_posix(): sha(p) for p in run.rglob("*")
                 if p.is_file() and p.suffix != ".pyc" and
                 p.name not in ("status.json", "runner.log", "complete.json")}
        save(run / "complete.json", dict(passed=True, commits=commits, cases=workload,
                                         query_ids=[q[0] for q in queries], files=files))
        from report import render
        render(run)
        save(run / "status.json", dict(phase="complete", pid=os.getpid()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("run", type=Path)
    args = parser.parse_args()
    try:
        main(args.root, args.run)
    except BaseException:
        (args.run / "failure.txt").write_text(traceback.format_exc())
        save(args.run / "status.json", dict(phase="failed", pid=os.getpid()))
        raise
