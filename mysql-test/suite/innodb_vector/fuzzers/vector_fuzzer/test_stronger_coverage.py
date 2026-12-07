"""Oracle fault injections and protocol checks; no server required."""
import random
import unittest
from unittest.mock import patch

import vector_fuzzer as vf
from test_vector_fuzzer import args, row


class StrongerCoverageTests(unittest.TestCase):
    def test_fresh_oracle_cannot_be_enabled_on_reused_table(self):
        with self.assertRaisesRegex(ValueError, "requires all"):
            args("--filtered-completeness")
        with self.assertRaisesRegex(ValueError, "requires select"):
            vf.normalize(vf.parser().parse_args(["all", "--filtered-completeness", "--operations", "delete"]))
        for option, value in (("--empty-witnesses", "-1"), ("--label-length", "601")):
            with self.assertRaises(ValueError):
                args(option, value)

    def test_long_keys_change_fingerprint_and_reach_declared_boundary(self):
        short = vf.Harness(args())
        long = vf.Harness(args("--label-length", "600", "--primary-key", "composite"))
        self.assertNotEqual(short.marker, long.marker)
        self.assertIn("VARCHAR(600)", long.ddl()[0])
        rng = random.Random(7)
        self.assertEqual(max(len(long.label(rng)) for _ in range(100)), 600)

    def test_filtered_phase_detects_silent_cursor_exhaustion(self):
        a = vf.normalize(vf.parser().parse_args(["all", "--filtered-completeness", "--records", "2",
                                               "--columns", "1", "--implementations", "IVF_AUX_TABLE"]))
        h = vf.Harness(a)
        class Session:
            def __init__(self, *args): self.log = self
            def begin(self): pass
            def rollback(self): pass
            def close(self): pass
            def write(self, *args, **kwargs): pass
            def query(self, *args): return [(1, "a", 0), (2, "b", 1)]
        truth = [row(1, 0)]
        def capture(s, q):
            self.assertEqual(q.probes, a.lists)
            self.assertGreater(q.limit, a.records)
            return vf.Baseline(q, truth, [])  # Simulated early EOF, otherwise valid subset.
        with patch.object(vf, "Session", Session), patch.object(h, "capture", side_effect=capture):
            with self.assertRaisesRegex(vf.Finding, "underfilled"):
                h.filtered_completeness()
        self.assertEqual(h.stats["filtered_completeness_checks"], 0)

    def test_empty_witness_is_bounded_and_does_not_claim_completeness(self):
        h = vf.Harness(args("--empty-witnesses", "1"))
        events = []
        class Session:
            def __init__(self): self.log = self
            def query(self, sql): return [(1, 500, 1, 1000000)]
            def write(self, kind, **data): events.append((kind, data))
        s = Session()
        q = vf.Query(h.indexes[0], "[0,0,0]", 1, "bucket", "bucket=%s", (1,), "force", 1)
        with patch.object(h, "ann", return_value=[row(2, 0)]), patch.object(h, "exact", return_value=[row(2, 0)]):
            h.empty_witness(s, q, [row(1, 1)])
            h.empty_witness(s, q, [row(1, 1)])
        self.assertEqual(len(events), 1)
        self.assertEqual(events[0][1]["matching_unfiltered_count"], 0)
        self.assertIn("diagnostic only", events[0][1]["interpretation"])


if __name__ == "__main__":
    unittest.main()
