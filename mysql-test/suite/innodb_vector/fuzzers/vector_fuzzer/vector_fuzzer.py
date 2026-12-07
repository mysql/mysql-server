#!/usr/bin/env python3
"""Concurrent IVF_AUX_TABLE correctness fuzzer. SQL contract: supplied demo only.

Python 3.10+; PyMySQL is imported only for commands that connect to a server.
This program connects to a user-supplied server. It never starts a server.
"""
from __future__ import annotations

import argparse
import base64
from collections import Counter
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import asdict, dataclass, replace
import datetime as dt
from decimal import Decimal
import getpass
import hashlib
import json
import math
import os
from pathlib import Path
import random
import re
import signal
import struct
import sys
import threading
import time
import traceback
from typing import Any


OPERATIONS = ("select", "insert", "update", "update_all", "delete", "replace",
              "upsert", "pk_update", "payload", "vector_update", "update_subset")
SHAPES = ("plain", "bucket", "range", "label", "empty")
IDENT = re.compile(r"^[A-Za-z_][A-Za-z0-9_]{0,63}$")


def ident(name: str) -> str:
    if not IDENT.fullmatch(name):
        raise ValueError(f"Invalid SQL identifier: {name!r}")
    return f"`{name}`"


def sql_metric(metric: str) -> str:
    return "DOT" if metric == "DOT" else metric


def serial(value: Any) -> Any:
    if isinstance(value, (bytes, bytearray, memoryview)):
        return {"base64": base64.b64encode(bytes(value)).decode("ascii")}
    if isinstance(value, Path):
        return str(value)
    if isinstance(value, Decimal):
        return str(value)
    raise TypeError(f"Cannot serialize {type(value).__name__}")


def dump(value: Any) -> str:
    # Non-finite server output is a finding, and must itself be reportable.
    def safe(v: Any) -> Any:
        if isinstance(v, float) and not math.isfinite(v):
            return {"nonfinite": repr(v)}
        if isinstance(v, dict):
            return {k: safe(x) for k, x in v.items()}
        if isinstance(v, (list, tuple)):
            return [safe(x) for x in v]
        return v
    return json.dumps(safe(value), default=serial, allow_nan=False, sort_keys=True)


@dataclass(frozen=True)
class Column:
    name: str
    dimensions: int
    distance: str
    encoding: str


@dataclass(frozen=True)
class Index:
    name: str
    column: Column
    implementation: str
    distance: str
    encoding: str


@dataclass(frozen=True)
class Query:
    index: Index
    vector: str
    limit: int
    shape: str
    where: str
    params: tuple
    path: str
    probes: int


@dataclass
class Baseline:
    query: Query
    exact: list[tuple]
    ann: list[tuple]


class Finding(AssertionError):
    def __init__(self, message: str, **evidence: Any):
        super().__init__(message)
        self.evidence = evidence


class StopRequested(Exception):
    """Internal cancellation; an interrupted run is never reported as completed."""


def close_distance(a: Any, b: Any, atol: float, rtol: float) -> bool:
    try:
        x, y = float(a), float(b)
    except (TypeError, ValueError, OverflowError):
        return False
    return math.isfinite(x) and math.isfinite(y) and math.isclose(
        x, y, abs_tol=atol, rel_tol=rtol)


def row_map(rows: list[tuple], name: str) -> dict[int, tuple]:
    result = {}
    for row in rows:
        if row[0] in result:
            raise Finding(f"Duplicate primary key in {name}", row=row)
        result[row[0]] = row
    return result


def validate_subset(exact: list[tuple], ann: list[tuple], limit: int,
                    atol: float, rtol: float, *, full_count: bool = False) -> None:
    """No nearest-key recall requirement; exhaustive unfiltered scans fill LIMIT."""
    expected = row_map(exact, "exact oracle")
    row_map(ann, "ANN")
    if len(ann) > limit:
        raise Finding("ANN exceeded LIMIT", limit=limit, actual=len(ann))
    if full_count and len(ann) != min(limit, len(exact)):
        raise Finding("Unfiltered exhaustive ANN underfilled LIMIT",
                      expected=min(limit, len(exact)), actual=len(ann), limit=limit)
    previous = -math.inf
    previous_reported = None
    for row in ann:
        truth = expected.get(row[0])
        if truth is None:
            raise Finding("ANN returned an invisible or predicate-ineligible row", row=row)
        # Projection ends in distance; all other fields include every raw vector.
        if row[:-1] != truth[:-1]:
            raise Finding("ANN returned a stale or fabricated row version", actual=row,
                          expected=truth)
        if not close_distance(row[-1], truth[-1], atol, rtol):
            raise Finding("Incorrect ANN distance", actual=row, expected=truth)
        distance = float(truth[-1])
        if distance < previous:
            raise Finding("ANN is not a subsequence of exact distance ranks",
                          previous=previous, actual=row, expected=truth)
        reported = float(row[-1])
        if previous_reported is not None and reported < previous_reported:
            raise Finding("Reported ANN distances are out of order", actual=row,
                          previous_reported=previous_reported)
        previous, previous_reported = distance, reported


def validate_python_distances(rows: list[tuple], query: str, vector_field: int,
                              metric: str, atol: float, rtol: float) -> None:
    """Independent float32 oracle; SQL full scans alone can share scalar bugs."""
    try:
        q = [struct.unpack("<f", struct.pack("<f", x))[0] for x in json.loads(query)]
        for row in rows:
            value = row[vector_field]
            raw = bytes.fromhex(value.decode("ascii") if isinstance(value, bytes) else value)
            if len(raw) != len(q) * 4 or not q:
                raise ValueError("vector/query dimension mismatch")
            vector = struct.unpack("<" + str(len(q)) + "f", raw)
            if metric == "EUCLIDEAN":
                expected = math.sqrt(sum((x - y) ** 2 for x, y in zip(vector, q)))
            elif metric == "DOT":
                expected = -sum(x * y for x, y in zip(vector, q))
            else:
                raise ValueError("unsupported Python distance metric")
            if not close_distance(row[-1], expected, atol, rtol):
                raise Finding("SQL distance disagrees with Python float32 oracle",
                              row=row, expected=expected, metric=metric)
    except (TypeError, ValueError, OverflowError, struct.error) as exc:
        raise Finding("Invalid input for Python distance oracle", error=str(exc)) from exc


def validate_same(before: list[tuple], after: list[tuple], atol: float,
                  rtol: float, strict_ties: bool = False, exact_values: bool = False) -> None:
    a, b = row_map(before, "before"), row_map(after, "after")
    if a.keys() != b.keys():
        raise Finding("Result membership changed in an unchanged RR snapshot",
                      missing=sorted(a.keys() - b.keys()), added=sorted(b.keys() - a.keys()))
    for key, row in a.items():
        distance_matches = (row[-1] == b[key][-1] if exact_values else
                            close_distance(row[-1], b[key][-1], atol, rtol))
        if row[:-1] != b[key][:-1] or not distance_matches:
            raise Finding("Result values changed in an unchanged RR snapshot",
                          before=row, after=b[key])
    if strict_ties and [r[0] for r in before] != [r[0] for r in after]:
        raise Finding("Result order changed (strict tie policy)", before=before, after=after)


def validate_exact(rows: list[tuple]) -> None:
    row_map(rows, "exact oracle")
    last = -math.inf
    for row in rows:
        try:
            distance = float(row[-1])
        except (ValueError, TypeError, OverflowError):
            raise Finding("Non-numeric exact distance", row=row) from None
        if not math.isfinite(distance) or distance < last:
            raise Finding("Exact oracle contains non-finite or unsorted distances", row=row)
        last = distance


def validate_common_rows(before: list[tuple], after: list[tuple]) -> None:
    """Candidate membership may change; values of a retained row may not."""
    a, b = row_map(before, "before"), row_map(after, "after")
    for key in a.keys() & b.keys():
        if a[key] != b[key]:
            raise Finding("Repeated ANN row values changed", before=a[key], after=b[key])


def validate_tied_repeat(exact: list[tuple], before: list[tuple], after: list[tuple],
                         limit: int, atol: float, rtol: float,
                         exact_values: bool = True) -> None:
    """SQL permits different keys within a tie; unequal ranks remain fixed."""
    validate_subset(exact, before, limit, atol, rtol)
    validate_subset(exact, after, limit, atol, rtol)
    reference = row_map(exact, "exact oracle")
    before_ranks = [reference[row[0]][-1] for row in before]
    after_ranks = [reference[row[0]][-1] for row in after]
    if before_ranks != after_ranks:
        raise Finding("Repeated ANN cardinality or exact-distance ranks changed",
                      before=before, after=after)
    if exact_values and [r[-1] for r in before] != [r[-1] for r in after]:
        raise Finding("Repeated ANN distance values changed", before=before, after=after)


class EventLog:
    """One ordered stream shared by all clients. Sequence is observation order."""
    def __init__(self, path: Path):
        self.file = path.open("x", encoding="utf-8", buffering=1)
        self.lock = threading.Lock()
        self.sequence = 0

    def publish(self, entry: dict) -> int:
        with self.lock:
            self.sequence += 1
            entry["seq"] = self.sequence
            self.file.write(dump(entry) + "\n")
            return self.sequence

    def close(self) -> None:
        self.file.close()


class Journal:
    def __init__(self, path: Path, shared: EventLog | None = None, client: str = ""):
        self.file = path.open("x", encoding="utf-8", buffering=1)
        self.shared = shared
        self.client = client

    def write(self, event: str, **values: Any) -> int | None:
        entry = {"time_ns": time.time_ns(), "client": self.client, "event": event, **values}
        sequence = self.shared.publish(entry) if self.shared else None
        self.file.write(dump(entry) + "\n")
        return sequence

    def close(self) -> None:
        self.file.close()


class Session:
    def __init__(self, harness: Harness, name: str):
        self.h = harness
        self.name = name
        self.log = Journal(harness.out / f"{name}.jsonl", harness.events, name)
        self.connection = None
        try:
            try:
                import pymysql
            except ImportError as exc:
                raise RuntimeError("Missing driver: install with python -m pip install -r requirements.txt") from exc
            a = harness.args
            options = dict(host=a.host, port=a.port, user=a.user,
                           password=harness.password, database=a.database,
                           charset="utf8mb4", autocommit=True,
                           connect_timeout=a.connect_timeout,
                           read_timeout=a.query_timeout, write_timeout=a.query_timeout)
            if a.unix_socket:
                options["unix_socket"] = a.unix_socket
            if a.ssl_ca:
                options["ssl"] = {"ca": a.ssl_ca, "check_hostname": True}
                if a.ssl_cert:
                    options["ssl"].update(cert=a.ssl_cert, key=a.ssl_key)
            self.connection = pymysql.connect(**options)
            self.execute("SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ")
            hypergraph = a.optimizer == "hypergraph"
            self.execute("SET SESSION optimizer_switch='hypergraph_optimizer=" +
                         ("on" if hypergraph else "off") + "'")
            actual = self.query("SELECT FIND_IN_SET('hypergraph_optimizer=on',@@optimizer_switch)>0")[0][0]
            if bool(actual) != hypergraph:
                raise RuntimeError("Requested optimizer was not enabled: " + a.optimizer)
            self.execute(f"SET SESSION innodb_lock_wait_timeout={a.lock_wait_timeout}")
            self.execute(f"SET SESSION vector_search_max_neighbors={a.max_neighbors}")
            connection_id = self.query("SELECT CONNECTION_ID()")[0][0]
            self.log.write("connection", server_connection_id=connection_id,
                           optimizer=a.optimizer)
        except BaseException:
            self.close()
            raise

    def execute(self, sql: str, params: tuple = ()) -> int:
        start = time.monotonic()
        sequence = self.log.write("sql_start", sql=sql, params=params)
        try:
            with self.connection.cursor() as cursor:
                count = cursor.execute(sql, params)
            command = sql.strip().upper()
            if command.startswith("START TRANSACTION") or command in ("COMMIT", "ROLLBACK"):
                self.own_writes = False
            elif command.startswith(("INSERT ", "UPDATE ", "DELETE ", "REPLACE ")):
                self.own_writes = True
            self.log.write("sql_end", start=sequence, affected=count,
                           elapsed=time.monotonic() - start)
            return count
        except Exception as exc:
            self.log.write("sql_error", start=sequence, error=repr(exc), elapsed=time.monotonic() - start)
            raise

    def query(self, sql: str, params: tuple = ()) -> list[tuple]:
        start = time.monotonic()
        sequence = self.log.write("sql_start", sql=sql, params=params)
        try:
            with self.connection.cursor() as cursor:
                cursor.execute(sql, params)
                rows = list(cursor.fetchall())
            self.log.write("sql_end", start=sequence, rows=len(rows),
                           sha256=hashlib.sha256(dump(rows).encode()).hexdigest(),
                           elapsed=time.monotonic() - start)
            return rows
        except Exception as exc:
            self.log.write("sql_error", start=sequence, error=repr(exc), elapsed=time.monotonic() - start)
            raise

    def begin(self) -> None:
        self.execute("START TRANSACTION WITH CONSISTENT SNAPSHOT")

    def rollback(self) -> None:
        self.execute("ROLLBACK")

    def close(self) -> None:
        try:
            if self.connection is not None:
                self.connection.close()  # Also rolls back an active transaction.
        finally:
            self.log.close()


class Harness:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.columns = args.column_specs
        self.indexes = []
        for number, col in enumerate(self.columns):
            metrics, encodings = col.distance.split(","), col.encoding.split(",")
            for impl in args.implementations:
                for metric in metrics:
                    for encoding in encodings:
                        name = f"vf_{number}_{impl.lower()}"
                        if len(metrics) * len(encodings) > 1:
                            name += f"_{metric.lower()}_{encoding}"
                        self.indexes.append(Index(name, col, impl, metric, encoding))
        self.table = ident(args.table)
        configuration = {"columns": [asdict(c) for c in self.columns],
                         "implementations": args.implementations, "lists": args.lists}
        if args.primary_key != "bigint":
            configuration["primary_key"] = args.primary_key
        if args.label_length != 32:
            configuration["label_length"] = args.label_length
        signature = dump(configuration)
        self.marker = "vector-fuzzer-v1:" + hashlib.sha256(signature.encode()).hexdigest()[:24]
        self.out = Path(args.output)
        self.password = ""  # Filled only when a connection is required; never serialized.
        self.stop = threading.Event()
        self.lock = threading.Lock()
        self.stats: Counter = Counter()
        self.failure: dict | None = None
        self.next_id = args.records + 1
        self.high_id = args.records
        self.interrupted = False
        self.deadline = math.inf
        self.events: EventLog | None = None

    def count(self, key: str, n: int = 1) -> None:
        with self.lock:
            self.stats[key] += n

    def check_running(self) -> None:
        if self.stop.is_set():
            raise StopRequested()

    def allocate(self) -> int:
        with self.lock:
            value = self.next_id
            self.next_id += 1
            return value

    def target(self, rng: random.Random) -> int:
        with self.lock:
            high = max(self.high_id, self.next_id - 1, 1)
        # Most writes contend on the same small group; some touch the whole range.
        if rng.random() < self.args.hot_probability:
            high = min(high, self.args.hot_rows)
        return rng.randint(1, high)

    def ddl(self) -> list[str]:
        cols = ["`id` BIGINT PRIMARY KEY", f"`label` VARCHAR({self.args.label_length}) NOT NULL",
                "`bucket` INT NOT NULL", "`revision` BIGINT NOT NULL"]
        cols += [f"{ident(c.name)} VECTOR({c.dimensions}) NOT NULL" for c in self.columns]
        if self.args.primary_key == "composite":
            cols[0] = "`id` BIGINT NOT NULL"
            # Keep the oracle's logical id unique while label updates move the
            # physical clustered key (including its encoded length).
            cols += ["PRIMARY KEY (`id`,`label`)", "UNIQUE KEY `logical_id` (`id`)"]
        result = [f"CREATE TABLE {self.table} (\n  " + ",\n  ".join(cols)
                  + f"\n) ENGINE=InnoDB COMMENT='{self.marker}'"]
        result += [f"CREATE VECTOR INDEX {ident(i.name)} ON {self.table}"
                   f"({ident(i.column.name)}) USING {i.implementation}"
                   f"(distance={sql_metric(i.distance)}, lists={self.args.lists}, "
                   f"encoding={i.encoding})" for i in self.indexes]
        return result

    def vector(self, rng: random.Random, dimensions: int) -> str:
        mode = self.args.distribution
        if mode == "mixed":
            mode = rng.choice(("uniform", "clustered", "duplicates", "zero"))
        if mode == "zero":
            values = [0.0] * dimensions
        elif mode == "duplicates":
            value = rng.choice((-1.0, 0.0, 1.0))
            values = [value] * dimensions
        elif mode == "clustered":
            center = rng.choice((-0.8, -0.2, 0.2, 0.8))
            values = [round(center + rng.gauss(0, 0.06), 6) for _ in range(dimensions)]
        else:
            values = [round(rng.uniform(-1, 1), 6) for _ in range(dimensions)]
        # Finite, modest magnitudes also make DOT and sq8 useful without overflow.
        return json.dumps(values, separators=(",", ":"), allow_nan=False)

    def insert_sql(self, verb: str = "INSERT") -> str:
        names = "`id`,`label`,`bucket`,`revision`," + ",".join(ident(c.name) for c in self.columns)
        values = "%s,%s,%s,%s," + ",".join("STRING_TO_VECTOR(%s)" for _ in self.columns)
        return f"{verb} INTO {self.table} ({names}) VALUES ({values})"

    def label(self, rng: random.Random) -> str:
        n = rng.randrange(8)
        if self.args.label_length != 32:
            return "x" * (n * (self.args.label_length - 1) // 7) + str(n)
        if self.args.primary_key == "composite":
            return "x" * (n * 4) + str(n)
        return f"tag-{n}"

    def record(self, rng: random.Random, key: int) -> tuple:
        return (key, self.label(rng), rng.randrange(self.args.buckets),
                rng.getrandbits(52), *(self.vector(rng, c.dimensions) for c in self.columns))

    def setup(self, s: Session) -> None:
        self.check_running()
        statements = self.ddl()
        s.execute(statements[0])  # Deliberately no DROP or IF NOT EXISTS.
        rng = random.Random(self.args.seed)
        sql = self.insert_sql()
        s.begin()
        for key in range(1, self.args.records + 1):
            self.check_running()
            s.execute(sql, self.record(rng, key))
            if key % self.args.batch_size == 0:
                s.execute("COMMIT")
                s.begin()
        s.execute("COMMIT")
        for statement in statements[1:]:
            self.check_running()
            s.execute(statement)
        print(f"Created {self.args.table}: {self.args.records} rows, "
              f"{len(self.columns)} vector columns, {len(self.indexes)} indexes.", flush=True)

    def verify_table(self, s: Session) -> None:
        ddl = s.query(f"SHOW CREATE TABLE {self.table}")[0][1]
        if self.marker not in ddl:
            raise ValueError("Table is not owned by this fuzzer with this schema configuration. "
                             "Use init/all on a new table, or pass the original schema options.")
        key = r"`id`\s*,\s*`label`" if self.args.primary_key == "composite" else r"`id`"
        if not re.search(rf"PRIMARY\s+KEY\s*\(\s*{key}\s*\)", ddl, re.I):
            raise ValueError("Unexpected physical primary key")
        if self.args.primary_key == "composite" and not re.search(
                r"UNIQUE\s+KEY\s+`logical_id`\s*\(\s*`id`\s*\)", ddl, re.I):
            raise ValueError("Missing unique logical id")
        for index in self.indexes:
            pattern = (rf"VECTOR\s+INDEX\s+`{re.escape(index.name)}`\s*"
                       rf"\(\s*`{re.escape(index.column.name)}`\s*\)\s*"
                       rf"USING\s+{index.implementation}\s*\(([^)]*)\)")
            match = re.search(pattern, ddl, re.I)
            if not match:
                raise ValueError(f"Missing or unexpected vector index {index.name}")
            for option, expected in (("distance", sql_metric(index.distance)), ("encoding", index.encoding),
                                     ("lists", str(self.args.lists))):
                if not re.search(rf"\b{option}\s*=\s*{re.escape(expected)}\b", match[1], re.I):
                    raise ValueError(f"Unexpected {option} for index {index.name}")
        for col in self.columns:
            if not re.search(rf"`{re.escape(col.name)}`\s+VECTOR\s*\(\s*{col.dimensions}\s*\)", ddl, re.I):
                raise ValueError(f"Unexpected dimensions for {col.name}")
        # Check full projection decoding without making assumptions about VECTOR wire format.
        s.query(f"SELECT `id`,`label`,`bucket`,`revision`,"
                + ",".join(ident(c.name) for c in self.columns)
                + f" FROM {self.table} FORCE INDEX(PRIMARY) WHERE 1=0")
        self.high_id = int(s.query(f"SELECT COALESCE(MAX(`id`),0) FROM {self.table} "
                                  "FORCE INDEX(PRIMARY)")[0][0])
        self.next_id = max(self.high_id, self.args.records) + 1
        (self.out / "schema.sql").write_text(ddl + ";\n", encoding="utf-8")

    def make_query(self, rng: random.Random, index: Index | None = None) -> Query:
        i = index or rng.choice(self.indexes)
        shape = rng.choice(self.args.query_shapes)
        if shape == "bucket":
            where, params = "`bucket`=%s", (rng.randrange(self.args.buckets),)
        elif shape == "range":
            low = self.target(rng)
            where, params = "`id` BETWEEN %s AND %s", (low, low + rng.randint(0, 100))
        elif shape == "label":
            where, params = "`label`=%s", (self.label(rng),)
        elif shape == "empty":
            where, params = "`id`<0", ()
        else:
            where, params = "1=1", ()
        return Query(i, self.vector(rng, i.column.dimensions),
                     rng.choice(self.args.limits), shape, where, params,
                     rng.choice(self.args.access_paths),
                     rng.choice(self.args.probes))

    def key_rows(self, rows: list[tuple]) -> list[tuple]:
        # A snapshot plus own writes can contain two labels for one logical id,
        # even with UNIQUE(id). Oracle identity is the complete physical PK.
        if self.args.primary_key == "composite":
            return [(tuple(row[:2]),) + tuple(row[1:]) for row in rows]
        return rows

    def sql(self, q: Query, hint: str, limit: int,
            point_ids: list[int | tuple] | None = None, *,
            approximate: bool = False) -> tuple[str, tuple]:
        expr = (f"{self.args.distance_function}({ident(q.index.column.name)},"
                f"@vf_q,'{sql_metric(q.index.distance)}')")
        # PyMySQL versions without MYSQL_TYPE_VECTOR support try ASCII decoding
        # on raw VECTOR results. HEX preserves every stored byte for comparison.
        projection = "`id`,`label`,`bucket`,`revision`," + ",".join(
            f"HEX({ident(c.name)})" for c in self.columns
        ) + f",{expr} AS distance"
        where, params = q.where, q.params
        if point_ids is not None:
            if self.args.primary_key == "composite":
                where += " AND (`id`,`label`) IN (" + ",".join("(%s,%s)" for _ in point_ids) + ")"
                params += tuple(value for key in point_ids for value in key)
            else:
                where += " AND `id` IN (" + ",".join("%s" for _ in point_ids) + ")"
                params += tuple(point_ids)
        # Only the ANN path opts into approximation; oracle scans and point
        # lookups must remain exact even when they have a LIMIT.
        tail = f"FETCH APPROXIMATE FIRST {limit} ROWS ONLY" if approximate else f"LIMIT {limit}"
        sql = (f"SELECT {projection} FROM {self.table} {hint} WHERE {where} "
               f"ORDER BY {expr} {tail}")
        return sql, params

    def explain_exact(self, s: Session, q: Query, sql: str, params: tuple) -> None:
        if self.args.plan_check == "off":
            return
        plan = "\n".join(str(r[0]) for r in s.query("EXPLAIN FORMAT=TREE " + sql, params))
        vector_access = bool(re.search(self.args.plan_pattern, plan, re.I)) or any(
            re.search(rf"\b{re.escape(i.name)}\b", plan, re.I) for i in self.indexes)
        s.log.write("exact_plan", query=asdict(q), plan=plan, vector_access=vector_access)
        self.count("exact_plan_checks")
        if vector_access:
            self.count("oracle_plan_vector_scans")
            if self.args.plan_check == "required":
                raise Finding("Exact oracle plan unexpectedly uses a vector index",
                              query=asdict(q), plan=plan, kind="coverage")

    def exact(self, s: Session, q: Query, check_plan: bool = False) -> list[tuple]:
        # Full snapshot cardinality + 1 guarantees the oracle never truncates.
        count = int(s.query(f"SELECT COUNT(*) FROM {self.table} FORCE INDEX(PRIMARY)")[0][0])
        sql, params = self.sql(q, "FORCE INDEX(PRIMARY)", count + 1)
        if check_plan:
            self.explain_exact(s, q, sql, params)
        primary = self.key_rows(s.query(sql, params))
        validate_exact(primary)
        if self.args.scalar_oracle == "python":
            field = 4 + next(i for i, c in enumerate(self.columns) if c.name == q.index.column.name)
            validate_python_distances(primary, q.vector, field, q.index.distance,
                                      self.args.atol, self.args.rtol)
            self.count("python_distance_rows", len(primary))
        if self.args.oracle == "dual":
            ignored = "IGNORE INDEX (" + ",".join(ident(i.name) for i in self.indexes) + ")"
            sql, params = self.sql(q, ignored, count + 1)
            if check_plan:
                self.explain_exact(s, q, sql, params)
            knn = self.key_rows(s.query(sql, params))
            validate_exact(knn)
            validate_same(primary, knn, self.args.atol, self.args.rtol)
        self.count("exact_scans")
        return primary

    def ann(self, s: Session, q: Query, check_plan: bool = False) -> list[tuple]:
        if q.path == "force":
            hint = f"FORCE INDEX ({ident(q.index.name)})"
        elif q.path == "ignore":
            others = [ident(i.name) for i in self.indexes if i != q.index]
            hint = "IGNORE INDEX (" + ",".join(others) + ")" if others else ""
        else:
            hint = ""
        sql, params = self.sql(q, hint, q.limit, approximate=True)
        if check_plan and self.args.plan_check != "off":
            plan = "\n".join(str(r[0]) for r in s.query("EXPLAIN FORMAT=TREE " + sql, params))
            # The only specified plan format is the supplied demo's TREE output.
            scan_lines = [line for line in plan.splitlines()
                          if re.search(self.args.plan_pattern, line, re.I)]
            candidates = ([i for i in self.indexes
                           if i.column.name == q.index.column.name and i.distance == q.index.distance]
                          if q.path == "auto" else [q.index])
            used = [i.name for i in candidates if any(
                re.search(rf"\b{re.escape(i.name)}\b", line, re.I) for line in scan_lines)]
            s.log.write("plan", query=asdict(q), plan=plan, vector_indexes=used)
            if q.limit and q.shape != "empty" and not used:
                self.count("plan_fallbacks")
                if self.args.plan_check == "required":
                    raise Finding("Requested vector access path was not exercised", query=asdict(q),
                                  plan=plan, kind="coverage")
            for name in used:
                self.count("plan_index:" + name)
        result = self.key_rows(s.query(sql, params))
        evidence = {"rows": result} if self.args.trace_results == "ann" else {
            "row_count": len(result), "sha256": hashlib.sha256(dump(result).encode()).hexdigest()}
        s.log.write("ann_result", query=asdict(q), **evidence)
        self.count("ann_queries")
        self.count("query:" + q.shape)
        self.count("path:" + q.path)
        self.count("requested_index:" + q.index.name)
        return result

    def validate(self, s: Session, q: Query, exact: list[tuple], rows: list[tuple]) -> None:
        full_count = (q.shape == "plain" and q.probes == self.args.lists
                      and q.limit <= self.args.max_neighbors
                      and not getattr(s, "own_writes", False))
        validate_subset(exact, rows, q.limit, self.args.atol, self.args.rtol,
                        full_count=full_count)
        if full_count:
            self.count("unfiltered_cardinality_checks")
        # Explicit point lookups check visibility and current version under PRIMARY.
        for offset in range(0, len(rows), 256):
            chunk = rows[offset:offset + 256]
            keys = [r[0] for r in chunk]
            points = self.key_rows(s.query(*self.sql(q, "FORCE INDEX(PRIMARY)", len(keys) + 1, keys)))
            validate_subset(points, chunk, q.limit, self.args.atol, self.args.rtol)
            if len(points) != len(chunk):
                raise Finding("PRIMARY point lookup membership differs from ANN",
                              ann=chunk, primary=points)
        self.count("validated_results")
        self.count("validated_rows", len(rows))
        if not rows and exact and q.limit:
            self.count("empty_ann_with_nonempty_oracle")
            self.empty_witness(s, q, exact)

    def empty_witness(self, s: Session, q: Query, exact: list[tuple]) -> None:
        # Bounded per connection: diagnostics must not dominate a selective workload.
        seen = getattr(s, "empty_witnesses", 0)
        if seen >= self.args.empty_witnesses:
            return
        s.empty_witnesses = seen + 1
        settings = s.query("SELECT @@vector_search_probes,@@vector_search_max_neighbors,"
                           "@@vector_search_max_expansion_postings")
        plain = replace(q, shape="plain", where="1=1", params=(), path="force")
        candidates = self.ann(s, plain, check_plan=True)
        unfiltered = self.exact(s, plain)
        validate_subset(unfiltered, candidates, plain.limit, self.args.atol, self.args.rtol,
                        full_count=(plain.probes == self.args.lists
                                    and plain.limit <= self.args.max_neighbors
                                    and not getattr(s, "own_writes", False)))
        matching = {r[0] for r in exact}
        s.log.write("empty_ann_witness", query=asdict(q), settings=settings,
                    exact_count=len(exact), exact_pk_sample=[r[0] for r in exact[:16]],
                    unfiltered_count=len(candidates),
                    unfiltered_pk_sample=[r[0] for r in candidates[:16]],
                    matching_unfiltered_count=sum(r[0] in matching for r in candidates),
                    interpretation="diagnostic only: removing WHERE can change capacity and tied candidates")
        self.count("empty_witnesses")

    def filtered_completeness(self) -> None:
        """Fresh indexes, all lists, H >= total postings: WHERE cannot hide underfill."""
        if not self.args.filtered_completeness:
            return
        s = Session(self, "filtered-completeness")
        rng = random.Random(self.args.seed ^ 0xF17E)
        previous_capacity = self.args.max_neighbors
        try:
            s.begin()
            rows = s.query(f"SELECT id,label,bucket FROM {self.table} FORCE INDEX(PRIMARY) ORDER BY id")
            if len(rows) != self.args.records:
                raise Finding("Fresh-table row count changed before completeness check", rows=len(rows))
            self.args.max_neighbors = max(previous_capacity, len(rows) + 1)
            for index in self.indexes:
                target = rng.choice(rows)
                for shape, where, params in (
                    ("bucket", "`bucket`=%s", (target[2],)),
                    ("label", "`label`=%s", (target[1],)),
                    ("range", "`id` BETWEEN %s AND %s", (target[0], target[0] + 2))):
                    # The dedicated fresh-table oracle explicitly raises the candidate
                    # cap; LIMIT by itself cannot enlarge H past that cap.
                    q = Query(index, self.vector(rng, index.column.dimensions),
                              len(rows) + 1, shape, where, params, "force", self.args.lists)
                    baseline = self.capture(s, q)
                    validate_subset(baseline.exact, baseline.ann, q.limit,
                                    self.args.atol, self.args.rtol, full_count=True)
                    self.count("filtered_completeness_checks")
                    s.log.write("filtered_completeness", query=asdict(q),
                                fresh_postings=len(rows), matched=len(baseline.exact),
                                returned=len(baseline.ann))
            s.rollback()
        finally:
            self.args.max_neighbors = previous_capacity
            s.close()

    def configure_query(self, s: Session, q: Query) -> None:
        controls = (f"SET SESSION vector_search_probes={q.probes}, "
                    f"vector_search_max_neighbors={self.args.max_neighbors}")
        if self.args.max_expansion_postings is not None:
            controls += f", vector_search_max_expansion_postings={self.args.max_expansion_postings}"
        s.execute(controls)

    def capture(self, s: Session, q: Query) -> Baseline:
        self.check_running()
        self.configure_query(s, q)
        s.execute("SET @vf_q=STRING_TO_VECTOR(%s)", (q.vector,))
        exact = self.exact(s, q, check_plan=True)
        rows = self.ann(s, q, check_plan=True)
        try:
            self.validate(s, q, exact, rows)
        except Finding as exc:
            exc.evidence.update(query=asdict(q), exact=exact, ann=rows)
            raise
        return Baseline(q, exact, rows)

    def recheck(self, s: Session, baseline: Baseline, final_oracle: bool = True) -> None:
        self.check_running()
        q = baseline.query
        self.configure_query(s, q)
        s.execute("SET @vf_q=STRING_TO_VECTOR(%s)", (q.vector,))
        rows = self.ann(s, q)
        try:
            self.validate(s, q, baseline.exact, rows)
            exact_values = self.args.repeatability == "exact"
            if self.args.ann_stability == "diagnostic":
                validate_common_rows(baseline.ann, rows)
                if baseline.ann != rows:
                    s.log.write("ann_candidate_change", query=asdict(q),
                                before=baseline.ann, after=rows)
                    self.count("ann_candidate_changes")
            elif self.args.allow_tie_replacement:
                validate_tied_repeat(baseline.exact, baseline.ann, rows, q.limit,
                                     self.args.atol, self.args.rtol, exact_values)
            else:
                validate_same(baseline.ann, rows, self.args.atol, self.args.rtol,
                              self.args.strict_ties or exact_values, exact_values=exact_values)
            if final_oracle:
                current = self.exact(s, q)
                validate_same(baseline.exact, current, self.args.atol, self.args.rtol,
                              exact_values=exact_values or self.args.ann_stability == "diagnostic")
        except Finding as exc:
            exc.evidence.update(query=asdict(q), exact=baseline.exact,
                                before=baseline.ann, after=rows)
            raise
        self.count("repeat_checks")

    def check(self, s: Session, rng: random.Random, index: Index | None = None) -> None:
        baseline = self.capture(s, self.make_query(rng, index))
        for repeat in range(1, self.args.repeats):
            self.stop.wait(rng.uniform(0.5, 1.5) * self.args.hold_ms / 1000)
            self.recheck(s, baseline, final_oracle=repeat == self.args.repeats - 1)

    def preflight(self) -> None:
        if not self.args.preflight or "select" not in self.args.weights:
            self.count("preflight_skipped")
            return
        self.check_running()
        session = Session(self, "preflight")
        rng = random.Random(self.args.seed ^ 0x505245)
        try:
            session.begin()
            for index in self.indexes:
                self.check(session, rng, index)
                self.count("preflight_indexes")
            session.rollback()
            self.count("preflight_completed")
        finally:
            session.close()

    def check_own_writes(self, s: Session, rng: random.Random, after_rollback: bool = False) -> None:
        if "select" not in self.args.weights:
            return
        if self.args.check_after_dml == "all":
            for index in self.indexes:
                self.check(s, rng, index)
                self.count("read_own_writes_checks")
        elif after_rollback or rng.random() < self.args.read_after_write:
            self.check(s, rng)
            self.count("read_own_writes_checks")

    def dml(self, s: Session, rng: random.Random, operation: str,
            forced_id: int | None = None) -> None:
        self.check_running()
        key = forced_id if forced_id is not None else self.target(rng)
        if operation == "insert":
            key = self.allocate() if forced_id is None else forced_id
            s.execute(self.insert_sql(), self.record(rng, key))
        elif operation in ("replace", "upsert"):
            sql = self.insert_sql("REPLACE" if operation == "replace" else "INSERT")
            if operation == "upsert":
                # VALUES() syntax is used for compatibility with the demo's MySQL dialect.
                names = ["label", "bucket", "revision"] + [c.name for c in self.columns]
                sql += " ON DUPLICATE KEY UPDATE " + ",".join(
                    f"{ident(n)}=VALUES({ident(n)})" for n in names)
            s.execute(sql, self.record(rng, key))
        elif operation == "delete":
            s.execute(f"DELETE FROM {self.table} WHERE `id`=%s", (key,))
        elif operation == "pk_update":
            s.execute(f"UPDATE {self.table} SET `id`=%s,`revision`=%s WHERE `id`=%s",
                      (self.allocate(), rng.getrandbits(52), key))
        elif operation == "payload":
            s.execute(f"UPDATE {self.table} SET `label`=%s,`bucket`=%s,`revision`=%s WHERE `id`=%s",
                      (self.label(rng), rng.randrange(self.args.buckets),
                       rng.getrandbits(52), key))
        else:
            if operation == "update_all":
                columns = self.columns
            elif operation in ("update_subset", "vector_update"):
                columns = rng.sample(self.columns, rng.randint(1, len(self.columns)))
            else:
                columns = [rng.choice(self.columns)]
            assignments = [f"{ident(c.name)}=STRING_TO_VECTOR(%s)" for c in columns]
            params = tuple(self.vector(rng, c.dimensions) for c in columns)
            if operation != "vector_update":
                assignments += ["`label`=%s", "`bucket`=%s", "`revision`=%s"]
                params += (self.label(rng), rng.randrange(self.args.buckets), rng.getrandbits(52))
            params += (key,)
            s.execute(f"UPDATE {self.table} SET " + ",".join(assignments) + " WHERE `id`=%s", params)
        s.log.write("operation", operation=operation, target=key)
        self.count("dml:" + operation)

    def fail(self, name: str, exc: BaseException) -> None:
        with self.lock:
            if self.failure is None:
                self.failure = {"client": name, "type": type(exc).__name__, "message": str(exc),
                                "evidence": getattr(exc, "evidence", {}),
                                "traceback": traceback.format_exc(), "seed": self.args.seed}
                (self.out / "failure.json").write_text(dump(self.failure) + "\n", encoding="utf-8")
                print(f"FAILED [{name}]: {exc}", file=sys.stderr, flush=True)
        self.stop.set()

    def mvcc(self) -> None:
        if not self.args.mvcc_rounds:
            return
        operations = [op for op in ("update_all", "delete", "insert", "replace", "update",
                                    "upsert", "pk_update", "payload", "vector_update", "update_subset")
                      if op in self.args.weights]
        if "select" not in self.args.weights or not operations:
            self.count("mvcc_skipped_workload_subset")
            return
        reader = Session(self, "mvcc-reader")
        writer = None
        rng = random.Random(self.args.seed ^ 0x4D564343)
        try:
            writer = Session(self, "mvcc-writer")
            for round_no in range(self.args.mvcc_rounds):
                if self.stop.is_set():
                    break
                operation = operations[round_no % len(operations)]
                reader.begin()
                queries = [self.make_query(rng, i) for i in self.indexes]
                if self.args.exhaustive_mvcc:
                    count = int(reader.query(f"SELECT COUNT(*) FROM {self.table} "
                                             "FORCE INDEX(PRIMARY)")[0][0])
                    queries = [replace(q, limit=count + 1, probes=self.args.lists,
                                       shape="plain", where="1=1", params=(), path="force")
                               for q in queries]
                baselines = [self.capture(reader, q) for q in queries]
                ids = [r[0] for b in baselines for r in b.ann]
                if self.args.primary_key == "composite":
                    ids = [key[0] for key in ids]
                existing = reader.query(f"SELECT `id` FROM {self.table} FORCE INDEX(PRIMARY) "
                                        "ORDER BY `id` LIMIT 1")
                victim = ids[0] if ids else (existing[0][0] if existing else self.allocate())
                if operation == "insert":
                    victim = self.allocate()
                # Reader observes the same snapshot while another connection owns dirty writes.
                writer.begin()
                self.dml(writer, rng, operation, victim)
                for b in baselines:
                    self.recheck(reader, b)
                writer.rollback()
                for b in baselines:
                    self.recheck(reader, b)
                # Repeat and commit those writes while the old snapshot remains open.
                writer.begin()
                self.dml(writer, rng, operation, victim)
                writer.execute("COMMIT")
                for b in baselines:
                    self.recheck(reader, b)
                if self.args.exhaustive_mvcc:
                    # A current-read write can reach a newer row than this
                    # snapshot. Check against PRIMARY after the own write,
                    # then against the original snapshot after undoing it.
                    for own in ("payload", "pk_update", "delete"):
                        if own not in self.args.weights:
                            continue
                        reader.execute("SAVEPOINT current_read")
                        if own == "delete":
                            changed = reader.execute(
                                f"DELETE FROM {self.table} WHERE `id`=%s", (victim,))
                        elif own == "payload":
                            changed = reader.execute(
                                f"UPDATE {self.table} SET `revision`=`revision`+1 WHERE `id`=%s",
                                (victim,))
                        else:
                            changed = reader.execute(
                                f"UPDATE {self.table} SET `id`=%s WHERE `id`=%s",
                                (self.allocate(), victim))
                        self.count("current_read_rows:" + own, changed)
                        for b in baselines:
                            self.capture(reader, b.query)
                        reader.execute("ROLLBACK TO SAVEPOINT current_read")
                        for b in baselines:
                            self.recheck(reader, b)
                        self.count("current_read_checks:" + own)
                reader.rollback()
                # A new snapshot must agree with PRIMARY too, without cross-snapshot ANN equality.
                reader.begin()
                for b in baselines:
                    self.capture(reader, b.query)
                reader.rollback()
                self.count("mvcc_rounds")
                if self.args.exhaustive_mvcc:
                    self.count("exhaustive_mvcc_rounds")
                self.count("mvcc:" + operation)
                print(f"MVCC {round_no + 1}/{self.args.mvcc_rounds}: {operation} checked.", flush=True)
        finally:
            reader.close()
            if writer is not None:
                writer.close()

    def worker(self, number: int, barrier: threading.Barrier) -> None:
        name = f"client-{number:03d}"
        rng = random.Random(self.args.seed + (number + 1) * 1000003)
        s = None
        try:
            s = Session(self, name)
            s.log.write("client", number=number, random_seed=self.args.seed + (number + 1) * 1000003,
                        role="reader" if number < self.args.readers else "mixed")
            barrier.wait(timeout=self.args.connect_timeout * 2 + 10)
            choices = list(self.args.weights)
            weights = list(self.args.weights.values())
            for iteration in range(self.args.iterations):
                if self.stop.is_set() or time.monotonic() >= self.deadline:
                    break
                for attempt in range(self.args.retries + 1):
                    duplicate_can_retry = False
                    try:
                        s.log.write("transaction", iteration=iteration, attempt=attempt)
                        s.begin()
                        size = rng.randint(1, self.args.tx_size)
                        for _ in range(size):
                            if self.stop.is_set():
                                break
                            op = "select" if number < self.args.readers else rng.choices(
                                choices, weights=weights, k=1)[0]
                            if op == "select":
                                self.check(s, rng)
                            else:
                                savepoint = rng.random() < self.args.savepoint_rate
                                if savepoint:
                                    s.execute("SAVEPOINT vf_sp")
                                duplicate_can_retry = op in ("insert", "pk_update")
                                self.dml(s, rng, op)
                                duplicate_can_retry = False
                                self.check_own_writes(s, rng)
                                if savepoint:
                                    if rng.random() < self.args.savepoint_rollback_rate:
                                        s.execute("ROLLBACK TO SAVEPOINT vf_sp")
                                        self.count("savepoint_rollbacks")
                                        self.check_own_writes(s, rng, after_rollback=True)
                                    s.execute("RELEASE SAVEPOINT vf_sp")
                        end = "ROLLBACK" if self.stop.is_set() or rng.random() < self.args.rollback_rate else "COMMIT"
                        s.execute(end)
                        self.count("transactions")
                        self.count(end.lower())
                        break
                    except Exception as exc:
                        # Deadlocks abort the transaction; lock timeout may abort one statement.
                        # Roll back the whole transaction in both cases. Duplicate key conflicts
                        # are normal with concurrent upserts/replaces and newly allocated IDs.
                        code = exc.args[0] if exc.args else None
                        retryable = code in (1205, 1213) or (code == 1062 and duplicate_can_retry)
                        if not isinstance(exc, Finding) and retryable:
                            s.rollback()
                            self.count(f"retry:{code}")
                            if attempt < self.args.retries:
                                self.stop.wait(rng.uniform(0.002, 0.025))
                                continue
                        raise
        except StopRequested:
            pass
        except BaseException as exc:
            barrier.abort()
            self.fail(name, exc)
        finally:
            if s is not None:
                s.close()

    def run(self) -> int:
        self.out.mkdir(parents=True, exist_ok=False)
        self.events = EventLog(self.out / "events.jsonl")
        config = {k: v for k, v in vars(self.args).items() if k != "column_specs"}
        config["column_specs"] = [asdict(c) for c in self.columns]
        (self.out / "config.json").write_text(dump(config) + "\n", encoding="utf-8")
        self.password = getpass.getpass("MySQL password: ") if self.args.ask_password else os.environ.get(
            self.args.password_env, "")
        started = time.monotonic()
        try:
            s = Session(self, "setup")
            try:
                if self.args.command in ("init", "all"):
                    self.setup(s)
                self.check_running()
                self.verify_table(s)
            finally:
                s.close()
            if self.args.command != "init":
                self.filtered_completeness()
                self.preflight()
                self.check_running()
                self.mvcc()
                self.check_running()
                self.deadline = time.monotonic() + self.args.duration if self.args.duration else math.inf
                barrier = threading.Barrier(self.args.clients)
                with ThreadPoolExecutor(max_workers=self.args.clients) as pool:
                    futures = [pool.submit(self.worker, i, barrier) for i in range(self.args.clients)]
                    last_report = time.monotonic()
                    while not all(f.done() for f in futures):
                        # Event.wait would spin once stop is set; an ordinary short sleep is bounded.
                        time.sleep(0.1)
                        if time.monotonic() - last_report >= self.args.progress_seconds:
                            with self.lock:
                                stats = dict(self.stats)
                            print("Progress: " + dump(stats), flush=True)
                            last_report = time.monotonic()
                    for future in as_completed(futures):
                        future.result()
                if not self.interrupted and self.failure is None:
                    self.validate_work_performed()
        except StopRequested:
            pass
        except KeyboardInterrupt:
            self.interrupted = True
            self.stop.set()
        except BaseException as exc:
            self.fail("main", exc)
        status = "failed" if self.failure else ("interrupted" if self.interrupted else "completed")
        observed = [i.name for i in self.indexes if self.stats["plan_index:" + i.name]]
        summary = {"status": status, "seed": self.args.seed, "stats": dict(self.stats),
                   "optimizer": self.args.optimizer,
                   "elapsed_seconds": time.monotonic() - started,
                   "correctness_checks_performed": bool(self.stats["validated_results"]),
                   "coverage": {"plan_check": self.args.plan_check,
                                "scalar_oracle": self.args.scalar_oracle,
                                "exhaustive_mvcc": self.args.exhaustive_mvcc,
                                "observed_vector_indexes": observed,
                                "unobserved_vector_indexes": [i.name for i in self.indexes
                                                              if i.name not in observed],
                                "ann_rows_checked": self.stats["validated_rows"]},
                   "output": str(self.out.resolve())}
        (self.out / "summary.json").write_text(dump(summary) + "\n", encoding="utf-8")
        self.events.publish({"time_ns": time.time_ns(), "client": "main", "event": "summary", **summary})
        self.events.close()
        print(dump(summary), flush=True)
        return 1 if self.failure else (130 if self.interrupted else 0)

    def validate_work_performed(self) -> None:
        if self.args.iterations > 0 and not self.stats["transactions"]:
            raise Finding("No random transaction completed", kind="coverage")
        if self.args.iterations > 0 and "select" in self.args.weights and not self.stats["validated_results"]:
            raise Finding("No correctness query was validated", kind="coverage")


def csv_values(text: str, allowed: tuple[str, ...], what: str) -> list[str]:
    values = text.split(",")
    if not values or len(set(values)) != len(values) or any(v not in allowed for v in values):
        raise ValueError(f"{what} must be a comma-separated subset of {','.join(allowed)}")
    return values


def parser() -> argparse.ArgumentParser:
    # Keep diagnostics and exhaustive checks explicit in the saved configuration.
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    p.add_argument("command", choices=("ddl", "init", "run", "all"),
                   help="ddl is offline; init creates/loads; run uses a managed table; all does both")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=3306)
    p.add_argument("--unix-socket")
    p.add_argument("--user", default="root")
    p.add_argument("--database", default="test", help="Existing database; never created or dropped")
    p.add_argument("--table", help="Dedicated table; init/all generate a unique name if omitted; run defaults to vector_fuzz")
    p.add_argument("--password-env", default="MYSQL_PWD", help="Environment variable containing the password")
    p.add_argument("--ask-password", action="store_true")
    p.add_argument("--ssl-ca")
    p.add_argument("--ssl-cert")
    p.add_argument("--ssl-key")
    p.add_argument("--records", type=int, default=2048, help="Initial row count for init/all")
    p.add_argument("--buckets", type=int, default=8)
    p.add_argument("--dimensions", type=int, default=3)
    p.add_argument("--columns", type=int, default=2, help="Vector column count unless --column is supplied")
    p.add_argument("--distance", choices=("EUCLIDEAN", "DOT"), default="EUCLIDEAN")
    p.add_argument("--encoding", choices=("flat", "sq8"), default="sq8")
    p.add_argument("--metrics", help="Comma-separated EUCLIDEAN,DOT index matrix on each column; overrides column metrics")
    p.add_argument("--encodings", help="Comma-separated flat,sq8 index matrix on each column; overrides column encodings")
    p.add_argument("--column", action="append", default=[], metavar="NAME:DIM:METRICS:ENCODINGS",
                   help="Repeat for heterogeneous columns; metric/encoding fields accept comma lists")
    p.add_argument("--implementations", default="IVF_AUX_TABLE")
    p.add_argument("--optimizer", choices=("hypergraph", "traditional"), default="hypergraph",
                   help="Optimizer selected and verified on every connection")
    p.add_argument("--primary-key", choices=("bigint", "composite"), default="bigint",
                   help="Composite uses (id,label), with a separate unique id for the oracle")
    p.add_argument("--lists", type=int, default=8)
    p.add_argument("--probes", default="1,4", help="Comma-separated probe counts, each <= lists")
    p.add_argument("--limits", default="1,10,50", help="Comma-separated nonnegative ANN limits")
    p.add_argument("--max-neighbors", type=int, default=500,
                   help="Hard candidate cap (1..4294967295); may be smaller than LIMIT")
    p.add_argument("--max-expansion-postings", type=int,
                   help="Set expansion allowance per query; default inherits the session setting")
    p.add_argument("--distribution", choices=("uniform", "clustered", "duplicates", "zero", "mixed"),
                   default="mixed")
    p.add_argument("--clients", type=int, default=6)
    p.add_argument("--readers", type=int, help="Dedicated readers; remaining clients use weighted operations")
    p.add_argument("--iterations", type=int, default=100, help="Maximum transactions per client")
    p.add_argument("--duration", type=float, default=0, help="Also stop launching random transactions after N seconds")
    p.add_argument("--tx-size", type=int, default=4, help="Maximum random operations per transaction")
    p.add_argument("--operations", default="select:6,insert:1,update:2,update_all:1,delete:1,replace:1,upsert:1,pk_update:1,payload:1,vector_update:1,update_subset:1",
                   help="Comma-separated OP or OP:WEIGHT; omit operations to disable them")
    p.add_argument("--query-shapes", default="plain", help="Subset of plain,bucket,range,label,empty")
    p.add_argument("--access-paths", default="force", help="Subset of force,ignore,auto")
    p.add_argument("--distance-function", choices=("DISTANCE", "VECTOR_DISTANCE"), default="VECTOR_DISTANCE")
    p.add_argument("--empty-witnesses", type=int, default=3,
                   help="Maximum paired unfiltered diagnostics per connection; 0 disables")
    p.add_argument("--label-length", type=int, default=32,
                   help="Label column length (32..600); nondefault generates keys up to this length")
    p.add_argument("--filtered-completeness", action="store_true",
                   help="Before DML on a fresh table, require every filtered match with all lists and LIMIT > rows")
    p.add_argument("--scalar-oracle", choices=("python", "sql"), default="python",
                   help="Independently verify EUCLIDEAN/DOT from float32 bytes; sql-only mode cannot detect shared scalar bugs")
    p.add_argument("--oracle", choices=("dual", "primary"), default="dual")
    p.add_argument("--plan-check", choices=("required", "record", "off"), default="required")
    p.add_argument("--plan-pattern", default="Index distance scan", help="Regex identifying vector scan operators in TREE plans")
    p.add_argument("--skip-preflight", dest="preflight", action="store_false", help="Skip initial checks of every index")
    p.add_argument("--trace-results", choices=("hashes", "ann"), default="hashes", help="Retain result hashes or additionally full successful ANN rows")
    p.add_argument("--repeats", type=int, default=3, help="Executions of each ANN query in an unchanged snapshot")
    p.add_argument("--hold-ms", type=float, default=30, help="Approximate pause between repeated reads")
    p.add_argument("--exhaustive-mvcc", action="store_true",
                   help="During coordinated MVCC, probe all lists and require every visible row through every index")
    p.add_argument("--mvcc-rounds", type=int, default=4, help="Coordinated update/delete/insert/replace scenarios before fuzzing")
    p.add_argument("--rollback-rate", type=float, default=0.3)
    p.add_argument("--savepoint-rate", type=float, default=0.15)
    p.add_argument("--savepoint-rollback-rate", type=float, default=0.5)
    p.add_argument("--read-after-write", type=float, default=0.5)
    p.add_argument("--check-after-dml", choices=("sampled", "all"), default="sampled",
                   help="all checks every index after each DML and savepoint rollback, overriding read-after-write probability")
    p.add_argument("--hot-rows", type=int, default=32)
    p.add_argument("--hot-probability", type=float, default=0.7)
    p.add_argument("--atol", type=float, default=1e-6)
    p.add_argument("--rtol", type=float, default=1e-5)
    p.add_argument("--repeatability", choices=("exact", "tolerant"), default="exact",
                   help="exact requires identical repeated values and order; tolerant allows roundoff and tied-row permutations")
    p.add_argument("--ann-stability", choices=("strict", "diagnostic"), default="strict",
                   help="diagnostic logs candidate changes; row/score validity and exact snapshot checks still fail")
    p.add_argument("--strict-ties", action="store_true", help="Require identical ID order even inside exact-distance ties")
    p.add_argument("--allow-tie-replacement", action="store_true",
                   help="Allow ANN key substitutions/permutations only at identical exact-oracle distances; cardinality and row checks remain strict")
    p.add_argument("--retries", type=int, default=3)
    p.add_argument("--connect-timeout", type=int, default=10)
    p.add_argument("--query-timeout", type=int, default=60, help="Socket I/O timeout (not a server execution deadline)")
    p.add_argument("--lock-wait-timeout", type=int, default=5)
    p.add_argument("--batch-size", type=int, default=256)
    p.add_argument("--progress-seconds", type=float, default=10)
    p.add_argument("--seed", type=int, default=1)
    stamp = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    p.add_argument("--output", default=f"vector-fuzz-runs/{stamp}", help="New artifact directory (must not exist)")
    return p


def normalize(a: argparse.Namespace) -> argparse.Namespace:
    if not 32 <= a.label_length <= 600:
        raise ValueError("label-length must be 32..600")
    if a.empty_witnesses < 0:
        raise ValueError("empty-witnesses must be nonnegative")
    if a.filtered_completeness and (a.command != "all" or a.records < 1 or a.plan_check != "required"):
        raise ValueError("filtered-completeness requires all, positive records and required plan checks")
    if a.max_expansion_postings is not None and not 0 <= a.max_expansion_postings <= 18446744073709551615:
        raise ValueError("max-expansion-postings must fit uint64")
    if not 1 <= a.max_neighbors <= 4294967295:
        raise ValueError("max-neighbors must be between 1 and 4294967295")
    if a.strict_ties and a.allow_tie_replacement:
        raise ValueError("strict-ties and allow-tie-replacement are mutually exclusive")
    if a.table is None:
        a.table = ("vf_" + dt.datetime.now(dt.timezone.utc).strftime("%Y%m%d_%H%M%S_%f")
                   if a.command in ("init", "all") else "vector_fuzz")
    ident(a.table)
    a.implementations = csv_values(a.implementations, ("IVF_AUX_TABLE",), "implementations")
    a.query_shapes = csv_values(a.query_shapes, SHAPES, "query shapes")
    a.access_paths = csv_values(a.access_paths, ("force", "ignore", "auto"), "access paths")
    metrics = csv_values(a.metrics, ("EUCLIDEAN", "DOT"), "metrics") if a.metrics is not None else None
    encodings = csv_values(a.encodings, ("flat", "sq8"), "encodings") if a.encodings is not None else None
    if not a.plan_pattern:
        raise ValueError("plan-pattern must not be empty")
    try:
        re.compile(a.plan_pattern, re.I)
    except re.error as exc:
        raise ValueError(f"Invalid plan-pattern: {exc}") from exc
    a.probes = [int(v) for v in a.probes.split(",")]
    a.limits = [int(v) for v in a.limits.split(",")]
    if any(v <= 0 or v > a.lists for v in a.probes):
        raise ValueError("probes must be positive and <= lists")
    if any(v < 0 for v in a.limits):
        raise ValueError("limits must be nonnegative")
    columns = []
    for spec in a.column:
        parts = spec.split(":")
        if len(parts) != 4:
            raise ValueError("--column requires NAME:DIM:METRICS:ENCODINGS")
        name, dimensions, distance, encoding = parts
        ident(name)
        csv_values(distance, ("EUCLIDEAN", "DOT"), "column metrics")
        csv_values(encoding, ("flat", "sq8"), "column encodings")
        columns.append(Column(name, int(dimensions), distance, encoding))
    if not columns:
        columns = [Column(f"v{i}", a.dimensions, a.distance, a.encoding) for i in range(a.columns)]
    columns = [Column(c.name, c.dimensions, ",".join(metrics) if metrics else c.distance,
                      ",".join(encodings) if encodings else c.encoding) for c in columns]
    if not columns or any(c.dimensions <= 0 for c in columns):
        raise ValueError("At least one vector column with positive dimensions is required")
    names = [c.name.lower() for c in columns]
    if len(set(names)) != len(names) or set(names) & {"id", "label", "bucket", "revision", "distance"}:
        raise ValueError("Vector column names must be distinct and not reserved metadata names")
    a.column_specs = columns
    weights = {}
    for value in a.operations.split(","):
        parts = value.split(":")
        if len(parts) not in (1, 2) or parts[0] not in OPERATIONS or parts[0] in weights:
            raise ValueError("Invalid/duplicate operation; choices: " + ",".join(OPERATIONS))
        weight = float(parts[1]) if len(parts) == 2 else 1.0
        if not math.isfinite(weight) or weight <= 0:
            raise ValueError("Operation weights must be positive finite numbers")
        weights[parts[0]] = weight
    a.weights = weights
    if a.filtered_completeness and "select" not in weights:
        raise ValueError("filtered-completeness requires select in --operations")
    if a.readers is None:
        a.readers = min(a.clients - 1, max(1, a.clients // 2)) if "select" in weights else 0
    if a.clients < 1 or not 0 <= a.readers <= a.clients:
        raise ValueError("clients must be positive and 0 <= readers <= clients")
    if a.readers and "select" not in weights:
        raise ValueError("Dedicated readers require select in --operations")
    for key in ("records", "iterations", "mvcc_rounds", "retries"):
        if getattr(a, key) < 0:
            raise ValueError(f"{key} must be nonnegative")
    for key in ("columns", "dimensions", "lists", "tx_size", "repeats", "hot_rows", "buckets",
                "connect_timeout", "query_timeout", "lock_wait_timeout", "batch_size"):
        if getattr(a, key) < 1:
            raise ValueError(f"{key} must be positive")
    for key in ("rollback_rate", "savepoint_rate", "savepoint_rollback_rate", "read_after_write", "hot_probability"):
        if not 0 <= getattr(a, key) <= 1:
            raise ValueError(f"{key} must be between 0 and 1")
    for key in ("atol", "rtol", "duration", "hold_ms", "progress_seconds"):
        if not math.isfinite(getattr(a, key)) or getattr(a, key) < 0:
            raise ValueError(f"{key} must be nonnegative and finite")
    if not 1 <= a.port <= 65535:
        raise ValueError("port must be between 1 and 65535")
    if bool(a.ssl_cert) != bool(a.ssl_key) or (a.ssl_cert and not a.ssl_ca):
        raise ValueError("--ssl-cert/--ssl-key must be supplied together with --ssl-ca")
    return a


def main(argv: list[str] | None = None) -> int:
    p = parser()
    try:
        args = normalize(p.parse_args(argv))
    except ValueError as exc:
        p.error(str(exc))
    h = Harness(args)
    if args.command == "ddl":
        print(";\n\n".join(h.ddl()) + ";")
        return 0

    def interrupt(_signum: int, _frame: Any) -> None:
        h.interrupted = True
        h.stop.set()
        print("Stopping after active database calls; rolling back unfinished work.", file=sys.stderr, flush=True)

    signal.signal(signal.SIGINT, interrupt)
    if hasattr(signal, "SIGTERM"):
        signal.signal(signal.SIGTERM, interrupt)
    try:
        return h.run()
    except FileExistsError:
        print(f"Output directory already exists: {h.out}. Choose a new --output.", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
