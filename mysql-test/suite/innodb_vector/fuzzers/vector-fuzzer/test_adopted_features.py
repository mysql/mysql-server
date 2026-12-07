"""Regression tests for adopted features. All sessions are offline fixtures."""
import contextlib
import dataclasses
import io
import json
import math
from pathlib import Path
import random
import tempfile
import threading
import unittest
from unittest.mock import patch

import vector_fuzzer as vf
from test_vector_fuzzer import FakeJournal, FakeSession


def args(*extra):
    return vf.arguments(["--dry-run", "--columns", "1", "--implementations", "IVF_AUX_TABLE",
        "--metrics", "EUCLIDEAN", "--encodings", "flat", "--read-pause-ms", "0",
        "--scalar-oracle", "sql", *extra])


def row(pk, distance, revision=1, vector=b"vector"):
    return (pk, "tag-0", 0, revision, vector, distance)


class CompositeSnapshotIdentityTests(unittest.TestCase):
    def test_reused_logical_id_is_not_a_duplicate_physical_key(self):
        checker = vf.Checker(args("--primary-key", "composite"), None)
        records = [(3, "a", 0, 0, b"a", 0.0), (3, "b", 0, 1, b"b", 1.0)]
        physical = checker.physical_rows(records)
        vf.validate_exact(physical)
        vf.check_rows(physical, physical, 2, 0, 0, full_count=True)
        self.assertTrue(vf.same_rows(physical, list(reversed(physical)), ordered=False))
        with self.assertRaises(vf.Violation):
            vf.check_rows([physical[0], physical[0]], physical, 2, 0, 0)
        with self.assertRaises(vf.Violation):
            vf.validate_exact(vf.Checker(args(), None).physical_rows(records))


class AdoptedOracleTests(unittest.TestCase):
    def test_repeat_tie_policy_keeps_exact_values(self):
        class S:
            name = "fake"
            journal = FakeJournal()
            def __init__(self, drift=False): self.n, self.drift = 0, drift
            def execute(self, sql, params=None):
                if sql.startswith("SET"): return []
                rows = [row(1, 1.0), row(2, 1.0)]
                if "FETCH APPROXIMATE" in sql:
                    self.n += 1
                    if self.n > 1:
                        return [row(2, 1.00000001), row(1, 1.00000001)] if self.drift else rows[::-1]
                return rows
        a = args("--plan-check", "off")
        q = vf.Query(vf.indexes(a)[0], "[]", 2, 1)
        with self.assertRaisesRegex(vf.Violation, "not repeatable"):
            vf.Checker(a, S()).run(q)
        a.allow_tie_reorder = True
        vf.Checker(a, S()).run(q)
        with self.assertRaisesRegex(vf.Violation, "not repeatable"):
            vf.Checker(a, S(drift=True)).run(q)

    def test_stale_vectors_and_revision_with_same_distance(self):
        truth = [row(1, 1.0)]
        for bad in (row(1, 1.0, vector=b"stale"), row(1, 1.0, revision=2)):
            with self.subTest(bad=bad), self.assertRaisesRegex(vf.Violation, "stale"):
                vf.check_rows([bad], truth, 10, 1e-6, 1e-5)

    def test_every_projected_vector_checked(self):
        truth = [(1, "tag", 0, 1, b"v0", b"v1", 1.0)]
        with self.assertRaises(vf.Violation):
            vf.check_rows([(1, "tag", 0, 1, b"v0", b"wrong", 1.0)], truth, 10, 0, 0)

    def test_oracle_itself_checked(self):
        for rows in ([row(1, None)], [row(1, math.nan)], [row(1, math.inf)],
                     [row(1, 2), row(2, 1)], [row(1, 1), row(1, 1)]):
            with self.subTest(rows=rows), self.assertRaises(vf.Violation):
                vf.validate_exact(rows)

    def test_non_numeric_ann_is_reportable(self):
        with self.assertRaises(vf.Violation):
            vf.check_rows([row(1, None)], [row(1, 1)], 1, 0, 0)

    def test_serialization_is_valid_json_and_preserves_bytes(self):
        data = json.loads(vf.dump([row(1, math.nan), b"abc", math.inf]))
        self.assertEqual(data[0][-1], {"nonfinite": "nan"})
        self.assertEqual(data[1], {"base64": "YWJj"})

    def test_dual_oracle_detects_disagreement(self):
        class S(FakeSession):
            def execute(self, sql, params=None):
                if "FORCE INDEX (PRIMARY)" in sql and "id IN" not in sql:
                    return [(1, "a", 0, 1.0)]
                return super().execute(sql, params)
        a = args()
        with self.assertRaisesRegex(vf.Violation, "oracles disagree"):
            vf.Checker(a, S()).run(vf.Query(vf.indexes(a)[0], "[0,0,0]", 1, 1))

    def test_projection_includes_revision_and_all_vectors(self):
        a = args("--column", "image:8:EUCLIDEAN:flat", "--column", "text:16:DOT:sq8")
        q = vf.Query(vf.indexes(a)[0], "[]", 1, 1)
        self.assertIn("revision,HEX(`image`),HEX(`text`)", vf.Checker(a, None).sql(q, ""))

    def test_chunked_primary_lookups(self):
        class S:
            name = "fake"
            journal = FakeJournal()
            def __init__(self):
                self.points = []
            def execute(self, sql, params=None):
                if sql.startswith("SET"):
                    return []
                if "id IN" in sql:
                    self.points.append(params)
                    return [row(k, float(k)) for k in params]
                return [row(k, float(k)) for k in range(1, 6)]
        a = args("--point-batch", "2", "--plan-check", "off")
        s = S()
        vf.Checker(a, s).run(vf.Query(vf.indexes(a)[0], "[]", 5, 1))
        self.assertEqual(s.points, [(1, 2), (3, 4), (5,)])


class PlanTests(unittest.TestCase):
    def test_limit_zero_and_known_empty_plan_exemptions(self):
        a = args()
        for q in (vf.Query(vf.indexes(a)[0], "[]", 0, 1),
                  vf.Query(vf.indexes(a)[0], "[]", 10, 1, known_empty=True)):
            s = FakeSession("fallback")
            vf.Checker(a, s).plan(q, "SELECT FORCE INDEX (`vi_0_ivf_aux_table_euclidean_flat`)", "SELECT IGNORE INDEX")
            event = s.journal.events[-1][1]
            self.assertTrue(event["exempt"])
            self.assertFalse(event["observed"])

    def test_index_name_must_be_on_scan_line(self):
        class S(FakeSession):
            def execute(self, sql, params=None):
                return [("vi_0_ivf_aux_table_euclidean_flat mentioned\nIndex distance scan using vi_wrong",)]
        a = args()
        with self.assertRaises(vf.Violation):
            vf.Checker(a, S()).plan(vf.Query(vf.indexes(a)[0], "[]", 10, 1), "", "")

    def test_record_mode_reports_fallback(self):
        a = args("--plan-check", "record")
        s = FakeSession("fallback")
        vf.Checker(a, s).run(vf.Query(vf.indexes(a)[0], "[]", 1, 1))
        plans = [data for (_, kind), data in s.journal.events if kind == "plan"]
        self.assertTrue(plans[0]["fallback"])

    def test_access_path_sql(self):
        a = args("--implementations", "IVF_AUX_TABLE", "--metrics", "EUCLIDEAN,DOT", "--plan-check", "off")
        for path in ("auto", "ignore"):
            s = FakeSession()
            # Fake fixture's results need not model auto routing; capture query before
            # it performs its intentionally simplistic SQL dispatch.
            q = vf.Query(vf.indexes(a)[0], "[]", 1, 1, path=path)
            with contextlib.suppress(vf.Violation):
                vf.Checker(a, s).run(q)
            selects = [sql for sql, _ in s.calls if sql.startswith("SELECT") and "FETCH APPROXIMATE FIRST 1 ROWS ONLY" in sql]
            if path == "auto":
                self.assertNotIn("INDEX", selects[0])
            else:
                self.assertIn("IGNORE INDEX (`vi_0_ivf_aux_table_dot_flat`)", selects[0])


class ConfigurationTests(unittest.TestCase):
    def test_heterogeneous_cartesian_indexes(self):
        a = args("--implementations", "IVF_AUX_TABLE", "--column", "image:8:EUCLIDEAN,DOT:flat,sq8",
                 "--column", "text:16:DOT:flat")
        self.assertEqual(len(vf.indexes(a)), 5)
        ddl = next(vf.schema(a))
        self.assertIn("`image` VECTOR(8)", ddl)
        self.assertIn("`text` VECTOR(16)", ddl)
        w = vf.Workload(a, FakeJournal())
        for ix in vf.indexes(a):
            q = w.query(random.Random(1), ix)
            self.assertEqual(len(json.loads(q.q)), 8 if ix.column == "image" else 16)

    def test_weights_and_validation(self):
        a = args("--dml", "update,delete", "--dml-weights", "update:5")
        self.assertEqual(a.dml_weights, {"update": 5, "delete": 1})
        for bad in (["--dml-weights", "missing:1"], ["--readers", "99"],
                    ["--column", "id:3:EUCLIDEAN:flat"], ["--column", "v:0:EUCLIDEAN:flat"],
                    ["--ssl-cert", "x"], ["--retries", "-1"], ["--dml-weights", "update:nan"]):
            with self.subTest(bad=bad), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                args(*bad)


class ReuseTests(unittest.TestCase):
    def session(self, a, wrong=None):
        ddl = next(vf.schema(a)).replace("id BIGINT PRIMARY KEY", "`id` BIGINT")
        if a.primary_key == "bigint":
            ddl = ddl.replace(") ENGINE", ", PRIMARY KEY (`id`)) ENGINE")
        else:
            ddl = ddl.replace("PRIMARY KEY(id,label)", "PRIMARY KEY(`id`,`label`)")
            ddl = ddl.replace("UNIQUE KEY logical_id(id)", "UNIQUE KEY `logical_id`(`id`)")
        definitions = ", ".join(f"VECTOR INDEX `{i.name}` (`{i.column}`) USING {i.implementation} "
            f"(distance={i.metric}, lists={a.lists}, encoding={i.encoding})" for i in vf.indexes(a))
        ddl = ddl.replace(") ENGINE", ", " + definitions + ") ENGINE")
        columns = [("id", "bigint", "NO", "PRI", None, ""), ("label", "varchar(64)", "NO", "", None, ""),
                   ("bucket", "int", "NO", "", None, ""), ("revision", "bigint", "NO", "", None, ""),
                   ("v0", "vector(3)", "NO", "", None, "")]
        if wrong == "metric":
            ddl = ddl.replace("distance=EUCLIDEAN", "distance=DOT")
        if wrong == "dimension":
            columns[-1] = ("v0", "vector(4)", "NO", "", None, "")
        if wrong == "primary":
            ddl = ddl.replace("PRIMARY KEY(`id`,`label`)", "PRIMARY KEY(`id`)")
        if wrong == "unique":
            ddl = ddl.replace("UNIQUE KEY `logical_id`(`id`)", "KEY `logical_id`(`id`)")
        class S:
            def execute(self, sql):
                return [(a.table, ddl)] if sql.startswith("SHOW CREATE") else columns
        return S()

    def test_reuse_verifies_actual_schema_not_just_marker(self):
        a = args()
        vf.verify_table(a, self.session(a))
        for wrong in ("metric", "dimension"):
            with self.subTest(wrong=wrong), self.assertRaises(vf.Violation):
                vf.verify_table(a, self.session(a, wrong))

    def test_composite_key_adoption_and_variable_length_payload(self):
        a = args("--primary-key", "composite")
        self.assertNotEqual(vf.marker(a), vf.marker(args()))
        vf.verify_table(a, self.session(a))
        for wrong in ("primary", "unique"):
            with self.subTest(wrong=wrong), self.assertRaises(vf.Violation):
                vf.verify_table(a, self.session(a, wrong))
        rng = random.Random(42)
        labels = {vf.row_values(a, rng, 1)[1] for _ in range(100)}
        self.assertEqual(len({len(label) for label in labels}), 8)
        self.assertLessEqual(max(map(len, labels)), 64)


class WorkloadTests(unittest.TestCase):
    def test_one_deadlock_retries_and_completes(self):
        a = args("--clients", "1", "--transactions", "1", "--steps", "1", "--dml", "none")
        w = vf.Workload(a, FakeJournal())
        statements = []
        class S:
            def __init__(self, *args): pass
            def begin(self): statements.append("BEGIN")
            def execute(self, sql): statements.append(sql)
            def close(self): pass
        class C:
            def __init__(self, *args): self.calls = 0
            def run(self, q):
                self.calls += 1
                if self.calls == 1: raise RuntimeError(1213, "deadlock")
        with patch.object(vf, "Session", S), patch.object(vf, "Checker", C):
            w.worker(0, threading.Barrier(1))
        self.assertEqual(statements[:3], ["BEGIN", "ROLLBACK", "BEGIN"])
        self.assertEqual(w.stats["transactions"], 1)
        self.assertEqual(w.stats["conflicts"], 1)
        self.assertFalse(w.stats["failures"])

    def test_pk_update_upsert_payload_and_update_all(self):
        a = args("--columns", "2")
        w = vf.Workload(a, FakeJournal())
        class S:
            def __init__(self): self.calls = []
            def execute(self, sql, params=None): self.calls.append((sql, params))
        s = S()
        for op in ("pk_update", "upsert", "payload", "update_all"):
            w.dml(s, random.Random(1), op, 7)
        self.assertIn("SET id=%s,revision=%s", s.calls[0][0])
        self.assertGreater(s.calls[0][1][0], a.records)
        self.assertIn("ON DUPLICATE KEY UPDATE", s.calls[1][0])
        self.assertNotIn("STRING_TO_VECTOR", s.calls[2][0])
        self.assertIn("`v0`=STRING_TO_VECTOR", s.calls[3][0])
        self.assertIn("`v1`=STRING_TO_VECTOR", s.calls[3][0])

    def test_reader_client_never_writes(self):
        a = args("--clients", "1", "--readers", "1", "--read-ratio", "0", "--transactions", "1")
        w = vf.Workload(a, FakeJournal())
        class S:
            def __init__(self, *args): pass
            def begin(self): pass
            def execute(self, *args): pass
            def close(self): pass
        class C:
            def __init__(self, *args): pass
            def run(self, q): pass
        with patch.object(vf, "Session", S), patch.object(vf, "Checker", C), patch.object(w, "dml", side_effect=AssertionError("reader wrote")):
            w.worker(0, threading.Barrier(1))
        self.assertEqual(w.stats["failures"], 0)
        self.assertEqual(w.stats["transactions"], 1)

    def test_cancellation_rolls_back_inflight_transaction(self):
        a = args("--transactions", "1", "--dml", "none")
        w = vf.Workload(a, FakeJournal())
        statements = []
        class S:
            def __init__(self, *args): pass
            def begin(self): pass
            def execute(self, sql): statements.append(sql)
            def close(self): pass
        class C:
            def __init__(self, *args): pass
            def run(self, q): w.stop.set()
        with patch.object(vf, "Session", S), patch.object(vf, "Checker", C):
            w.worker(0, threading.Barrier(1))
        self.assertEqual(statements, ["ROLLBACK"])
        self.assertEqual(w.stats["transactions"], 0)


class LifecycleTests(unittest.TestCase):
    def test_reuse_does_not_create_or_load_and_preflights_every_index(self):
        statements, preflights = [], []
        class S:
            def __init__(self, a, journal, name): self.name = name
            def begin(self): pass
            def execute(self, sql, params=None):
                statements.append(sql)
                return [(7000,)] if "MAX(id)" in sql else []
            def close(self): pass
        class C:
            def __init__(self, a, session): self.s = session
            def run(self, q): preflights.append(q)
        def worker(w, number, barrier):
            self.assertEqual(w.next_id, 7001)
            w.count("transactions")
        with tempfile.TemporaryDirectory() as directory, patch.object(vf, "Session", S), \
                patch.object(vf, "Checker", C), patch.object(vf, "verify_table", return_value="DDL"), \
                patch.object(vf.Workload, "worker", worker), contextlib.redirect_stdout(io.StringIO()):
            code = vf.main(["--database", "scratch", "--mode", "run", "--table", "existing",
                "--log-dir", str(Path(directory) / "run"), "--dml", "none", "--clients", "1",
                "--limits", "0", "--queries", "empty", "--access-paths", "auto", "--metrics", "EUCLIDEAN,DOT", "--encodings", "flat,sq8"])
        self.assertEqual(code, 0)
        self.assertFalse(any(sql.startswith(("CREATE", "INSERT")) for sql in statements))
        self.assertEqual(len(preflights), 8)
        self.assertTrue(all(q.k > 0 and q.path == "force" and q.predicate == "1=1" for q in preflights))

    def test_journal_reports_binary_nonfinite_evidence_and_coverage(self):
        with tempfile.TemporaryDirectory() as directory:
            j = vf.Journal(Path(directory) / "run")
            j.event("client", "plan", observed=["vi_test"], exempt=False, fallback=False)
            j.event("client", "check-pass", ann_count=0, exact_count=10, k=1)
            j.failure("client", vf.Violation("bad", row=row(1, math.nan)))
            j.file.close()
            report = json.loads(next(j.directory.glob("failure-*.json")).read_text())
            self.assertEqual(report["evidence"]["row"][-1], {"nonfinite": "nan"})
            self.assertEqual(j.coverage["index:vi_test"], 1)
            self.assertEqual(j.coverage["empty_ann_nonempty_oracle"], 1)


if __name__ == "__main__":
    unittest.main()
