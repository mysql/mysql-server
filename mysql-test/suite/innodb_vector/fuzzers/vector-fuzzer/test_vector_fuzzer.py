"""Offline oracle/SQL tests: python -m unittest -v test_vector_fuzzer.py."""
import contextlib
import io
import random
import struct
import threading
import unittest
from unittest.mock import patch

import vector_fuzzer as vf


class IndependentMetricTests(unittest.TestCase):
    def test_l2_and_dot_use_stored_float32(self):
        for metric, data, query, score in (("EUCLIDEAN", [3, 4], "[0,0]", 5),
                                           ("DOT", [1, 4], "[2,-3]", 10)):
            encoded = struct.pack("<2f", *data).hex()
            vf.check_python_scores([(1, encoded, score)], query, 1, metric, 0, 0)
            with self.assertRaises(vf.Violation):
                vf.check_python_scores([(1, encoded, score + 1)], query, 1, metric, 0, 0)

    def test_rounding_query_before_scoring(self):
        vf.check_python_scores([(1, struct.pack("<f", 0.1).hex(), 0)], "[0.1]", 1, "EUCLIDEAN", 0, 0)

    def test_bad_encoding_and_nan_are_not_accepted(self):
        for encoded in ("bad", "FF", struct.pack("<f", float('nan')).hex()):
            with self.subTest(encoded=encoded), self.assertRaises(vf.Violation):
                vf.check_python_scores([(1, encoded, 0)], "[0]", 1, "EUCLIDEAN", 0, 0)

    def test_column_selection_is_independent(self):
        rows = [(1, struct.pack("<2f", 3, 4).hex(), struct.pack("<2f", 6, 8).hex(), 10)]
        vf.check_python_scores(rows, "[0,0]", 2, "EUCLIDEAN", 0, 0)
        with self.assertRaises(vf.Violation):
            vf.check_python_scores(rows, "[0,0]", 1, "EUCLIDEAN", 0, 0)


class OracleTests(unittest.TestCase):
    def setUp(self):
        self.exact = [(1, "a", 0, -3.0), (2, "b", 1, 0.0),
                      (3, "c", 0, 0.0), (4, "d", 1, 5.0)]

    def check(self, rows, k=10):
        vf.check_rows(rows, self.exact, k, 1e-6, 1e-5)

    def test_exhaustive_cardinality_rejects_short_and_empty_replies(self):
        for k in (0, 1, 3, 10):
            good = self.exact[:k]
            vf.check_rows(good, self.exact, k, 1e-6, 1e-5, full_count=True)
            if good:
                for broken in ([], good[:-1]):
                    with self.subTest(k=k), self.assertRaisesRegex(vf.Violation, "underfilled"):
                        vf.check_rows(broken, self.exact, k, 1e-6, 1e-5, full_count=True)
        vf.check_rows([], [], 10, 1e-6, 1e-5, full_count=True)

    def test_sparse_subset_not_top_k(self):
        self.check([self.exact[0], self.exact[3]], 2)

    def test_empty_and_zero_limit(self):
        self.check([], 0)

    def test_equal_distance_ties_can_permute(self):
        self.check([self.exact[2], self.exact[1]])

    def test_rejects_each_corruption(self):
        cases = {
            "invisible": [(100, "a", 0, 0.0)],
            "payload": [(1, "old", 0, -3.0)],
            "bucket": [(1, "a", 2, -3.0)],
            "distance": [(1, "a", 0, -2.0)],
            "nan": [(1, "a", 0, float("nan"))],
            "inf": [(1, "a", 0, float("inf"))],
            "duplicate": [self.exact[0], self.exact[0]],
            "order": [self.exact[3], self.exact[0]],
        }
        for name, rows in cases.items():
            with self.subTest(name=name), self.assertRaises(vf.Violation):
                self.check(rows)

    def test_limit_enforced(self):
        with self.assertRaises(vf.Violation):
            self.check(self.exact, 3)

    def test_tolerance_cannot_hide_wrong_knn_order(self):
        exact = [(1, "a", 0, 1.0), (2, "b", 0, 1.00000001)]
        rounded = [(2, "b", 0, 1.0), (1, "a", 0, 1.0)]
        with self.assertRaises(vf.Violation):
            vf.check_rows(rounded, exact, 2, 1e-6, 1e-5)

    def test_distance_tolerance(self):
        self.check([(4, "d", 1, 5.000001)])

    def test_sql_ties_allow_substitution_and_reordering(self):
        self.assertTrue(vf.same_tied_ann(self.exact[1:2], self.exact[2:3],
                                        self.exact, 1, 0, 0))
        self.assertTrue(vf.same_tied_ann(self.exact[1:3], list(reversed(self.exact[1:3])),
                                        self.exact, 2, 0, 0))
        self.assertTrue(vf.same_tied_ann([], [], self.exact, 0, 0, 0))

    def test_sql_ties_do_not_merge_nearby_ranks_or_change_cardinality(self):
        for after in ([], self.exact[1:3], self.exact[:1]):
            self.assertFalse(vf.same_tied_ann(self.exact[1:2], after, self.exact, 10, 1e-6, 1e-5))
        exact = [(1, "a", 0, 1.0), (2, "b", 0, 1.000000001)]
        self.assertFalse(vf.same_tied_ann(exact[:1], exact[1:], exact, 1, 1e-6, 1e-5))

    def test_sql_ties_preserve_row_checks_and_exact_scores(self):
        for after in ([(3, "stale", 0, 0.0)], [(99, "x", 0, 0.0)],
                      [self.exact[2]] * 2, [self.exact[3], self.exact[2]]):
            with self.subTest(after=after), self.assertRaises(vf.Violation):
                vf.same_tied_ann(self.exact[1:2], after, self.exact, 10, 1e-6, 1e-5)
        self.assertFalse(vf.same_tied_ann(self.exact[1:2], [(3, "c", 0, 1e-9)],
                                         self.exact, 1, 1e-6, 1e-5))


class FakeJournal:
    def __init__(self):
        self.events = []
        self.failures = []
    def event(self, *args, **kwargs):
        self.events.append((args, kwargs))
    def failure(self, name, exc):
        self.failures.append(exc)


class FakeSession:
    def __init__(self, mode="good"):
        self.mode, self.calls, self.reads = mode, [], 0
        self.name, self.journal = "fake", FakeJournal()

    def execute(self, sql, params=None):
        self.calls.append((sql, params))
        if sql.startswith("SET"):
            return []
        if sql.startswith("EXPLAIN"):
            if "FORCE INDEX (`vi_" in sql and self.mode != "fallback":
                return [("-> Index distance scan using vi_0_ivf_aux_table_euclidean_flat",)]
            return [("-> Index scan using PRIMARY",)]
        if "IGNORE INDEX" in sql:
            return [(1, "a", 0, 1.0), (2, "b", 0, 2.0), (3, "c", 0, 3.0)]
        if "FORCE INDEX (PRIMARY)" in sql:
            if "id IN" in sql:
                return [] if self.mode == "invisible_pk" else [(3, "c", 0, 3.0)]
            return [(1, "a", 0, 1.0), (2, "b", 0, 2.0), (3, "c", 0, 3.0)]
        self.reads += 1
        if self.mode == "unstable" and self.reads > 1:
            return [(2, "b", 0, 2.0)]
        return [(3, "c", 0, 3.0)]


class CheckerTests(unittest.TestCase):
    def test_only_ann_uses_approximate_fetch_with_native_function(self):
        session = FakeSession()
        vf.Checker(self.a, session).run(self.q)
        selects = [sql for sql, _ in session.calls if sql.startswith("SELECT")]
        ann = [sql for sql in selects if "FORCE INDEX (`vi_" in sql]
        self.assertTrue(ann)
        self.assertTrue(all("VECTOR_DISTANCE(" in sql and
                            sql.endswith("FETCH APPROXIMATE FIRST 1 ROWS ONLY") for sql in ann))
        exact = [sql for sql in selects if "FORCE INDEX (PRIMARY)" in sql or "IGNORE INDEX" in sql]
        self.assertTrue(exact)
        self.assertTrue(all("VECTOR_DISTANCE(" in sql and "FETCH APPROXIMATE" not in sql for sql in exact))

    def test_query_controls_keep_overfetch_target_independent_of_limit(self):
        a = vf.arguments(["--dry-run", "--max-neighbors", "1", "--max-expansion-postings", "1000000"])
        session = FakeSession()
        q = vf.Query(vf.indexes(a)[0], "[0,0,0]", 1000, 1)
        vf.Checker(a, session).prepare(q)
        commands = [sql for sql, _ in session.calls]
        self.assertTrue(any("vector_search_max_neighbors=1" in sql for sql in commands))
        self.assertIn("SET SESSION vector_search_max_expansion_postings=1000000", commands)
        a.max_neighbors = 500
        session.calls.clear()
        vf.Checker(a, session).prepare(q)
        self.assertTrue(any("vector_search_max_neighbors=500" in sql for sql, _ in session.calls))

    def test_overfetch_override_must_fit_server_range(self):
        for value in ("0", "-1", "4294967296"):
            with self.subTest(value=value), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                vf.arguments(["--dry-run", "--max-neighbors", value])

    def setUp(self):
        self.a = vf.arguments(["--dry-run", "--implementations", "IVF_AUX_TABLE", "--metrics", "EUCLIDEAN",
            "--encodings", "flat", "--columns", "1", "--read-pause-ms", "0"])
        self.a.scalar_oracle = "sql"  # Symbolic protocol-fixture vectors.
        self.q = vf.Query(vf.indexes(self.a)[0], "[0,0,0]", 1, 1)

    def test_matching_wrong_sql_scores_cannot_fool_both_oracles(self):
        self.a.scalar_oracle = "python"
        class S(FakeSession):
            score = 5
            def execute(self, sql, params=None):
                if sql.startswith("SET") or sql.startswith("EXPLAIN"):
                    return super().execute(sql, params)
                return [(3, "c", 0, 1, struct.pack("<3f", 3, 4, 0).hex(), self.score)]
        session = S()
        vf.Checker(self.a, session).run(self.q)
        session.score = 6
        with self.assertRaisesRegex(vf.Violation, "independent Python"):
            vf.Checker(self.a, session).run(self.q)

    def test_full_oracle_primary_and_repeats(self):
        s = FakeSession()
        ann, exact = vf.Checker(self.a, s).run(self.q)
        self.assertEqual(ann[0][0], 3)  # Valid even though not in exact top-1.
        self.assertEqual(len(exact), 3)
        self.assertEqual(s.reads, 3)
        knn = [sql for sql, _ in s.calls if sql.startswith("SELECT") and "IGNORE INDEX" in sql]
        self.assertTrue(all("LIMIT" not in sql for sql in knn))
        pk = [(sql, p) for sql, p in s.calls if "FORCE INDEX (PRIMARY)" in sql and "id IN" in sql]
        self.assertEqual(pk[0][1], (3,))

    def test_all_lists_protocol_detects_backend_underfill(self):
        self.q.k, self.q.probes = 3, self.a.lists
        with self.assertRaisesRegex(vf.Violation, "underfilled"):
            vf.Checker(self.a, FakeSession()).run(self.q)
        self.q.k = 1
        vf.Checker(self.a, FakeSession()).run(self.q)

    def test_detects_repeatability_primary_visibility_and_fallback(self):
        for mode in ("unstable", "invisible_pk", "fallback"):
            with self.subTest(mode=mode), self.assertRaises(vf.Violation):
                vf.Checker(self.a, FakeSession(mode)).run(self.q)

    def test_diagnostic_membership_preserves_other_checks(self):
        self.a.ann_stability = "diagnostic"
        session = FakeSession("unstable")
        vf.Checker(self.a, session).run(self.q)
        self.assertTrue(any("ann-candidate-change" in event[0] for event in session.journal.events))
        for mode in ("invisible_pk", "fallback"):
            with self.subTest(mode=mode), self.assertRaises(vf.Violation):
                vf.Checker(self.a, FakeSession(mode)).run(self.q)
        self.q.k, self.q.probes = 3, self.a.lists
        with self.assertRaisesRegex(vf.Violation, "underfilled"):
            vf.Checker(self.a, FakeSession()).run(self.q)
        before = [(1, "old", 0, 1.0)]
        vf.check_common_rows(before, [(2, "different", 0, 2.0)])
        for after in ([(1, "new", 0, 1.0)], [(1, "old", 0, 1.000000001)], before * 2):
            with self.subTest(after=after), self.assertRaises(vf.Violation):
                vf.check_common_rows(before, after)

    def test_filter_parameters_preserved_for_primary_probe(self):
        self.q.predicate, self.q.params = "bucket=%s", (0,)
        s = FakeSession()
        vf.Checker(self.a, s).run(self.q)
        pk = [(sql, p) for sql, p in s.calls if "FORCE INDEX (PRIMARY)" in sql and "id IN" in sql]
        self.assertEqual(pk[0][1], (0, 3))
        self.assertIn("bucket=%s", pk[0][0])

    def test_skip_plan_is_explicit(self):
        self.a.plan_check = "off"
        vf.Checker(self.a, FakeSession("fallback")).run(self.q)

    def test_sql_tie_option_keeps_full_oracle_repeatability(self):
        class TiedSession(FakeSession):
            def execute(self, sql, params=None):
                if not sql.startswith("SELECT"):
                    return super().execute(sql, params)
                rows = [(1, "a", 0, 0.0), (2, "b", 0, 0.0), (3, "c", 0, 0.0)]
                if "id IN" in sql:
                    return [r for r in rows if r[0] in params]
                if "IGNORE INDEX" in sql or "FORCE INDEX (PRIMARY)" in sql:
                    return rows[:2] if self.mode == "changed_oracle" and self.reads >= 3 else rows
                self.reads += 1
                return [rows[(self.reads - 1) % 2]]

        with self.assertRaises(vf.Violation):
            vf.Checker(self.a, TiedSession()).run(self.q)
        self.a.allow_tie_replacement = True
        vf.Checker(self.a, TiedSession()).run(self.q)
        with self.assertRaisesRegex(vf.Violation, "KNN snapshot changed"):
            vf.Checker(self.a, TiedSession("changed_oracle")).run(self.q)


class ConfigurationTests(unittest.TestCase):
    def test_dot_uses_server_spelling_in_ddl_and_queries(self):
        a = vf.arguments(["--dry-run", "--implementations", "IVF_AUX_TABLE",
                          "--metrics", "DOT", "--encodings", "sq8"])
        self.assertTrue(all("distance=DOT" in ddl for ddl in vf.index_ddl(a)))
        q = vf.Query(vf.indexes(a)[0], "[]", 10, 1)
        self.assertIn("'DOT'", vf.Checker(a, None).sql(q, ""))

    def test_matrix(self):
        a = vf.arguments(["--dry-run"])
        self.assertEqual(len(vf.indexes(a)), 2)
        self.assertEqual({x.metric for x in vf.indexes(a)}, {"EUCLIDEAN"})
        a = vf.arguments(["--dry-run", "--metrics", "EUCLIDEAN,DOT", "--encodings", "flat,sq8"])
        ix = vf.indexes(a)
        self.assertEqual(len(ix), 8)
        self.assertEqual(len({x.name for x in ix}), 8)
        self.assertEqual({x.column for x in ix}, {"v0", "v1"})

    def test_invalid_configuration(self):
        for args in (["--probes", "0"], ["--limits", "-1"], ["--clients", "0"],
                     ["--repeats", "1"], ["--read-ratio", "2"], ["--table", "x;DROP"],
                     ["--encodings", "bad"], ["--atol", "nan"]):
            with self.subTest(args=args), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                vf.arguments(["--dry-run", *args])

    def test_seeded_vectors_and_dimensions(self):
        import json
        for mode in ("uniform", "clustered", "ties", "zero", "mixed"):
            first = vf.vector(random.Random(123), 7, mode)
            self.assertEqual(first, vf.vector(random.Random(123), 7, mode))
            self.assertEqual(len(json.loads(first)), 7)

    def test_dry_run_never_connects(self):
        with patch.object(vf, "Session", side_effect=AssertionError("must not connect")), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(vf.main(["--dry-run"]), 0)


class TransactionTests(unittest.TestCase):
    def args(self, *extra):
        return vf.arguments(["--dry-run", "--implementations", "IVF_AUX_TABLE", "--metrics", "EUCLIDEAN",
            "--encodings", "flat", "--columns", "1", "--transactions", "1", "--steps", "1",
            "--read-pause-ms", "0", *extra])

    def test_worker_own_writes_savepoint_and_full_rollback(self):
        events = []

        class S:
            def __init__(self, *args):
                pass
            def execute(self, sql, params=None):
                events.append(sql)
            def begin(self):
                events.append("BEGIN")
            def close(self):
                events.append("CLOSE")

        class C:
            def __init__(self, *args):
                pass
            def run(self, q):
                events.append("CHECK")

        a = self.args("--read-ratio", "0", "--dml", "insert", "--savepoint-rate", "1", "--rollback-rate", "1")
        w = vf.Workload(a, FakeJournal())
        with patch.object(vf, "Session", S), patch.object(vf, "Checker", C):
            w.worker(0, threading.Barrier(1))
        self.assertEqual(events[0:2], ["BEGIN", "SAVEPOINT fuzz_sp"])
        self.assertTrue(events[2].startswith("INSERT"))
        self.assertEqual(events[3:], ["CHECK", "ROLLBACK TO SAVEPOINT fuzz_sp", "CHECK",
                                     "RELEASE SAVEPOINT fuzz_sp", "ROLLBACK", "CLOSE"])
        self.assertEqual(w.stats["transactions"], 1)

    def test_exhaustive_coordinated_scan_uses_snapshot_size_and_all_lists(self):
        self.test_coordinated_reads_straddle_writer_commit(True)

    def test_own_delete_noop_does_not_claim_a_deleted_row(self):
        self.test_coordinated_reads_straddle_writer_commit(True, 0)

    def test_coordinated_reads_straddle_writer_commit(self, exhaustive=False, affected=1):
        events = []

        class S:
            def __init__(self, a, journal, name):
                self.name = name
            def execute(self, sql, params=None):
                if sql.startswith("SELECT COUNT(*)"):
                    return [(3,)]
                events.append((self.name, sql))
                if sql == "SELECT ROW_COUNT()":
                    return [(affected,)]
            def begin(self):
                events.append((self.name, "BEGIN"))
            def close(self):
                pass

        class C:
            def __init__(self, a, s):
                self.s = s
            def run(self, q):
                if exhaustive:
                    assert (q.k, q.probes, q.predicate, q.path) == (4, w.a.lists, "1=1", "force")
                events.append((self.s.name, "CHECK"))
                return [(1, "a", 0, 0.0)], [(1, "a", 0, 0.0)]

        w = vf.Workload(self.args("--dml", "delete", *(["--exhaustive-mvcc"] if exhaustive else [])), FakeJournal())
        with patch.object(vf, "Session", S), patch.object(vf, "Checker", C):
            w.coordinated()
        own = []
        if exhaustive:
            own = ["SAVEPOINT own_current", f"DELETE FROM {vf.ident(w.a.table)} WHERE id=%s",
                   "SELECT ROW_COUNT()", "CHECK", "ROLLBACK TO SAVEPOINT own_current", "CHECK"]
            self.assertEqual(w.stats["current_read_checks:delete"], 1)
            self.assertEqual(w.stats.get("current_read_rows:delete", 0), affected)
        self.assertEqual([sql for _, sql in events], ["BEGIN", "CHECK", "BEGIN",
            f"DELETE FROM {vf.ident(w.a.table)} WHERE id=%s", "CHECK", "ROLLBACK", "CHECK", "BEGIN",
            f"DELETE FROM {vf.ident(w.a.table)} WHERE id=%s", "CHECK", "COMMIT",
            "CHECK", *own, "ROLLBACK", "BEGIN", "CHECK", "ROLLBACK"])
        self.assertEqual(events[5][0], "mvcc-writer")
        self.assertEqual(events[12][0], "mvcc-reader")

    def test_lock_conflict_aborts_whole_worker_transaction(self):
        events = []

        class S:
            def __init__(self, *args):
                pass
            def execute(self, sql, params=None):
                events.append(sql)
            def begin(self):
                events.append("BEGIN")
            def close(self):
                pass

        class C:
            def __init__(self, *args):
                pass
            def run(self, q):
                raise Exception(1213, "simulated deadlock")

        w = vf.Workload(self.args("--dml", "none"), FakeJournal())
        with patch.object(vf, "Session", S), patch.object(vf, "Checker", C):
            w.worker(0, threading.Barrier(1))
        self.assertEqual(events, ["BEGIN", "ROLLBACK"] * 4)
        self.assertEqual(w.stats["conflicts"], 4)
        self.assertEqual(w.stats["transactions"], 0)
        self.assertEqual(w.stats["failures"], 1)


if __name__ == "__main__":
    unittest.main()
