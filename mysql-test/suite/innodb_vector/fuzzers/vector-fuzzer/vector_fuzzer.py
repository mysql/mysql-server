#!/usr/bin/env python3
"""Concurrent IVF_AUX_TABLE correctness fuzzer; see README.txt. Python 3.10+."""
from __future__ import annotations

import argparse
import base64
from collections import Counter
import concurrent.futures
import dataclasses
import datetime as dt
import hashlib
import getpass
import json
import math
import os
from pathlib import Path
import random
import re
import struct
import signal
import sys
import threading
import time
import traceback


class Violation(AssertionError):
    def __init__(self, message, **evidence):
        super().__init__(message)
        self.evidence = evidence


class StopRequested(Exception):
    pass


def dump(value, **kwargs):
    def safe(v):
        if isinstance(v, (bytes, bytearray, memoryview)):
            return {"base64": base64.b64encode(bytes(v)).decode("ascii")}
        if isinstance(v, float) and not math.isfinite(v):
            return {"nonfinite": repr(v)}
        if dataclasses.is_dataclass(v):
            return safe(dataclasses.asdict(v))
        if isinstance(v, dict):
            return {k: safe(x) for k, x in v.items()}
        if isinstance(v, (list, tuple)):
            return [safe(x) for x in v]
        return v
    return json.dumps(safe(value), default=str, allow_nan=False, **kwargs)


def require(condition, message, **evidence):
    if not condition:
        raise Violation(message, **evidence)


def ident(value):
    if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]{0,63}", value):
        raise ValueError(f"Unsafe SQL identifier: {value!r}")
    return f"`{value}`"


def sql_metric(metric):
    return "DOT" if metric == "DOT" else metric


def csv_values(value, allowed=None, cast=str):
    values = list(dict.fromkeys(cast(x.strip()) for x in value.split(",")))
    if not values or (allowed and any(x not in allowed for x in values)):
        raise ValueError(f"Invalid list {value!r}; allowed: {allowed}")
    return values


@dataclasses.dataclass(frozen=True)
class Column:
    name: str
    dimensions: int
    metrics: tuple
    encodings: tuple


@dataclasses.dataclass(frozen=True)
class Index:
    name: str
    column: str
    implementation: str
    metric: str
    encoding: str


def indexes(a):
    return [Index(f"vi_{c}_{impl.lower()}_{metric.lower()}_{enc}",
                  col.name, impl, metric, enc)
            for c, col in enumerate(a.column_specs) for impl in a.implementations
            for metric in col.metrics for enc in col.encodings]


def dimensions(a, ix):
    return next(c.dimensions for c in a.column_specs if c.name == ix.column)


def marker(a):
    configuration = dict(columns=a.column_specs, implementations=a.implementations, lists=a.lists)
    if a.primary_key != "bigint":
        configuration["primary_key"] = a.primary_key
    if a.label_length != 64:
        configuration["label_length"] = a.label_length
    return "vector-fuzzer-v2:" + hashlib.sha256(dump(configuration, sort_keys=True).encode()).hexdigest()[:24]


def schema(a):
    cols = ", ".join(f"{ident(c.name)} VECTOR({c.dimensions}) NOT NULL" for c in a.column_specs)
    key = "id BIGINT PRIMARY KEY"
    if a.primary_key == "composite":
        key = "id BIGINT NOT NULL"
        # id remains the oracle's unique row identity; mutable label belongs to
        # the physical PK, so payload/REPLACE/UPSERT also exercise key changes.
        cols += ", PRIMARY KEY(id,label), UNIQUE KEY logical_id(id)"
    yield (f"CREATE TABLE {ident(a.table)} ({key}, "
           f"label VARCHAR({a.label_length}) NOT NULL, bucket INT NOT NULL, revision BIGINT NOT NULL, "
           f"{cols}) ENGINE=InnoDB COMMENT='{marker(a)}'")


def index_ddl(a):
    for ix in indexes(a):
        yield (f"CREATE VECTOR INDEX {ident(ix.name)} ON {ident(a.table)}({ident(ix.column)}) "
               f"USING {ix.implementation}(distance={sql_metric(ix.metric)}, lists={a.lists}, encoding={ix.encoding})")


def vector(rng, dimensions, distribution):
    # Round to float32 before serializing so generated inputs fit VECTOR storage.
    mode = rng.choice(["uniform", "clustered", "ties", "zero"]) if distribution == "mixed" else distribution
    if mode == "zero":
        values = [0.0] * dimensions
    elif mode == "ties":
        values = [float(rng.choice([-1, 0, 1]))] * dimensions
    elif mode == "clustered":
        center = rng.choice([-3.0, 0.0, 3.0])
        values = [rng.gauss(center, 0.1) for _ in range(dimensions)]
    else:
        values = [rng.uniform(-5, 5) for _ in range(dimensions)]
    return json.dumps([struct.unpack("f", struct.pack("f", x))[0] for x in values], separators=(",", ":"))


def check_rows(ann, exact, limit, atol, rtol, *, full_count=False):
    """ANN is an ordered subset of a FULL exact scan; SQL ties are unordered."""
    require(len(ann) <= limit, "ANN exceeds LIMIT", ann=ann, limit=limit)
    if full_count:
        require(len(ann) == min(limit, len(exact)),
                "Unfiltered exhaustive ANN underfilled LIMIT",
                expected=min(limit, len(exact)), actual=len(ann))
    reference = {row[0]: row for row in exact}
    require(len(reference) == len(exact), "Duplicate primary keys in oracle", exact=exact)
    seen = set()
    previous = None
    previous_exact = None
    for row in ann:
        pk, distance = row[0], row[-1]
        require(pk not in seen, "Duplicate ANN primary key", ann=ann)
        seen.add(pk)
        require(pk in reference, "ANN row invisible or fails predicate", row=row, exact=exact)
        expected = reference[pk]
        require(row[:-1] == expected[:-1], "ANN returned stale row/vector", row=row, expected=expected)
        try:
            distance, real = float(distance), float(expected[-1])
        except (TypeError, ValueError, OverflowError):
            raise Violation("Non-numeric distance", row=row, expected=expected) from None
        require(math.isfinite(distance) and math.isfinite(real), "Nonfinite distance", row=row, expected=expected)
        require(math.isclose(distance, real, abs_tol=atol, rel_tol=rtol),
                "Incorrect ANN distance", row=row, expected=expected)
        # Tolerances apply to values, not to ordering. Equal distances may permute.
        require(previous is None or previous <= distance, "ANN distances out of order", ann=ann)
        require(previous_exact is None or previous_exact <= real,
                "ANN not an ordered KNN subset", ann=ann, exact=exact)
        previous, previous_exact = distance, real


def check_python_scores(rows, query, column_offset, metric, atol, rtol):
    """Verify SQL's scalar result independently of either SQL access path."""
    try:
        values = json.loads(query)
        query32 = struct.unpack("<%df" % len(values), struct.pack("<%df" % len(values), *values))
        for row in rows:
            encoded = row[column_offset]
            data = bytes.fromhex(encoded.decode("ascii") if isinstance(encoded, bytes) else encoded)
            vector = [v[0] for v in struct.iter_unpack("<f", data)]
            require(len(vector) == len(query32) and len(vector) > 0,
                    "Python distance dimensions disagree", row=row)
            if metric == "EUCLIDEAN":
                expected = math.hypot(*(a - b for a, b in zip(vector, query32)))
            elif metric == "DOT":
                expected = -math.fsum(a * b for a, b in zip(vector, query32))
            else:
                raise ValueError("Unsupported independent metric")
            reported = float(row[-1])
            require(math.isfinite(expected) and math.isfinite(reported) and
                    math.isclose(reported, expected, abs_tol=atol, rel_tol=rtol),
                    "SQL score differs from independent Python calculation",
                    row=row, expected=expected, metric=metric)
    except (TypeError, ValueError, OverflowError, struct.error) as exc:
        raise Violation("Malformed independent distance input", error=str(exc)) from exc


def validate_exact(rows):
    seen, previous = set(), -math.inf
    for row in rows:
        require(row[0] not in seen, "Duplicate primary key in exact oracle", row=row)
        seen.add(row[0])
        try:
            distance = float(row[-1])
        except (TypeError, ValueError, OverflowError):
            raise Violation("Non-numeric exact distance", row=row) from None
        require(math.isfinite(distance) and distance >= previous,
                "Exact oracle is nonfinite or unsorted", row=row)
        previous = distance


def same_rows(before, after, ordered=True):
    # Strict distance equality also applies across repeated exact scans.
    return before == after if ordered else sorted(before, key=lambda r: r[0]) == sorted(after, key=lambda r: r[0])


def same_tied_ann(before, after, exact, limit, atol, rtol):
    """Compare SQL distance ranks without imposing an unspecified PK tie-break."""
    check_rows(before, exact, limit, atol, rtol)
    check_rows(after, exact, limit, atol, rtol)
    if len(before) != len(after):
        return False
    distances = {row[0]: row[-1] for row in exact}
    return all(distances[a[0]] == distances[b[0]] and a[-1] == b[-1]
               for a, b in zip(before, after))


def check_common_rows(before, after):
    """Allow a different candidate set, never a different value for a common PK."""
    old = {row[0]: row for row in before}
    new = {row[0]: row for row in after}
    require(len(old) == len(before) and len(new) == len(after), "Duplicate ANN key")
    for key in old.keys() & new.keys():
        require(old[key] == new[key], "Repeated ANN row values changed",
                before=old[key], after=new[key])


class Journal:
    def __init__(self, directory):
        self.directory = Path(directory)
        self.directory.mkdir(parents=True, exist_ok=False)
        self.file = (self.directory / "events.jsonl").open("w", encoding="utf-8")
        self.lock = threading.Lock()
        self.seq = 0
        self.coverage = Counter()

    def event(self, client, kind, **data):
        with self.lock:
            self.seq += 1
            entry = dict(seq=self.seq, time_ns=time.time_ns(), client=client, kind=kind, **data)
            self.file.write(dump(entry) + "\n")
            self.file.flush()
            if kind == "plan":
                for name in data.get("observed", []):
                    self.coverage["index:" + name] += 1
                if data.get("fallback"):
                    self.coverage["plan_fallbacks"] += 1
                if data.get("exempt"):
                    self.coverage["plan_exemptions"] += 1
            if kind == "python-distance":
                self.coverage["python_distance_rows"] += data["rows_checked"]
            if kind == "check-pass":
                self.coverage["validated_results"] += 1
                self.coverage["unfiltered_cardinality_checks"] += bool(data.get("full_count"))
                self.coverage["validated_rows"] += data["ann_count"]
                self.coverage["empty_ann_nonempty_oracle"] += bool(
                    data["k"] and data["exact_count"] and not data["ann_count"])
            return self.seq

    def failure(self, client, exc):
        # default=str also preserves driver-specific scalar types.
        with self.lock:
            path = self.directory / f"failure-{client}-{time.time_ns()}.json"
            path.write_text(dump(dict(client=client, error=repr(exc),
                evidence=getattr(exc, "evidence", {}), traceback=traceback.format_exc()),
                indent=2), encoding="utf-8")


class Session:
    def __init__(self, a, journal, name):
        import pymysql  # Optional until actually connecting; offline tests need no driver.
        self.a, self.journal, self.name = a, journal, name
        options = dict(host=a.host, port=a.port, user=a.user,
            password=getattr(journal, "password", os.environ.get(a.password_env, "")), database=a.database,
            unix_socket=a.socket, autocommit=True, connect_timeout=a.connect_timeout,
            read_timeout=a.query_timeout, write_timeout=a.query_timeout, charset="utf8mb4")
        if a.ssl_ca:
            options["ssl"] = dict(ca=a.ssl_ca, check_hostname=True)
            if a.ssl_cert:
                options["ssl"].update(cert=a.ssl_cert, key=a.ssl_key)
        self.conn = pymysql.connect(**options)
        try:
            self.execute("SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ")
            hypergraph = a.optimizer == "hypergraph"
            self.execute("SET SESSION optimizer_switch='hypergraph_optimizer=" +
                         ("on" if hypergraph else "off") + "'")
            actual = self.execute("SELECT FIND_IN_SET('hypergraph_optimizer=on',@@optimizer_switch)>0")[0][0]
            if bool(actual) != hypergraph:
                raise RuntimeError("Requested optimizer was not enabled: " + a.optimizer)
            self.execute(f"SET SESSION innodb_lock_wait_timeout={a.lock_timeout}")
            self.execute(f"SET SESSION vector_search_max_neighbors={a.max_neighbors}")
            journal.event(name, "connection", rows=self.execute("SELECT CONNECTION_ID()"),
                          optimizer=a.optimizer)
        except BaseException:
            self.close()
            raise

    def execute(self, sql, params=None):
        seq = self.journal.event(self.name, "sql-start", sql=sql, params=params)
        started = time.monotonic()
        try:
            with self.conn.cursor() as cur:
                cur.execute(sql, params)
                rows = list(cur.fetchall()) if cur.description else []
                affected = cur.rowcount
            command = sql.strip().upper()
            if command.startswith("START TRANSACTION") or command in ("COMMIT", "ROLLBACK"):
                self.own_writes = False
            elif command.startswith(("INSERT ", "UPDATE ", "DELETE ", "REPLACE ")):
                self.own_writes = True
            digest = hashlib.sha256(repr(rows).encode()).hexdigest()
            self.journal.event(self.name, "sql-end", start=seq, affected=affected,
                               count=len(rows), sha256=digest, elapsed_seconds=time.monotonic() - started)
            return rows
        except Exception as exc:
            self.journal.event(self.name, "sql-error", start=seq, error=repr(exc))
            raise

    def begin(self):
        self.execute("START TRANSACTION WITH CONSISTENT SNAPSHOT")

    def close(self):
        self.conn.close()  # Uncommitted work rolls back on disconnect.


@dataclasses.dataclass
class Query:
    ix: Index
    q: str
    k: int
    probes: int
    predicate: str = "1=1"
    params: tuple = ()
    path: str = "force"
    known_empty: bool = False


class Checker:
    def __init__(self, a, session):
        self.a, self.s = a, session

    def physical_rows(self, rows):
        if self.a.primary_key != "composite":
            return rows
        # Logical id uniqueness in the current database does not imply its
        # uniqueness in a view combining an old snapshot with own writes.
        return [((r[0], r[1]), *r[1:]) for r in rows]

    def sql(self, q, hint, limit=None, predicate=None, *, approximate=False):
        distance = f"{self.a.distance_function}({ident(q.ix.column)},@q,'{sql_metric(q.ix.metric)}')"
        # Return a lossless representation through drivers that do not yet
        # recognize the binary MYSQL_TYPE_VECTOR protocol type.
        vectors = ",".join(f"HEX({ident(c.name)})"
                           for c in self.a.column_specs)
        # Preserve exact oracle/point reads; only candidate searches opt into ANN.
        tail = (f" FETCH APPROXIMATE FIRST {limit} ROWS ONLY" if approximate else f" LIMIT {limit}")
        return (f"SELECT id,label,bucket,revision,{vectors},{distance} AS distance FROM {ident(self.a.table)} "
                f"{hint} WHERE {predicate or q.predicate} ORDER BY {distance}" +
                (tail if limit is not None else ""))

    def prepare(self, q):
        self.s.execute("SET @q=STRING_TO_VECTOR(%s)", (q.q,))
        self.s.execute(f"SET SESSION vector_search_probes={q.probes},"
                       f"vector_search_max_neighbors={self.a.max_neighbors}")
        if self.a.max_expansion_postings is not None:
            self.s.execute("SET SESSION vector_search_max_expansion_postings=" + str(self.a.max_expansion_postings))

    def plan(self, q, ann_sql, exact_sql):
        plan = self.s.execute("EXPLAIN FORMAT=TREE " + ann_sql, q.params)
        text = "\n".join(str(r[0]) for r in plan)
        lines = [line for line in text.splitlines() if re.search(self.a.plan_pattern, line, re.I)]
        candidates = indexes(self.a) if q.path == "auto" else [q.ix]
        observed = [ix.name for ix in candidates if any(
            re.search(rf"\b{re.escape(ix.name)}\b", line, re.I) for line in lines)]
        exempt = q.k == 0 or q.known_empty
        fallback = not observed and not exempt
        self.s.journal.event(self.s.name, "plan", query=dataclasses.asdict(q), plan=text,
                             observed=observed, fallback=fallback, exempt=exempt)
        if self.a.plan_check == "required":
            require(not fallback, "Forced ANN plan not confirmed", query=dataclasses.asdict(q), plan=text)
        plan = self.s.execute("EXPLAIN FORMAT=TREE " + exact_sql, q.params)
        text = "\n".join(str(r[0]) for r in plan)
        require(not any(ix.name.lower() in text.lower() for ix in indexes(self.a))
                and not re.search(self.a.plan_pattern, text, re.I),
                "KNN oracle unexpectedly uses vector index", plan=text)

    def exact(self, q, exact_sql):
        exact = self.physical_rows(self.s.execute(exact_sql, q.params))
        validate_exact(exact)
        if self.a.scalar_oracle == "python":
            offset = 4 + [c.name for c in self.a.column_specs].index(q.ix.column)
            check_python_scores(exact, q.q, offset, q.ix.metric, self.a.atol, self.a.rtol)
            self.s.journal.event(self.s.name, "python-distance", rows_checked=len(exact))
        if self.a.oracle == "dual":
            primary = self.physical_rows(self.s.execute(self.sql(q, "FORCE INDEX (PRIMARY)"), q.params))
            validate_exact(primary)
            require(len(primary) == len(exact), "Exact oracles disagree on cardinality",
                    primary=primary, ignored=exact)
            check_rows(exact, primary, len(primary), self.a.atol, self.a.rtol)
        return exact

    def run(self, q, repeats=True, *, complete=False):
        self.prepare(q)
        hint = f"FORCE INDEX ({ident(q.ix.name)})"
        if q.path == "auto":
            hint = ""
        elif q.path == "ignore":
            others = [ident(ix.name) for ix in indexes(self.a) if ix != q.ix]
            hint = "IGNORE INDEX (" + ",".join(others) + ")" if others else ""
        ann_sql = self.sql(q, hint, q.k, approximate=True)
        excluded = ",".join(ident(ix.name) for ix in indexes(self.a))
        exact_sql = self.sql(q, f"IGNORE INDEX ({excluded})")
        if self.a.plan_check != "off":
            self.plan(q, ann_sql, exact_sql)
        # No LIMIT: all visible rows are candidates, regardless of ANN recall.
        exact, ann = [], []
        try:
            exact = self.exact(q, exact_sql)
            ann = self.physical_rows(self.s.execute(ann_sql, q.params))
            if self.a.log_results:
                self.s.journal.event(self.s.name, "ann-result", query=dataclasses.asdict(q), rows=ann)
            full_count = (q.predicate == "1=1" and q.probes == self.a.lists
                          and q.k <= self.a.max_neighbors
                          and not getattr(self.s, "own_writes", False))
            check_rows(ann, exact, q.k, self.a.atol, self.a.rtol, full_count=full_count or complete)
            for offset in range(0, len(ann), self.a.point_batch):
                chunk = ann[offset:offset + self.a.point_batch]
                composite = self.a.primary_key == "composite"
                placeholders = ",".join(["(%s,%s)" if composite else "%s"] * len(chunk))
                key_sql = "(id,label)" if composite else "id"
                pk_sql = self.sql(q, "FORCE INDEX (PRIMARY)",
                                  predicate=f"({q.predicate}) AND {key_sql} IN ({placeholders})")
                keys = tuple(v for row in chunk for v in (row[0] if composite else (row[0],)))
                primary = self.physical_rows(self.s.execute(pk_sql, q.params + keys))
                validate_exact(primary)
                check_rows(chunk, primary, q.k, self.a.atol, self.a.rtol)
            if repeats:
                for _ in range(self.a.repeats - 1):
                    time.sleep(self.a.read_pause_ms / 1000)
                    again = self.physical_rows(self.s.execute(ann_sql, q.params))
                    if self.a.log_results:
                        self.s.journal.event(self.s.name, "ann-repeat", query=dataclasses.asdict(q), rows=again)
                    check_rows(again, exact, q.k, self.a.atol, self.a.rtol,
                               full_count=full_count or complete)
                    repeatable = (same_tied_ann(ann, again, exact, q.k, self.a.atol, self.a.rtol)
                                  if self.a.allow_tie_replacement else
                                  same_rows(ann, again, ordered=not self.a.allow_tie_reorder))
                    if self.a.ann_stability == "diagnostic":
                        check_common_rows(ann, again)
                        if ann != again:
                            self.s.journal.event(self.s.name, "ann-candidate-change",
                                                 query=dataclasses.asdict(q), before=ann, after=again)
                    else:
                        require(repeatable,
                                "ANN not repeatable in unchanged RR transaction",
                                before=ann, after=again)
                exact_again = self.exact(q, exact_sql)
                require(same_rows(exact, exact_again, ordered=False), "KNN snapshot changed",
                        before=exact, after=exact_again)
        except Violation as exc:
            exc.evidence.update(query=dataclasses.asdict(q), ann_sql=ann_sql,
                                exact_sql=exact_sql, ann=ann, exact=exact)
            raise
        self.s.journal.event(self.s.name, "check-pass", index=q.ix.name,
                             ann_count=len(ann), exact_count=len(exact), k=q.k, full_count=full_count)
        if complete:
            self.s.journal.event(self.s.name, "filtered-completeness", query=dataclasses.asdict(q),
                                 exact_count=len(exact), ann_count=len(ann))
        if q.k and exact and not ann:
            self.empty_witness(q, exact)
        return ann, exact

    def empty_witness(self, q, exact):
        seen = getattr(self.s, "empty_witnesses", 0)
        if seen >= self.a.empty_witnesses:
            return
        self.s.empty_witnesses = seen + 1
        settings = self.s.execute("SELECT @@vector_search_probes,@@vector_search_max_neighbors,"
                                  "@@vector_search_max_expansion_postings")
        plain = dataclasses.replace(q, predicate="1=1", params=(), path="force", known_empty=False)
        ann_sql = self.sql(plain, f"FORCE INDEX ({ident(q.ix.name)})", q.k, approximate=True)
        excluded = ",".join(ident(ix.name) for ix in indexes(self.a))
        exact_sql = self.sql(plain, f"IGNORE INDEX ({excluded})")
        if self.a.plan_check != "off":
            self.plan(plain, ann_sql, exact_sql)
        candidates = self.physical_rows(self.s.execute(ann_sql))
        truth = self.exact(plain, exact_sql)
        check_rows(candidates, truth, q.k, self.a.atol, self.a.rtol,
                   full_count=(q.probes == self.a.lists and q.k <= self.a.max_neighbors
                               and not getattr(self.s, "own_writes", False)))
        eligible = {r[0] for r in exact}
        self.s.journal.event(self.s.name, "empty-ann-witness", query=dataclasses.asdict(q),
                             settings=settings, exact_count=len(exact),
                             exact_pk_sample=[r[0] for r in exact[:16]],
                             unfiltered_count=len(candidates),
                             unfiltered_pk_sample=[r[0] for r in candidates[:16]],
                             matching_unfiltered_count=sum(r[0] in eligible for r in candidates),
                             interpretation="diagnostic only: WHERE removal changes capacity/tie selection")


def label_value(a, rng):
    n = rng.randrange(8)
    if a.label_length != 64:
        return str(n) + "z" * (n * (a.label_length - 1) // 7)
    return str(n) + "z" * (n * 8) if a.primary_key == "composite" else f"tag-{n}"


def row_values(a, rng, pk):
    return (pk, label_value(a, rng), rng.randrange(8), rng.getrandbits(52),
            *(vector(rng, c.dimensions, a.distribution) for c in a.column_specs))


def insert_sql(a, replace=False):
    cols = ",".join(ident(c.name) for c in a.column_specs)
    vals = ",".join(["STRING_TO_VECTOR(%s)"] * len(a.column_specs))
    return (f"{'REPLACE' if replace else 'INSERT'} INTO {ident(a.table)} "
            f"(id,label,bucket,revision,{cols}) VALUES (%s,%s,%s,%s,{vals})")


class Workload:
    def __init__(self, a, journal):
        self.a, self.journal = a, journal
        self.stop = threading.Event()
        self.counter_lock = threading.Lock()
        self.next_id = a.records + 1
        self.stats = Counter(transactions=0, checks=0, conflicts=0, failures=0)
        self.interrupted = False

    def count(self, key):
        with self.counter_lock:
            self.stats[key] += 1

    def allocate(self):
        with self.counter_lock:
            pk = self.next_id
            self.next_id += 1
            return pk

    def target(self, rng):
        # Hot original keys and later inserted keys; gaps are intentional.
        with self.counter_lock:
            upper = self.next_id - 1
        return rng.randint(1, min(upper, self.a.hot_rows) if rng.random() < self.a.hot_probability else upper)

    def query(self, rng, ix=None):
        a = self.a
        shape = rng.choice(a.queries)
        predicate, params = "1=1", ()
        if shape == "bucket":
            predicate, params = "bucket=%s", (rng.randrange(8),)
        elif shape == "range":
            low = self.target(rng)
            predicate, params = "id BETWEEN %s AND %s", (low, low + rng.randint(0, a.records))
        elif shape == "empty":
            predicate, params = "id<%s", (0,)
        elif shape == "label":
            predicate, params = "label=%s", (label_value(a, rng),)
        ix = ix or rng.choice(indexes(a))
        return Query(ix, vector(rng, dimensions(a, ix), a.distribution),
                     rng.choice(a.limits), rng.choice(a.probes), predicate, params,
                     rng.choice(a.access_paths), shape == "empty")

    def dml(self, s, rng, operation=None, target=None):
        a = self.a
        if self.stop.is_set():
            raise StopRequested()
        op = operation or rng.choices(a.dml, weights=[a.dml_weights[x] for x in a.dml], k=1)[0]
        pk = target if target is not None else self.target(rng)
        if op == "insert":
            s.execute(insert_sql(a), row_values(a, rng, target if target is not None else self.allocate()))
        elif op == "replace":
            s.execute(insert_sql(a, replace=True), row_values(a, rng, pk))
        elif op == "delete":
            s.execute(f"DELETE FROM {ident(a.table)} WHERE id=%s", (pk,))
        elif op == "payload":
            s.execute(f"UPDATE {ident(a.table)} SET label=%s,bucket=%s,revision=%s WHERE id=%s",
                      (label_value(a, rng), rng.randrange(8), rng.getrandbits(52), pk))
        elif op in ("update", "update_all"):
            chosen = a.column_specs if op == "update_all" else rng.sample(a.column_specs, rng.randint(1, len(a.column_specs)))
            assignment = ",".join(f"{ident(c.name)}=STRING_TO_VECTOR(%s)" for c in chosen)
            s.execute(f"UPDATE {ident(a.table)} SET {assignment},revision=%s WHERE id=%s",
                      tuple(vector(rng, c.dimensions, a.distribution) for c in chosen) + (rng.getrandbits(52), pk))
        elif op == "pk_update":
            s.execute(f"UPDATE {ident(a.table)} SET id=%s,revision=%s WHERE id=%s",
                      (self.allocate(), rng.getrandbits(52), pk))
        elif op == "upsert":
            names = ["label", "bucket", "revision"] + [c.name for c in a.column_specs]
            sql = insert_sql(a) + " ON DUPLICATE KEY UPDATE " + ",".join(
                f"{ident(n)}=VALUES({ident(n)})" for n in names)
            s.execute(sql, row_values(a, rng, pk))
        self.count("dml:" + op)

    def coordinated(self):
        """Isolate each mutation and check all indexes across rollback and commit."""
        a = self.a
        reader = Session(a, self.journal, "mvcc-reader")
        writer = None
        try:
            writer = Session(a, self.journal, "mvcc-writer")
            rng = random.Random(a.seed ^ 0xC0FFEE)
            checker = Checker(a, reader)
            for op in a.dml:
                if self.stop.is_set():
                    raise StopRequested()
                reader.begin()
                baselines = []
                visible_count = (int(reader.execute(
                    f"SELECT COUNT(*) FROM {ident(a.table)} FORCE INDEX (PRIMARY)")[0][0])
                    if a.exhaustive_mvcc else None)
                for ix in indexes(a):
                    q = Query(ix, vector(rng, dimensions(a, ix), a.distribution),
                              visible_count + 1 if visible_count is not None else max(1, max(a.limits)),
                              a.lists if a.exhaustive_mvcc else max(a.probes))
                    baselines.append((q, *checker.run(q)))
                ids = [row[0] for _, ann, _ in baselines for row in ann]
                visible = [row[0] for _, _, exact in baselines for row in exact]
                if a.primary_key == "composite":
                    ids, visible = [key[0] for key in ids], [key[0] for key in visible]
                target = self.allocate() if op == "insert" or not visible else (ids or visible)[0]

                def recheck(stage):
                    for q, before, exact in baselines:
                        after, now = checker.run(q)
                        repeatable = (same_tied_ann(before, after, exact, q.k, a.atol, a.rtol)
                                      if a.allow_tie_replacement else
                                      same_rows(before, after, ordered=not a.allow_tie_reorder))
                        if a.ann_stability == "diagnostic":
                            check_common_rows(before, after)
                            if before != after:
                                reader.journal.event(reader.name, "ann-candidate-change",
                                                     stage=stage, operation=op,
                                                     query=dataclasses.asdict(q), before=before, after=after)
                        require((repeatable or a.ann_stability == "diagnostic")
                                and same_rows(exact, now, ordered=False),
                                "Foreign DML changed old snapshot", stage=stage, operation=op,
                                query=dataclasses.asdict(q), before=before, after=after,
                                exact_before=exact, exact_after=now)

                # Restore RNG state so rolled-back and committed changes use the same
                # values. Allocated PK destinations may differ, intentionally leaving gaps.
                state = rng.getstate()
                for ending in ("ROLLBACK", "COMMIT"):
                    rng.setstate(state)
                    writer.begin()
                    self.dml(writer, rng, op, target)
                    recheck("uncommitted")
                    writer.execute(ending)
                    recheck(ending.lower())
                if a.exhaustive_mvcc:
                    # Combine committed foreign changes with own current reads;
                    # neither isolated DML nor read-only snapshots cover this.
                    for followup in ("payload", "pk_update", "delete"):
                        if followup not in a.dml:
                            continue
                        reader.execute("SAVEPOINT own_current")
                        if followup == "delete":
                            reader.execute(f"DELETE FROM {ident(a.table)} WHERE id=%s", (target,))
                        else:
                            assignment, params = ("revision=revision+1", (target,))
                            if followup == "pk_update":
                                assignment, params = ("id=%s", (self.allocate(), target))
                            reader.execute(f"UPDATE {ident(a.table)} SET {assignment} WHERE id=%s", params)
                        affected = int(reader.execute("SELECT ROW_COUNT()")[0][0])
                        if affected:
                            self.count("current_read_rows:" + followup)
                        for q, _, _ in baselines:
                            checker.run(q)
                        reader.execute("ROLLBACK TO SAVEPOINT own_current")
                        recheck("own-current-rollback:" + followup)
                        self.count("current_read_checks:" + followup)
                reader.execute("ROLLBACK")
                reader.begin()
                for q, _, _ in baselines:
                    checker.run(q)
                reader.execute("ROLLBACK")
                self.count("mvcc:" + op)
                if a.exhaustive_mvcc:
                    self.count("exhaustive_mvcc_rounds")
        finally:
            reader.close()
            if writer:
                writer.close()

    def filtered_completeness(self):
        if not self.a.filtered_completeness:
            return
        a = self.a
        s = Session(a, self.journal, "filtered-completeness")
        try:
            s.begin()
            rows = s.execute(f"SELECT id,label,bucket FROM {ident(a.table)} FORCE INDEX(PRIMARY) ORDER BY id")
            require(len(rows) == a.records, "Fresh-table cardinality changed", count=len(rows))
            rng = random.Random(a.seed ^ 0xF117)
            capacity_args = argparse.Namespace(**vars(a))
            capacity_args.max_neighbors = max(a.max_neighbors, len(rows) + 1)
            checker = Checker(capacity_args, s)
            for ix in indexes(a):
                pk, label, bucket = rng.choice(rows)
                for predicate, params in (("bucket=%s", (bucket,)), ("label=%s", (label,)),
                                           ("id BETWEEN %s AND %s", (pk, pk + 3))):
                    # The explicit candidate cap covers every fresh posting.
                    # This runs before any DML, so no historical versions add candidates.
                    q = Query(ix, vector(rng, dimensions(a, ix), a.distribution),
                              len(rows) + 1, a.lists, predicate, params)
                    checker.run(q, repeats=False, complete=True)
                    self.count("filtered_completeness_checks")
            s.execute("ROLLBACK")
        finally:
            s.close()

    def own_write_checks(self, checker, rng):
        chosen = indexes(self.a)
        if self.a.own_write_checks == "sample":
            chosen = [rng.choice(chosen)]
        for ix in chosen:
            if self.stop.is_set():
                raise StopRequested()
            checker.run(self.query(rng, ix))
            self.count("checks")

    def histories(self):
        """Randomize values and keys, but preserve the MVCC interleavings from MTR."""
        a = self.a
        if not a.history_rounds:
            return
        reader = Session(a, self.journal, "history-reader")
        writer = None
        rng = random.Random(a.seed ^ 0xABA)
        try:
            writer = Session(a, self.journal, "history-writer")
            checker = Checker(a, reader)
            table = ident(a.table)
            for round_no in range(a.history_rounds):
                if self.stop.is_set():
                    raise StopRequested()
                reader.begin()
                fields = ",".join(f"HEX({ident(c.name)})" for c in a.column_specs)
                originals = reader.execute(f"SELECT id,label,bucket,revision,{fields} FROM {table} "
                                           "FORCE INDEX(PRIMARY) ORDER BY id,label")
                require(bool(originals), "History schedule needs an existing row")
                original = rng.choice(originals)
                pk, label = original[:2]
                vectors = [json.dumps(list(struct.unpack("<%df" % c.dimensions, bytes.fromhex(value))))
                           for c, value in zip(a.column_specs, original[4:])]
                moved = [json.dumps([32.0 - x for x in json.loads(v)]) for v in vectors]
                queries = [Query(ix, vector(rng, dimensions(a, ix), a.distribution),
                                 len(originals) + 16, a.lists) for ix in indexes(a)]
                baselines = [checker.run(q, repeats=False)[1] for q in queries]

                def check(stage, unchanged=True):
                    self.journal.event(reader.name, "history-stage", round=round_no, stage=stage,
                                       pk=pk, label=label, note="vector moves do not prove centroid reassignment")
                    for q, before in zip(queries, baselines):
                        _, exact = checker.run(q, repeats=False)
                        if unchanged:
                            require(same_rows(before, exact, ordered=False),
                                    "History changed pinned snapshot", stage=stage, before=before, after=exact)
                    self.count("history_checks:" + stage)

                assignment = ",".join(f"{ident(c.name)}=STRING_TO_VECTOR(%s)" for c in a.column_specs)
                update = f"UPDATE {table} SET {assignment},revision=revision+1 WHERE id=%s AND label=%s"
                moves = [("move-B", moved)]
                if round_no % 2:
                    moves.append(("return-A", vectors))
                for stage, values in moves:
                    writer.begin()
                    writer.execute(update, tuple(values) + (pk, label))
                    require(writer.execute("SELECT ROW_COUNT()")[0][0] == 1, "History missed its target")
                    check(stage + "-dirty")
                    writer.execute("COMMIT")
                    check(stage + "-committed")
                # Reuse the exact physical key/vector while the old view pins history.
                # Alternate savepoint/full rollback; check before and after each boundary.
                writer.begin()
                writer.execute("SAVEPOINT history_reuse")
                writer.execute(f"DELETE FROM {table} WHERE id=%s AND label=%s", (pk, label))
                writer.execute(insert_sql(a), tuple(original[:3]) + (rng.getrandbits(52),) + tuple(values))
                check("reuse-dirty")
                if round_no % 2 == 0:
                    writer.execute("ROLLBACK TO SAVEPOINT history_reuse")
                    check("reuse-savepoint-rollback")
                    writer.execute("COMMIT")
                else:
                    writer.execute("ROLLBACK")
                check("reuse-rollback")
                # InnoDB retains record locks after ROLLBACK TO SAVEPOINT.
                # Finish all foreign writes BEFORE this reader takes any locks.
                for own in ("pk_update", "delete"):
                    reader.execute("SAVEPOINT history_own")
                    if own == "pk_update":
                        reader.execute(f"UPDATE {table} SET id=%s WHERE id=%s AND label=%s",
                                       (self.allocate(), pk, label))
                    else:
                        reader.execute(f"DELETE FROM {table} WHERE id=%s AND label=%s", (pk, label))
                    require(reader.execute("SELECT ROW_COUNT()")[0][0] == 1,
                            "Own current read missed history target", operation=own)
                    check(stage + "-own-" + own, unchanged=False)
                    reader.execute("ROLLBACK TO SAVEPOINT history_own")
                    reader.execute("RELEASE SAVEPOINT history_own")
                    check(stage + "-rollback-" + own)
                reader.execute("ROLLBACK")
                reader.begin()
                for q in queries:
                    checker.run(q, repeats=False)
                reader.execute("ROLLBACK")
                self.count("history_rounds")
        finally:
            reader.close()
            if writer:
                writer.close()

    def lifecycle(self):
        """Sequential DDL boundaries on the owned table; no concurrent workers yet."""
        if not self.a.lifecycle_rounds:
            return
        a = self.a
        s = Session(a, self.journal, "lifecycle")
        rng = random.Random(a.seed ^ 0xDD1)
        table = ident(a.table)
        checker = Checker(a, s)
        try:
            n = int(s.execute(f"SELECT COUNT(*) FROM {table} FORCE INDEX(PRIMARY)")[0][0])
            queries = [Query(ix, vector(rng, dimensions(a, ix), a.distribution), n + 1, a.lists)
                       for ix in indexes(a)]
            baseline = [checker.run(q, repeats=False)[1] for q in queries]

            def check(stage):
                self.journal.event(s.name, "lifecycle-stage", stage=stage)
                for q, before in zip(queries, baseline):
                    _, after = checker.run(q, repeats=False)
                    require(same_rows(before, after, ordered=False), "DDL changed base rows", stage=stage)
                self.count("lifecycle_checks:" + stage)

            for _ in range(a.lifecycle_rounds):
                if self.stop.is_set():
                    raise StopRequested()
                s.execute(f"ALTER TABLE {table} ADD COLUMN vf_lifecycle_extra INT DEFAULT 7, ALGORITHM=INSTANT")
                check("instant-add")
                s.execute(f"ALTER TABLE {table} DROP COLUMN vf_lifecycle_extra, ALGORITHM=INSTANT")
                check("instant-drop")
                ix = rng.choice(indexes(a))
                s.execute(f"ALTER TABLE {table} DROP INDEX {ident(ix.name)}")
                s.execute(f"CREATE VECTOR INDEX {ident(ix.name)} ON {table}({ident(ix.column)}) "
                          f"USING {ix.implementation}(distance={sql_metric(ix.metric)},lists={a.lists},encoding={ix.encoding})")
                check("rebuild")
                self.count("lifecycle_rounds")
        finally:
            s.close()

    def worker(self, number, barrier):
        a, s = self.a, None
        name = f"client-{number}"
        rng = random.Random(a.seed + 1000003 * (number + 1))
        try:
            s = Session(a, self.journal, name)
            checker = Checker(a, s)
            barrier.wait(timeout=a.connect_timeout * 2 + 10)
            deadline = time.monotonic() + a.seconds if a.seconds else math.inf
            tx = 0
            conflicts = 0
            while not self.stop.is_set() and tx < a.transactions and time.monotonic() < deadline:
                tx += 1
                duplicate_can_retry = False
                try:
                    s.begin()
                    for _ in range(rng.randint(1, a.steps)):
                        if self.stop.is_set():
                            break
                        if number < a.readers or not a.dml or rng.random() < a.read_ratio:
                            checker.run(self.query(rng))
                            self.count("checks")
                        else:
                            savepoint = rng.random() < a.savepoint_rate
                            if savepoint:
                                s.execute("SAVEPOINT fuzz_sp")
                            op = rng.choices(a.dml, weights=[a.dml_weights[x] for x in a.dml], k=1)[0]
                            duplicate_can_retry = op in ("insert", "pk_update")
                            self.dml(s, rng, op)
                            duplicate_can_retry = False
                            self.own_write_checks(checker, rng)
                            if savepoint:
                                s.execute("ROLLBACK TO SAVEPOINT fuzz_sp")
                                self.own_write_checks(checker, rng)
                                s.execute("RELEASE SAVEPOINT fuzz_sp")
                    if self.stop.is_set():
                        s.execute("ROLLBACK")
                        break
                    ending = "ROLLBACK" if rng.random() < a.rollback_rate else "COMMIT"
                    s.execute(ending)
                    self.count(ending.lower())
                    self.count("transactions")
                    conflicts = 0
                except Exception as exc:
                    # INSERT/PK-move allocation can race with REPLACE/UPSERT of that
                    # key. Only those statement-local duplicate errors are retryable.
                    code = exc.args[0] if getattr(exc, "args", ()) else None
                    retryable = code in (1205, 1213) or (code == 1062 and duplicate_can_retry)
                    if not isinstance(exc, Violation) and retryable:
                        s.execute("ROLLBACK")
                        self.count("conflicts")
                        if conflicts >= a.retries:
                            raise
                        conflicts += 1
                        tx -= 1
                        self.stop.wait(rng.uniform(0.001, 0.02))
                    else:
                        raise
        except StopRequested:
            pass
        except Exception as exc:
            barrier.abort()
            self.journal.failure(name, exc)
            self.count("failures")
            self.stop.set()
        finally:
            if s:
                s.close()


def parser():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    p.add_argument("--optimizer", choices=("hypergraph", "traditional"), default="hypergraph",
                   help="Optimizer selected and verified on every connection")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=3306)
    p.add_argument("--socket")
    p.add_argument("--user", default="root")
    p.add_argument("--password-env", default="MYSQL_PWD", help="Environment variable containing password")
    p.add_argument("--ask-password", action="store_true")
    p.add_argument("--ssl-ca")
    p.add_argument("--ssl-cert")
    p.add_argument("--ssl-key")
    p.add_argument("--mode", choices=["all", "init", "run"], default="all", help="run reuses a verified v2 table")
    p.add_argument("--database", help="Existing scratch database; tool creates only a fresh table")
    p.add_argument("--table", default="vf_" + dt.datetime.now(dt.timezone.utc).strftime("%Y%m%d_%H%M%S_%f"))
    p.add_argument("--records", type=int, default=2048)
    p.add_argument("--dimensions", type=int, default=3)
    p.add_argument("--columns", type=int, default=2)
    p.add_argument("--column", action="append", default=[], metavar="NAME:DIM:METRICS:ENCODINGS",
                   help="Repeat for heterogeneous columns, e.g. image:8:EUCLIDEAN,DOT:flat,sq8")
    p.add_argument("--implementations", default="IVF_AUX_TABLE")
    p.add_argument("--primary-key", choices=("bigint", "composite"), default="bigint",
                   help="Use (id,label) as physical PK, retaining a unique logical id")
    p.add_argument("--label-length", type=int, default=64,
                   help="Label column length (64..600); nondefault generates keys up to this length")
    p.add_argument("--encodings", default="sq8", help="IVF_AUX_TABLE currently supports SQ8 only; IVF_AUX_TABLE supports SQ8")
    p.add_argument("--metrics", default="EUCLIDEAN", help="IVF_AUX_TABLE supports EUCLIDEAN, COSINE and DOT")
    p.add_argument("--lists", type=int, default=8)
    p.add_argument("--probes", default="1,4,8")
    p.add_argument("--limits", default="1,10,50")
    p.add_argument("--max-neighbors", type=int, default=500,
                   help="Hard candidate cap (1..4294967295), independent of LIMIT")
    p.add_argument("--max-expansion-postings", type=int, help="Posting work allowed after the initial group; zero disables expansion")
    p.add_argument("--clients", type=int, default=4)
    p.add_argument("--readers", type=int, default=0, help="Dedicated reader clients; others mix reads/writes")
    p.add_argument("--transactions", type=int, default=100, help="Maximum transactions per client")
    p.add_argument("--seconds", type=float, default=0, help="Optional per-client time cap, checked between transactions")
    p.add_argument("--steps", type=int, default=4)
    p.add_argument("--read-ratio", type=float, default=0.6)
    p.add_argument("--dml", default="insert,update,update_all,delete,replace,payload,upsert,pk_update", help="Comma list or 'none'")
    p.add_argument("--dml-weights", default="", help="Optional OP:WEIGHT overrides, e.g. update:5,delete:2")
    p.add_argument("--hot-rows", type=int, default=32)
    p.add_argument("--hot-probability", type=float, default=0.7)
    p.add_argument("--own-write-checks", choices=["all", "sample"], default="all")
    p.add_argument("--queries", default="plain", help="plain,bucket,range,label,empty; filters may require server support")
    p.add_argument("--access-paths", default="force", help="Subset of force,ignore,auto")
    p.add_argument("--empty-witnesses", type=int, default=3,
                   help="Maximum paired unfiltered diagnostics per connection; 0 disables")
    p.add_argument("--filtered-completeness", action="store_true",
                   help="Fresh-table all-list filtered cardinality checks before any DML")
    p.add_argument("--history-rounds", type=int, default=0,
                   help="Coordinated A-B-A, own PK/delete and key-reuse schedules before random workers")
    p.add_argument("--lifecycle-rounds", type=int, default=0,
                   help="Opt-in instant add/drop and vector-index rebuild checks on the owned table")
    p.add_argument("--scalar-oracle", choices=["python", "sql"], default="python",
                   help="Verify SQL scores independently from stored float32 vectors; sql alone cannot detect shared scalar bugs")
    p.add_argument("--oracle", choices=["dual", "ignore"], default="dual")
    p.add_argument("--point-batch", type=int, default=256)
    p.add_argument("--rollback-rate", type=float, default=0.2)
    p.add_argument("--savepoint-rate", type=float, default=0.2)
    p.add_argument("--repeats", type=int, default=3)
    p.add_argument("--allow-tie-reorder", action="store_true", help="Relax repeated ID order only; values remain exactly equal")
    p.add_argument("--ann-stability", choices=("strict", "diagnostic"), default="strict",
                   help="Log candidate changes without relaxing row/score validity or exact snapshot checks")
    p.add_argument("--allow-tie-replacement", action="store_true",
                   help="Allow different ANN keys at identical exact-oracle distances; preserve cardinality, row validity and exact repeated scores")
    p.add_argument("--read-pause-ms", type=float, default=5)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--distribution", choices=["uniform", "clustered", "ties", "zero", "mixed"], default="mixed")
    p.add_argument("--distance-function", choices=["DISTANCE", "VECTOR_DISTANCE"], default="VECTOR_DISTANCE")
    p.add_argument("--atol", type=float, default=1e-6)
    p.add_argument("--rtol", type=float, default=1e-5)
    p.add_argument("--plan-pattern", default=r"Index distance scan", help="Regex identifying ANN in EXPLAIN TREE")
    p.add_argument("--skip-plan-check", action="store_true", help="Weakens coverage: FORCE INDEX alone may fall back")
    p.add_argument("--plan-check", choices=["required", "record", "off"], default="required")
    p.add_argument("--skip-coordinated", action="store_true")
    p.add_argument("--exhaustive-mvcc", action="store_true",
                   help="Check the complete visible row set via each ANN index across coordinated rollback/commit")
    p.add_argument("--connect-timeout", type=int, default=10)
    p.add_argument("--query-timeout", type=int, default=60)
    p.add_argument("--lock-timeout", type=int, default=5)
    p.add_argument("--retries", type=int, default=3, help="Retry whole transaction after lock conflict; fail on exhaustion")
    p.add_argument("--batch-size", type=int, default=256, help="Initial-load commit batch size")
    p.add_argument("--progress-seconds", type=float, default=10)
    p.add_argument("--log-results", action="store_true", help="Log successful ANN rows, including binary vectors")
    p.add_argument("--log-dir", default="vector-fuzz-" + dt.datetime.now(dt.timezone.utc).strftime("%Y%m%d_%H%M%S_%f"))
    p.add_argument("--dry-run", action="store_true", help="Print schema and example queries; no connection or driver needed")
    return p


def arguments(argv=None):
    p = parser()
    a = p.parse_args(argv)
    try:
        if a.max_expansion_postings is not None and not 0 <= a.max_expansion_postings <= 18446744073709551615:
            raise ValueError("max-expansion-postings must fit uint64")
        if not 1 <= a.max_neighbors <= 4294967295:
            raise ValueError("--max-neighbors must be 1..4294967295")
        if a.empty_witnesses < 0 or a.history_rounds < 0 or a.lifecycle_rounds < 0:
            raise ValueError("empty-witnesses and history-rounds must be nonnegative")
        if not 64 <= a.label_length <= 600:
            raise ValueError("label-length must be 64..600")
        if a.filtered_completeness and (a.mode != "all" or a.records < 1 or a.plan_check != "required" or a.skip_plan_check):
            raise ValueError("filtered-completeness requires mode all, positive records and required plans")
        a.implementations = csv_values(a.implementations.upper(), {"IVF_AUX_TABLE"})
        a.encodings = csv_values(a.encodings.lower(), {"flat", "sq8"})
        a.metrics = csv_values(a.metrics.upper(), {"EUCLIDEAN", "DOT"})
        a.probes = csv_values(a.probes, cast=int)
        a.limits = csv_values(a.limits, cast=int)
        a.queries = csv_values(a.queries, {"plain", "bucket", "range", "label", "empty"})
        a.access_paths = csv_values(a.access_paths, {"force", "ignore", "auto"})
        a.dml = [] if a.dml == "none" else csv_values(a.dml, {"insert", "update", "update_all", "delete", "replace", "payload", "upsert", "pk_update"})
        if a.history_rounds and (a.mode == "init" or not {"update_all", "delete", "insert", "pk_update"}.issubset(a.dml)):
            raise ValueError("history-rounds requires a running workload with update_all,delete,insert,pk_update enabled")
        if a.lifecycle_rounds and (a.mode == "init" or not a.dml):
            raise ValueError("lifecycle-rounds requires a running write workload")
        a.dml_weights = {op: 1.0 for op in a.dml} | parse_weights(a.dml_weights, a.dml)
        if a.skip_plan_check:
            a.plan_check = "off"
        a.column_specs = []
        for spec in a.column:
            name, dim, metrics, encodings = spec.split(":")
            ident(name)
            if int(dim) <= 0:
                raise ValueError("column dimensions must be positive")
            a.column_specs.append(Column(name, int(dim), tuple(csv_values(metrics.upper(), {"EUCLIDEAN", "DOT"})),
                                         tuple(csv_values(encodings.lower(), {"flat", "sq8"}))))
        if not a.column_specs:
            a.column_specs = [Column(f"v{i}", a.dimensions, tuple(a.metrics), tuple(a.encodings)) for i in range(a.columns)]
        names = [c.name.lower() for c in a.column_specs]
        if len(set(names)) != len(names) or set(names) & {"id", "label", "bucket", "revision", "distance"}:
            raise ValueError("Column names must be unique and not reserved metadata names")
        if a.lifecycle_rounds and "vf_lifecycle_extra" in names:
            raise ValueError("vf_lifecycle_extra is reserved by --lifecycle-rounds")
        for key in ("records", "dimensions", "columns", "lists", "clients", "transactions", "steps",
                    "connect_timeout", "query_timeout", "lock_timeout", "hot_rows", "batch_size", "point_batch"):
            if getattr(a, key) <= 0:
                raise ValueError(f"--{key.replace('_', '-')} must be positive")
        if a.records < a.lists:
            raise ValueError("--records must be >= --lists for index training")
        if a.repeats < 2:
            raise ValueError("--repeats must be >= 2")
        if any(x < 1 or x > a.lists for x in a.probes) or any(x < 0 for x in a.limits):
            raise ValueError("probes must be 1..lists; limits must be nonnegative")
        for key in ("read_ratio", "rollback_rate", "savepoint_rate", "hot_probability"):
            if not 0 <= getattr(a, key) <= 1:
                raise ValueError(f"{key} must be 0..1")
        for key in ("seconds", "read_pause_ms", "atol", "rtol", "progress_seconds"):
            if not math.isfinite(getattr(a, key)) or getattr(a, key) < 0:
                raise ValueError(f"{key} must be finite and nonnegative")
        if not 0 <= a.readers <= a.clients or a.retries < 0:
            raise ValueError("readers must be 0..clients; retries must be nonnegative")
        if not 1 <= a.port <= 65535:
            raise ValueError("port must be 1..65535")
        if bool(a.ssl_cert) != bool(a.ssl_key) or (a.ssl_cert and not a.ssl_ca):
            raise ValueError("ssl-cert and ssl-key require each other and ssl-ca")
        ident(a.table)
        if a.database:
            ident(a.database)
        if not a.database and not a.dry_run:
            raise ValueError("--database is required (existing scratch database)")
        re.compile(a.plan_pattern)
    except (ValueError, re.error) as exc:
        p.error(str(exc))
    return a


def parse_weights(text, enabled):
    result = {}
    for item in text.split(",") if text else []:
        op, weight = item.split(":")
        value = float(weight)
        if op not in enabled or op in result or not math.isfinite(value) or value <= 0:
            raise ValueError("Weights must be positive, finite, unique and refer to enabled DMLs")
        result[op] = value
    return result


def verify_table(a, session):
    ddl = session.execute(f"SHOW CREATE TABLE {ident(a.table)}")[0][1]
    require(marker(a) in ddl, "Table does not have this configuration's v2 ownership marker", ddl=ddl)
    require(re.search(r"ENGINE\s*=\s*InnoDB\b", ddl, re.I), "Expected InnoDB table", ddl=ddl)
    key = r"`id`\s*,\s*`label`" if a.primary_key == "composite" else r"`id`"
    require(re.search(rf"PRIMARY\s+KEY\s*\(\s*{key}\s*\)", ddl, re.I), "Unexpected primary key", ddl=ddl)
    if a.primary_key == "composite":
        require(re.search(r"UNIQUE\s+KEY\s+`logical_id`\s*\(\s*`id`\s*\)", ddl, re.I),
                "Missing unique logical id", ddl=ddl)
    columns = session.execute(f"SHOW COLUMNS FROM {ident(a.table)}")
    expected = [("id", "bigint"), ("label", f"varchar({a.label_length})"), ("bucket", "int"), ("revision", "bigint")]
    expected += [(c.name, f"vector({c.dimensions})") for c in a.column_specs]
    actual = []
    for row in columns:
        typ = re.sub(r"\b(bigint|int)\(\d+\)", r"\1", str(row[1]).lower())
        actual.append((row[0], typ))
        require(row[2] == "NO" and not row[5], "Unexpected nullable/generated column", column=row)
    require(actual == expected, "Actual column definitions differ from configuration", expected=expected, actual=actual)
    definitions = re.findall(r"VECTOR\s+INDEX\s+`([^`]+)`\s*\(\s*`([^`]+)`\s*\)\s*USING\s+(IVF_AUX_TABLE)\s*\(([^)]*)\)", ddl, re.I)
    require(len(definitions) == len(indexes(a)), "Unexpected vector index count", ddl=ddl)
    observed = {}
    for name, column, impl, options in definitions:
        values = dict((k.lower(), v.lower()) for k, v in re.findall(r"(\w+)\s*=\s*(\w+)", options))
        observed[name] = (column, impl.upper(), values)
    for ix in indexes(a):
        expected_ix = (ix.column, ix.implementation, dict(distance=sql_metric(ix.metric).lower(), lists=str(a.lists), encoding=ix.encoding))
        require(observed.get(ix.name) == expected_ix, "Actual vector index differs from configuration",
                index=ix.name, expected=expected_ix, actual=observed.get(ix.name))
    return ddl


def main(argv=None):
    a = arguments(argv)
    if a.dry_run:
        for sql in [*schema(a), *index_ddl(a)]:
            print(sql + ";")
        checker = Checker(a, None)
        q = Query(indexes(a)[0], "[]", a.limits[0], a.probes[0])
        print("-- Load rows before CREATE VECTOR INDEX in a real run.")
        print(checker.sql(q, f"FORCE INDEX ({ident(q.ix.name)})", q.k, approximate=True) + ";")
        print(checker.sql(q, "FORCE INDEX (PRIMARY)") + ";")
        return 0
    try:
        journal = Journal(a.log_dir)
    except FileExistsError:
        print(f"Log directory already exists: {a.log_dir}. Choose a new --log-dir.", file=sys.stderr)
        return 2
    config = vars(a).copy()  # Password is never stored: only the environment variable name.
    (journal.directory / "config.json").write_text(dump(config, indent=2), encoding="utf-8")
    workload = Workload(a, journal)
    setup = None
    outcome = 0
    started = time.monotonic()
    old_signals = {}

    def interrupt(signum, frame):
        workload.interrupted = True
        workload.stop.set()

    if threading.current_thread() is threading.main_thread():
        for sig in (signal.SIGINT, signal.SIGTERM):
            old_signals[sig] = signal.signal(sig, interrupt)

    def check_running():
        if workload.stop.is_set():
            raise StopRequested()

    try:
        journal.password = getpass.getpass("MySQL password: ") if a.ask_password else os.environ.get(a.password_env, "")
        setup = Session(a, journal, "setup")
        rng = random.Random(a.seed)
        if a.mode != "run":
            for sql in schema(a):
                check_running()
                setup.execute(sql)  # No IF NOT EXISTS, DROP or TRUNCATE.
            setup.begin()
            for pk in range(1, a.records + 1):
                check_running()
                setup.execute(insert_sql(a), row_values(a, rng, pk))
                if pk % a.batch_size == 0:
                    setup.execute("COMMIT")
                    setup.begin()
            setup.execute("COMMIT")
            for sql in index_ddl(a):
                check_running()
                setup.execute(sql)
        check_running()
        ddl = verify_table(a, setup)
        (journal.directory / "schema.sql").write_text(ddl + ";\n", encoding="utf-8")
        workload.next_id = max(a.records, int(setup.execute(
            f"SELECT COALESCE(MAX(id),0) FROM {ident(a.table)} FORCE INDEX (PRIMARY)")[0][0])) + 1
        setup.close()
        setup = None
        print(f"Table {a.database}.{a.table}; {len(indexes(a))} vector indexes; logs: {a.log_dir}", flush=True)
        check_running()
        if a.mode == "init":
            return 0
        workload.filtered_completeness()
        # Always preflight every index, even with read-only workloads or coordinated phase disabled.
        preflight = Session(a, journal, "preflight")
        try:
            preflight.begin()
            for ix in indexes(a):
                check_running()
                # Independently guarantee each forced index is exercised, even if
                # random workload selects only LIMIT 0, empty predicates or auto plans.
                q = Query(ix, vector(rng, dimensions(a, ix), a.distribution),
                          max(1, max(a.limits)), max(a.probes))
                Checker(a, preflight).run(q)
            preflight.execute("ROLLBACK")
        finally:
            preflight.close()
        if a.dml and not a.skip_coordinated:
            workload.coordinated()
        workload.histories()
        workload.lifecycle()
        barrier = threading.Barrier(a.clients)
        with concurrent.futures.ThreadPoolExecutor(max_workers=a.clients) as pool:
            futures = [pool.submit(workload.worker, i, barrier) for i in range(a.clients)]
            try:
                pending = set(futures)
                last_report = time.monotonic()
                while pending:
                    _, pending = concurrent.futures.wait(pending, timeout=0.1)
                    if a.progress_seconds and time.monotonic() - last_report >= a.progress_seconds:
                        with workload.counter_lock:
                            snapshot = dict(workload.stats)
                        print("Progress: " + dump(snapshot), flush=True)
                        last_report = time.monotonic()
                for future in futures:
                    future.result()
            except KeyboardInterrupt:
                workload.stop.set()
                barrier.abort()
                raise
        outcome = 1 if workload.stats["failures"] else 0
        if workload.stats["transactions"] == 0:
            outcome = 1
        if workload.interrupted:
            outcome = 130
    except StopRequested:
        outcome = 130 if workload.interrupted else 1
    except KeyboardInterrupt:
        workload.stop.set()
        outcome = 130
    except Exception as exc:
        workload.count("failures")
        journal.failure("main", exc)
        print(f"FAILED: {exc}", file=sys.stderr)
        outcome = 1
    finally:
        if setup:
            setup.close()
        summary = dict(exit_code=outcome, stats=workload.stats, table=a.table,
                       optimizer=a.optimizer,
                       scalar_oracle=a.scalar_oracle, exhaustive_mvcc=a.exhaustive_mvcc,
                       mode=a.mode, plan_check=a.plan_check, elapsed_seconds=time.monotonic() - started,
                       correctness_checks_performed=bool(journal.coverage["validated_results"]),
                       coverage=dict(journal.coverage), unobserved_indexes=[ix.name for ix in indexes(a)
                           if not journal.coverage["index:" + ix.name]])
        (journal.directory / "summary.json").write_text(dump(summary, indent=2), encoding="utf-8")
        journal.file.close()
        for sig, handler in old_signals.items():
            signal.signal(sig, handler)
        print(dump(summary), flush=True)
    return outcome


if __name__ == "__main__":
    sys.exit(main())
