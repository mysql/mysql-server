"""Independent completeness, diagnostics and history schedule tests."""
import contextlib
import io
import random
import struct
import unittest
from unittest.mock import patch

import vector_fuzzer as vf
from test_adopted_features import args, row
from test_vector_fuzzer import FakeJournal


class StrongerCoverageTests(unittest.TestCase):
    def test_refuse_fresh_oracle_on_reused_table_or_without_plans(self):
        for flags in (("--mode", "run"), ("--plan-check", "off"), ("--skip-plan-check",)):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                args("--filtered-completeness", *flags)

    def test_long_key_layout_and_generator(self):
        a = args("--label-length", "600", "--primary-key", "composite")
        self.assertIn("VARCHAR(600)", next(vf.schema(a)))
        self.assertNotEqual(vf.marker(a), vf.marker(args("--primary-key", "composite")))
        rng = random.Random(31)
        self.assertEqual(max(len(vf.label_value(a, rng)) for _ in range(100)), 600)

    def test_lifecycle_rejects_collision_with_owned_helper_column(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            args("--lifecycle-rounds", "1", "--column", "vf_lifecycle_extra:3:EUCLIDEAN:flat")

    def test_complete_query_rejects_truncation_but_ordinary_filtered_query_allows_it(self):
        class S:
            name = "test"
            journal = FakeJournal()
            def execute(self, sql, params=None):
                if sql.startswith("SET"): return []
                return [] if "LIMIT" in sql else [row(1, 0)]
        a = args("--plan-check", "off", "--empty-witnesses", "0")
        q = vf.Query(vf.indexes(a)[0], "[]", 10, a.lists, "bucket=0")
        vf.Checker(a, S()).run(q, repeats=False)
        with self.assertRaises(vf.Violation):
            vf.Checker(a, S()).run(q, repeats=False, complete=True)

    def test_history_has_both_rollback_forms_and_own_delete_pk_checks(self):
        a = args("--history-rounds", "2")
        journal = FakeJournal()
        statements = []
        locked = False
        original = (1, "tag-0", 0, 1, struct.pack("<3f", 1, 2, 3).hex())
        class S:
            def __init__(self, a, journal, name): self.journal, self.name = journal, name
            def begin(self): self.execute("START TRANSACTION WITH CONSISTENT SNAPSHOT")
            def close(self): pass
            def execute(self, sql, params=None):
                nonlocal locked
                if self.name == "history-reader":
                    if sql.startswith(("UPDATE", "DELETE")): locked = True
                    if sql == "ROLLBACK": locked = False
                if self.name == "history-writer" and sql.startswith(("UPDATE", "DELETE", "INSERT")):
                    # Savepoint rollback deliberately does NOT release this lock.
                    assert not locked, "Writer blocked by reader's retained record lock"
                statements.append((self.name, sql, params))
                if sql == "SELECT ROW_COUNT()": return [(1,)]
                if sql.startswith("SELECT id,label"): return [original]
                return []
        w = vf.Workload(a, journal)
        with patch.object(vf, "Session", S), patch.object(vf.Checker, "run", return_value=([row(1, 0)], [row(1, 0)])):
            w.histories()
        self.assertEqual(w.stats["history_rounds"], 2)
        self.assertEqual(w.stats["history_checks:move-B-own-delete"], 1)
        self.assertEqual(w.stats["history_checks:return-A-own-pk_update"], 1)
        self.assertEqual(w.stats["history_checks:reuse-savepoint-rollback"], 1)
        self.assertTrue(any(name == "history-writer" and sql == "ROLLBACK" for name, sql, _ in statements))

    def test_history_detects_snapshot_drift(self):
        a = args("--history-rounds", "1")
        class S:
            def __init__(self, a, journal, name): self.name = name
            def begin(self): pass
            def close(self): pass
            def execute(self, sql, params=None):
                if sql.startswith("SELECT id,label"):
                    return [(1, "tag-0", 0, 1, struct.pack("<3f", 1, 2, 3).hex())]
                return [(1,)]
        w = vf.Workload(a, FakeJournal())
        with patch.object(vf, "Session", S), patch.object(vf.Checker, "run", side_effect=[
                ([], [row(1, 0)]), ([], [row(1, 0, revision=2)])]):
            with self.assertRaisesRegex(vf.Violation, "pinned snapshot"):
                w.histories()


if __name__ == "__main__":
    unittest.main()
