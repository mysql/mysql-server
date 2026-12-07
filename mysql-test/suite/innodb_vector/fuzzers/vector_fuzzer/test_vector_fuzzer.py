"""Offline tests: never import a MySQL driver or open a server connection."""
from dataclasses import replace
import json
import math
from pathlib import Path
import random
import struct
import tempfile
import threading
import unittest
from unittest.mock import patch

import vector_fuzzer as vf


def args(*extra):
    # Existing protocol fixtures model only the query under test; paired
    # diagnostic queries have their own fixtures in test_stronger_coverage.
    return vf.normalize(vf.parser().parse_args(["run", "--empty-witnesses", "0", *extra]))


def row(key, distance, revision=1, vector=None):
    return (key, "tag-0", 0, revision, vector or bytes([key % 256]), distance)


class PythonDistanceTests(unittest.TestCase):
    def check(self, vector, query, metric, score):
        encoded = struct.pack("<%df" % len(vector), *vector).hex()
        vf.validate_python_distances([row(1, score, vector=encoded)], json.dumps(query),
                                     4, metric, 0, 0)

    def test_l2_not_squared_and_negative_dot_convention(self):
        self.check([3, 4], [0, 0], "EUCLIDEAN", 5)
        self.check([1, 4], [2, -3], "DOT", 10)
        for metric, score in (("EUCLIDEAN", 25), ("DOT", -10)):
            with self.assertRaises(vf.Finding):
                self.check([3, 4] if metric == "EUCLIDEAN" else [1, 4],
                           [0, 0] if metric == "EUCLIDEAN" else [2, -3], metric, score)

    def test_query_is_rounded_to_float32(self):
        self.check([0.1], [0.1], "EUCLIDEAN", 0)

    def test_independent_oracle_rejects_malformed_and_nonfinite_vectors(self):
        for payload in ("FF", "not hex", struct.pack("<f", math.nan).hex()):
            with self.subTest(payload=payload), self.assertRaises(vf.Finding):
                vf.validate_python_distances([row(1, 0, vector=payload)], "[0]", 4, "EUCLIDEAN", 0, 0)

    def test_selected_column_offset_matters(self):
        a, b = (struct.pack("<2f", *v).hex() for v in ([3, 4], [6, 8]))
        rows = [(1, "tag", 0, 1, a, b, 10.0)]
        vf.validate_python_distances(rows, "[0,0]", 5, "EUCLIDEAN", 0, 0)
        with self.assertRaises(vf.Finding):
            vf.validate_python_distances(rows, "[0,0]", 4, "EUCLIDEAN", 0, 0)


class ValidatorTests(unittest.TestCase):
    def setUp(self):
        self.exact = [row(1, -5), row(2, 0), row(3, 2), row(4, 2), row(5, 9)]

    def valid(self, rows, limit=10):
        vf.validate_subset(self.exact, rows, limit, 1e-6, 1e-5)

    def test_full_count_catches_empty_and_dropped_rows(self):
        for k in (0, 1, 3, 10):
            good = self.exact[:k]
            vf.validate_subset(self.exact, good, k, 1e-6, 1e-5, full_count=True)
            if good:
                for broken in ([], good[:-1]):
                    with self.subTest(k=k, broken=broken), self.assertRaisesRegex(vf.Finding, "underfilled"):
                        vf.validate_subset(self.exact, broken, k, 1e-6, 1e-5, full_count=True)
        vf.validate_subset([], [], 10, 1e-6, 1e-5, full_count=True)

    def test_missing_neighbors_are_legal(self):
        self.valid([self.exact[0], self.exact[4]], limit=2)

    def test_empty_ann_and_zero_limit(self):
        self.valid([], 0)
        self.valid([], 10)
        with self.assertRaisesRegex(vf.Finding, "LIMIT"):
            self.valid([self.exact[0]], 0)

    def test_equal_distance_permutation_is_legal(self):
        self.valid([self.exact[3], self.exact[2]])

    def test_wrong_distance(self):
        with self.assertRaisesRegex(vf.Finding, "distance"):
            self.valid([row(1, 20)])

    def test_invisible_record(self):
        with self.assertRaisesRegex(vf.Finding, "invisible"):
            self.valid([row(99, 0)])

    def test_wrong_version_despite_correct_distance(self):
        with self.assertRaisesRegex(vf.Finding, "row version"):
            self.valid([row(1, -5, revision=2)])

    def test_wrong_raw_vector_despite_correct_distance(self):
        with self.assertRaisesRegex(vf.Finding, "row version"):
            self.valid([row(1, -5, vector=b"stale-vector")])

    def test_duplicate_record(self):
        with self.assertRaisesRegex(vf.Finding, "Duplicate"):
            self.valid([self.exact[0]] * 2)

    def test_wrong_order(self):
        with self.assertRaisesRegex(vf.Finding, "subsequence"):
            self.valid([self.exact[4], self.exact[0]])

    def test_tolerance_is_not_a_license_to_reorder_ranks(self):
        exact = [row(1, 1.0), row(2, 1.00000001)]
        with self.assertRaisesRegex(vf.Finding, "subsequence"):
            vf.validate_subset(exact, list(reversed(exact)), 10, 1e-6, 1e-5)

    def test_distance_roundoff_is_allowed(self):
        self.valid([row(3, 2.00000001)])

    def test_reported_distances_must_be_sorted_even_inside_exact_ties(self):
        with self.assertRaisesRegex(vf.Finding, "Reported ANN distances"):
            self.valid([row(3, 2.00000001), row(4, 2)])

    def test_nonfinite_is_never_equal_even_to_itself(self):
        for value in (math.nan, math.inf, -math.inf, None):
            with self.subTest(value=value), self.assertRaises(vf.Finding):
                self.valid([row(1, value)])

    def test_repeat_membership_change_fails_even_when_each_is_valid(self):
        with self.assertRaisesRegex(vf.Finding, "membership changed"):
            vf.validate_same([self.exact[0]], [self.exact[1]], 1e-6, 1e-5)

    def test_repeat_ties_default_and_strict(self):
        before = self.exact[2:4]
        vf.validate_same(before, list(reversed(before)), 0, 0)
        with self.assertRaisesRegex(vf.Finding, "order changed"):
            vf.validate_same(before, list(reversed(before)), 0, 0, strict_ties=True)

    def test_sql_tie_replacement_and_permutation(self):
        vf.validate_tied_repeat(self.exact, [self.exact[2]], [self.exact[3]], 1, 0, 0)
        vf.validate_tied_repeat(self.exact, self.exact[2:4],
                               list(reversed(self.exact[2:4])), 2, 0, 0)
        vf.validate_tied_repeat(self.exact, [], [], 0, 0, 0)

    def test_sql_tie_mode_rejects_cardinality_and_unequal_ranks(self):
        for after in ([], self.exact[2:4], [self.exact[1]]):
            with self.subTest(after=after), self.assertRaises(vf.Finding):
                vf.validate_tied_repeat(self.exact, [self.exact[2]], after, 10, 1e-6, 1e-5)
        exact = [row(1, 1.0), row(2, 1.000000001)]
        with self.assertRaises(vf.Finding):
            vf.validate_tied_repeat(exact, exact[:1], exact[1:], 1, 1e-6, 1e-5)

    def test_sql_tie_mode_still_checks_every_returned_row(self):
        for after in ([row(4, 2, revision=9)], [row(4, 2, vector=b"wrong")],
                      [row(99, 2)], [self.exact[3]] * 2,
                      [self.exact[4], self.exact[3]]):
            with self.subTest(after=after), self.assertRaises(vf.Finding):
                vf.validate_tied_repeat(self.exact, [self.exact[2]], after, 10, 1e-6, 1e-5)

    def test_sql_tie_mode_preserves_exact_repeated_scores(self):
        after = [row(4, 2.000000001)]
        with self.assertRaisesRegex(vf.Finding, "distance values changed"):
            vf.validate_tied_repeat(self.exact, [self.exact[2]], after, 1, 1e-6, 1e-5)
        vf.validate_tied_repeat(self.exact, [self.exact[2]], after, 1, 1e-6, 1e-5,
                               exact_values=False)

    def test_exact_oracle_nonfinite_and_unsorted(self):
        for rows in ([row(1, math.nan)], [row(1, 2), row(2, 1)]):
            with self.assertRaises(vf.Finding):
                vf.validate_exact(rows)

    def test_seeded_random_subsequences_and_mutations(self):
        rng = random.Random(917)
        for _ in range(200):
            exact = [row(i + 1, float(i * i)) for i in range(rng.randint(3, 100))]
            sample = [r for r in exact if rng.random() < 0.6]
            vf.validate_subset(exact, sample, len(exact), 1e-6, 1e-5)
            if len(sample) >= 2:
                with self.assertRaises(vf.Finding):
                    vf.validate_subset(exact, list(reversed(sample)), len(exact), 1e-6, 1e-5)


class ConfigSQLTests(unittest.TestCase):
    def test_full_same_column_matrix(self):
        h = vf.Harness(args("--metrics", "EUCLIDEAN,DOT", "--encodings", "flat,sq8"))
        self.assertEqual(len(h.indexes), 8)
        self.assertEqual(len({i.name for i in h.indexes}), 8)
        for col in h.columns:
            self.assertEqual({(i.implementation, i.distance, i.encoding) for i in h.indexes
                              if i.column == col},
                             {(impl, metric, enc) for impl in ("IVF_AUX_TABLE",)
                              for metric in ("EUCLIDEAN", "DOT") for enc in ("flat", "sq8")})
        self.assertNotIn("distance=EUCLIDEAN,DOT", "\n".join(h.ddl()))

    def test_per_column_matrix_preserves_heterogeneous_dimensions(self):
        h = vf.Harness(args("--column", "image:3:EUCLIDEAN,DOT:flat,sq8", "--column", "text:8:DOT:flat"))
        self.assertEqual(len(h.indexes), 5)
        self.assertIn("`text` VECTOR(8)", h.ddl()[0])
        for index in h.indexes:
            sql, _ = h.sql(h.make_query(random.Random(3), index), "", 10)
            metric = "DOT" if index.distance == "DOT" else index.distance
            self.assertIn(f"'{metric}'", sql)
            self.assertNotIn("'EUCLIDEAN,DOT'", sql)

    def test_global_matrix_overrides_only_specified_column_fields(self):
        h = vf.Harness(args("--column", "a:3:EUCLIDEAN:sq8", "--column", "b:8:DOT:flat",
                            "--metrics", "EUCLIDEAN,DOT"))
        self.assertEqual(len(h.indexes), 4)
        self.assertEqual({i.encoding for i in h.indexes if i.column.name == "a"}, {"sq8"})
        self.assertEqual({i.encoding for i in h.indexes if i.column.name == "b"}, {"flat"})

    def test_generated_names_for_new_tables_explicit_names_for_reuse(self):
        fresh = vf.normalize(vf.parser().parse_args(["all"]))
        self.assertRegex(fresh.table, r"^vf_\d{8}_\d{6}_\d+$")
        self.assertEqual(args("--table", "existing").table, "existing")
        self.assertEqual(args().table, "vector_fuzz")

    def test_legacy_single_configuration_schema_fingerprint_is_preserved(self):
        # Captured from the previous release's offline DDL output.
        h = vf.Harness(args("--columns", "1", "--implementations", "IVF_AUX_TABLE", "--distance", "DOT",
                            "--encoding", "flat", "--lists", "1", "--probes", "1"))
        self.assertEqual(h.marker, "vector-fuzzer-v1:4ba4e6629feb2a8663559255")
        self.assertEqual(h.indexes[0].name, "vf_0_ivf_aux_table")

    def test_schema_verification_detects_manual_option_and_dimension_changes(self):
        h = vf.Harness(args("--columns", "1", "--implementations", "IVF_AUX_TABLE"))
        ddl = ("CREATE TABLE `vector_fuzz` (`id` bigint NOT NULL, PRIMARY KEY (`id`), `v0` vector(3) NOT NULL, "
               "VECTOR INDEX `vf_0_ivf_aux_table` (`v0`) USING IVF_AUX_TABLE (distance=EUCLIDEAN, lists=8, encoding=sq8)) "
               f"ENGINE=InnoDB COMMENT='{h.marker}'")
        class Session:
            def __init__(self, definition): self.definition = definition
            def query(self, sql, params=()):
                if sql.startswith("SHOW CREATE"): return [("vector_fuzz", self.definition)]
                if "MAX(`id`)" in sql: return [(2,)]
                return []
        with tempfile.TemporaryDirectory() as directory:
            h.out = Path(directory)
            h.verify_table(Session(ddl))
            for altered in (ddl.replace("distance=EUCLIDEAN", "distance=DOT"),
                            ddl.replace("encoding=sq8", "encoding=flat"),
                            ddl.replace("vector(3)", "vector(4)")):
                with self.subTest(altered=altered), self.assertRaises(ValueError):
                    h.verify_table(Session(altered))

    def test_heterogeneous_schema(self):
        h = vf.Harness(args("--column", "image:3:EUCLIDEAN:sq8", "--column", "text:8:DOT:flat"))
        ddl = "\n".join(h.ddl())
        self.assertIn("`image` VECTOR(3)", ddl)
        self.assertIn("`text` VECTOR(8)", ddl)
        self.assertIn("USING IVF_AUX_TABLE(distance=DOT, lists=8, encoding=flat)", ddl)
        self.assertEqual(len(h.indexes), 2)

    def test_single_implementation(self):
        h = vf.Harness(args("--implementations", "IVF_AUX_TABLE", "--columns", "1"))
        self.assertEqual(len(h.indexes), 1)
        self.assertIn("USING IVF_AUX_TABLE(", "\n".join(h.ddl()))

    def test_no_destructive_ddl(self):
        h = vf.Harness(args())
        text = " ".join(h.ddl()).upper()
        self.assertNotIn("DROP ", text)
        self.assertNotIn("IF NOT EXISTS", text)

    def test_identifier_and_config_rejection(self):
        cases = [("--table", "x`;DROP"), ("--clients", "0"), ("--probes", "9"),
                 ("--operations", "select:0"), ("--operations", "insert:nan"),
                 ("--column", "id:3:EUCLIDEAN:sq8"), ("--limits", "-1"),
                 ("--dimensions", "0"), ("--hold-ms", "nan"),
                 ("--metrics", "EUCLIDEAN,EUCLIDEAN"), ("--encodings", "bad"),
                 ("--plan-pattern", "["), ("--plan-pattern", ""),
                 ("--savepoint-rollback-rate", "2"),
                 ("--column", "v:3:COSINE:sq8"),
                 ("--column", "v:3:EUCLIDEAN:flat", "--column", "V:3:DOT:flat")]
        for values in cases:
            with self.subTest(values=values), self.assertRaises(ValueError):
                args(*values)

    def test_readers_and_workload_subset(self):
        self.assertEqual(args("--operations", "update,delete").readers, 0)
        with self.assertRaises(ValueError):
            args("--operations", "insert", "--readers", "1")

    def test_sql_parameter_order_and_all_raw_vector_columns(self):
        h = vf.Harness(args())
        q = h.make_query(random.Random(3))
        q = replace(q, where="`bucket`=%s", params=(3,))
        sql, params = h.sql(q, "FORCE INDEX(PRIMARY)", 100, [1, 2])
        self.assertEqual(params, (3, 1, 2))
        self.assertEqual(sql.count("%s"), len(params))
        self.assertIn("HEX(`v0`),HEX(`v1`)", sql)
        self.assertIn("FORCE INDEX(PRIMARY)", sql)
        self.assertIn("@vf_q", sql)

    def test_serialization_keeps_failure_evidence(self):
        result = json.loads(vf.dump({"rows": [(1, b"abc", math.nan, math.inf)]}))
        self.assertEqual(result["rows"][0][1], {"base64": "YWJj"})
        self.assertEqual(result["rows"][0][2], {"nonfinite": "nan"})

    def test_generators_are_seeded_and_finite(self):
        for distribution in ("uniform", "clustered", "duplicates", "zero", "mixed"):
            h = vf.Harness(args("--distribution", distribution))
            a = h.vector(random.Random(1), 100)
            b = h.vector(random.Random(1), 100)
            self.assertEqual(a, b)
            self.assertTrue(all(math.isfinite(v) for v in json.loads(a)))


class MemoryLog:
    def __init__(self):
        self.events = []

    def write(self, event, **values):
        self.events.append((event, values))


class OracleSession:
    """Protocol fixture, not a database emulator: distinguish actual SQL access paths."""
    def __init__(self, exact, ann, plan="Index distance scan on t using vf_0_ivf_aux_table"):
        self.exact_rows = exact
        self.ann_rows = ann
        self.log = MemoryLog()
        self.calls = []
        self.plan = plan

    def execute(self, sql, params=()):
        self.calls.append((sql, params))

    def query(self, sql, params=()):
        self.calls.append((sql, params))
        if sql.startswith("SELECT COUNT"):
            return [(len(self.exact_rows),)]
        if sql.startswith("EXPLAIN"):
            if "FORCE INDEX(PRIMARY)" in sql or "IGNORE INDEX" in sql:
                return [("Index scan on t using PRIMARY",)]
            return [(self.plan,)]
        if "`id` IN (" in sql:
            ids = set(params)
            return [r for r in self.exact_rows if r[0] in ids]
        if "FORCE INDEX(PRIMARY)" in sql or "IGNORE INDEX" in sql:
            return self.exact_rows
        return self.ann_rows


class ProtocolTests(unittest.TestCase):
    def test_only_ann_uses_approximate_fetch_with_native_function(self):
        h = vf.Harness(args())
        q = replace(h.make_query(random.Random(1)), limit=1, path="force")
        session = OracleSession([row(1, 0)], [row(1, 0)])
        h.ann(session, q)
        ann = session.calls[-1][0]
        self.assertIn("VECTOR_DISTANCE(", ann)
        self.assertTrue(ann.endswith("FETCH APPROXIMATE FIRST 1 ROWS ONLY"))
        exact, _ = h.sql(q, "FORCE INDEX(PRIMARY)", 2)
        self.assertIn("VECTOR_DISTANCE(", exact)
        self.assertNotIn("FETCH APPROXIMATE", exact)
        self.assertTrue(exact.endswith("LIMIT 2"))

    def test_explicit_small_overfetch_and_iterative_mode_are_not_normalized_away(self):
        h = vf.Harness(args("--max-neighbors", "1", "--max-expansion-postings", "1000000"))
        q = replace(h.make_query(random.Random(1)), limit=1000)
        session = OracleSession([], [])
        h.configure_query(session, q)
        self.assertIn("vector_search_max_neighbors=1", session.calls[0][0])
        self.assertIn("vector_search_max_expansion_postings=1000000", session.calls[0][0])
        h.args.max_neighbors = 500
        h.args.max_expansion_postings = None
        h.configure_query(session, q)
        self.assertIn("vector_search_max_neighbors=500", session.calls[1][0])
        self.assertNotIn("max_expansion_postings", session.calls[1][0])

    def test_overfetch_target_rejects_invalid_server_values(self):
        for value in ("0", "-1", "4294967296"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                args("--max-neighbors", value)

    def setUp(self):
        self.h = vf.Harness(args("--columns", "1", "--implementations", "IVF_AUX_TABLE"))
        self.h.args.scalar_oracle = "sql"  # Symbolic protocol-fixture vectors.
        self.q = replace(self.h.make_query(random.Random(1)), limit=10)
        self.exact = [row(1, 0.5), row(2, 1.0), row(3, 3.0)]

    def test_shared_sql_scalar_bug_is_detected(self):
        self.h.args.scalar_oracle = "python"
        q = replace(self.q, vector="[0,0,0]")
        encoded = struct.pack("<3f", 3, 4, 0).hex()
        good = [row(1, 5, vector=encoded)]
        self.h.capture(OracleSession(good, good), q)
        broken = [row(1, 6, vector=encoded)]
        with self.assertRaisesRegex(vf.Finding, "Python float32 oracle"):
            self.h.capture(OracleSession(broken, broken), q)

    def test_full_capture_and_repeat_uses_same_snapshot_and_point_reads(self):
        session = OracleSession(self.exact, [self.exact[0], self.exact[2]])
        baseline = self.h.capture(session, self.q)
        self.h.recheck(session, baseline)
        sqls = [sql for sql, _ in session.calls]
        self.assertTrue(any("IGNORE INDEX" in sql for sql in sqls))
        self.assertTrue(any("`id` IN (" in sql and "FORCE INDEX(PRIMARY)" in sql for sql in sqls))
        self.assertTrue(any(sql.endswith("LIMIT 4") for sql in sqls))
        self.assertFalse(any("COMMIT" in sql for sql in sqls))
        self.assertEqual(self.h.stats["repeat_checks"], 1)

    def test_full_probe_protocol_rejects_truncated_backend_results(self):
        q = replace(self.q, probes=self.h.args.lists, shape="plain")
        for broken in ([], self.exact[:-1]):
            with self.subTest(broken=broken), self.assertRaisesRegex(vf.Finding, "underfilled"):
                self.h.capture(OracleSession(self.exact, broken), q)
        self.h.capture(OracleSession(self.exact, self.exact), q)
        self.assertEqual(self.h.stats["unfiltered_cardinality_checks"], 1)

    def test_ann_phantom_after_concurrent_commit_is_detected(self):
        session = OracleSession(self.exact, [self.exact[0]])
        baseline = self.h.capture(session, self.q)
        session.ann_rows = [row(100, 0.25)]
        with self.assertRaisesRegex(vf.Finding, "invisible") as cm:
            self.h.recheck(session, baseline)
        self.assertIn("before", cm.exception.evidence)
        self.assertIn("exact", cm.exception.evidence)

    def test_ann_stale_version_after_update_is_detected(self):
        session = OracleSession(self.exact, [self.exact[0]])
        baseline = self.h.capture(session, self.q)
        session.ann_rows = [row(1, 0.5, revision=999)]
        with self.assertRaisesRegex(vf.Finding, "row version"):
            self.h.recheck(session, baseline)

    def test_ann_membership_drift_is_detected(self):
        session = OracleSession(self.exact, [self.exact[0]])
        baseline = self.h.capture(session, self.q)
        session.ann_rows = [self.exact[1]]
        with self.assertRaisesRegex(vf.Finding, "membership changed"):
            self.h.recheck(session, baseline)

    def test_diagnostic_candidates_keep_row_score_and_snapshot_checks(self):
        self.h.args.ann_stability = "diagnostic"
        session = OracleSession(self.exact, [self.exact[0]])
        baseline = self.h.capture(session, self.q)
        session.ann_rows = self.exact[1:]
        self.h.recheck(session, baseline)
        self.assertEqual(self.h.stats["ann_candidate_changes"], 1)
        for broken in ([row(100, 0.5)], [row(1, 0.5, revision=99)],
                       [row(1, 0.500000001)], list(reversed(self.exact))):
            session.ann_rows = broken
            with self.subTest(broken=broken), self.assertRaises(vf.Finding):
                self.h.recheck(session, baseline)
        session.ann_rows = self.exact[1:]
        session.exact_rows = self.exact + [row(4, 4)]
        with self.assertRaisesRegex(vf.Finding, "membership changed"):
            self.h.recheck(session, baseline)
        session.exact_rows = self.exact
        with self.assertRaisesRegex(vf.Finding, "underfilled"):
            self.h.capture(session, replace(self.q, probes=self.h.args.lists, shape="plain"))

    def test_primary_snapshot_drift_is_detected_even_if_ann_stays_same(self):
        session = OracleSession(self.exact, [self.exact[0]])
        baseline = self.h.capture(session, self.q)
        session.exact_rows = self.exact + [row(4, 4)]
        with self.assertRaisesRegex(vf.Finding, "membership changed"):
            self.h.recheck(session, baseline)

    def test_plan_fallback_is_failure_by_default(self):
        session = OracleSession(self.exact, [], plan="Index scan on t using PRIMARY")
        with self.assertRaisesRegex(vf.Finding, "not exercised") as cm:
            self.h.capture(session, self.q)
        self.assertEqual(cm.exception.evidence["kind"], "coverage")

    def test_expected_index_name_cannot_be_only_a_prefix(self):
        session = OracleSession(self.exact, [], plan="Index distance scan using vf_0_ivf_aux_table_extra")
        with self.assertRaisesRegex(vf.Finding, "not exercised"):
            self.h.capture(session, self.q)

    def test_configurable_operator_pattern_preserves_index_check(self):
        self.h.args.plan_pattern = r"Experimental vector scan"
        session = OracleSession(self.exact, [self.exact[0]],
                                plan="Experimental vector scan on t using vf_0_ivf_aux_table")
        self.h.capture(session, self.q)
        self.assertEqual(self.h.stats["plan_index:vf_0_ivf_aux_table"], 1)

    def test_exact_vector_access_is_a_coverage_failure(self):
        class BadOraclePlan(OracleSession):
            def query(self, sql, params=()):
                if sql.startswith("EXPLAIN") and "IGNORE INDEX" in sql:
                    return [("Index distance scan on t using vf_0_ivf_aux_table",)]
                return super().query(sql, params)
        with self.assertRaisesRegex(vf.Finding, "Exact oracle plan"):
            self.h.capture(BadOraclePlan(self.exact, []), self.q)

    def test_repeat_values_are_exact_by_default(self):
        session = OracleSession(self.exact, [self.exact[0]])
        baseline = self.h.capture(session, self.q)
        session.ann_rows = [row(1, 0.500000001)]
        with self.assertRaisesRegex(vf.Finding, "values changed"):
            self.h.recheck(session, baseline)
        self.h.args.repeatability = "tolerant"
        self.h.recheck(session, baseline)

    def test_repeat_tie_order_is_exact_by_default(self):
        exact = [row(1, 1.0), row(2, 1.0)]
        session = OracleSession(exact, exact)
        baseline = self.h.capture(session, self.q)
        session.ann_rows = list(reversed(exact))
        with self.assertRaisesRegex(vf.Finding, "order changed"):
            self.h.recheck(session, baseline)
        self.h.args.repeatability = "tolerant"
        self.h.recheck(session, baseline)

    def test_sql_tie_option_does_not_relax_complete_snapshot(self):
        exact = [row(1, 1.0), row(2, 1.0), row(3, 1.0)]
        session = OracleSession(exact, exact[:1])
        baseline = self.h.capture(session, self.q)
        session.ann_rows = exact[1:2]
        with self.assertRaisesRegex(vf.Finding, "membership changed"):
            self.h.recheck(session, baseline)
        self.h.args.allow_tie_replacement = True
        self.h.recheck(session, baseline)
        session.exact_rows = exact[:2]
        with self.assertRaisesRegex(vf.Finding, "membership changed"):
            self.h.recheck(session, baseline)

    def test_contradictory_tie_options_are_rejected(self):
        with self.assertRaisesRegex(ValueError, "mutually exclusive"):
            args("--strict-ties", "--allow-tie-replacement")

    def test_successful_results_are_hashed_with_opt_in_full_ann_rows(self):
        session = OracleSession(self.exact, [self.exact[0]])
        self.h.capture(session, self.q)
        event = [values for event, values in session.log.events if event == "ann_result"][-1]
        self.assertIn("sha256", event)
        self.assertNotIn("rows", event)
        self.h.args.trace_results = "ann"
        self.h.capture(session, self.q)
        event = [values for event, values in session.log.events if event == "ann_result"][-1]
        self.assertEqual(event["rows"], [self.exact[0]])

    def test_payload_and_vector_updates_are_isolated(self):
        session = OracleSession(self.exact, [])
        self.h.dml(session, random.Random(1), "payload", forced_id=1)
        payload_sql = session.calls[-1][0]
        self.assertIn("`revision`=", payload_sql)
        self.assertNotIn("STRING_TO_VECTOR", payload_sql)
        self.h.dml(session, random.Random(1), "vector_update", forced_id=1)
        vector_sql = session.calls[-1][0]
        self.assertIn("STRING_TO_VECTOR", vector_sql)
        self.assertNotIn("`revision`=", vector_sql)
        self.assertNotIn("`label`=", vector_sql)

    def test_subset_updates_include_intermediate_column_counts(self):
        h = vf.Harness(args("--columns", "4"))
        session = OracleSession([], [])
        rng = random.Random(1)
        counts = set()
        for _ in range(30):
            h.dml(session, rng, "update_subset", forced_id=1)
            counts.add(session.calls[-1][0].count("STRING_TO_VECTOR"))
        self.assertTrue({1, 2, 3, 4}.issubset(counts))

    def test_record_plan_mode_marks_fallback_without_claiming_vector_coverage(self):
        self.h.args.plan_check = "record"
        session = OracleSession(self.exact, [], plan="Index scan on t using PRIMARY")
        self.h.capture(session, self.q)
        self.assertEqual(self.h.stats["plan_fallbacks"], 1)
        self.assertFalse(any(k.startswith("plan_index:") for k in self.h.stats))

    def test_empty_and_limit_zero_plans_need_not_access_index(self):
        session = OracleSession(self.exact, [], plan="Zero rows")
        self.h.capture(session, replace(self.q, limit=0))
        self.h.capture(session, replace(self.q, shape="empty"))

    def test_read_only_subset_does_not_run_hidden_mvcc_writes(self):
        self.h.args.weights = {"select": 1}
        with patch.object(vf, "Session", side_effect=AssertionError("Must stay offline")):
            self.h.mvcc()
        self.assertEqual(self.h.stats["mvcc_skipped_workload_subset"], 1)

    def test_cancellation_prevents_new_database_work(self):
        self.h.stop.set()
        session = OracleSession(self.exact, [])
        with self.assertRaises(vf.StopRequested):
            self.h.setup(session)
        with self.assertRaises(vf.StopRequested):
            self.h.capture(session, self.q)
        self.assertEqual(session.calls, [])

    def test_failure_report_handles_nonfinite_and_binary_data(self):
        with tempfile.TemporaryDirectory() as directory:
            self.h.out = Path(directory)
            try:
                raise vf.Finding("bad distance", row=row(1, math.nan))
            except vf.Finding as exc:
                with patch("sys.stderr"):
                    self.h.fail("synthetic", exc)
            report = json.loads((Path(directory) / "failure.json").read_text())
            self.assertEqual(report["evidence"]["row"][-1], {"nonfinite": "nan"})
            self.assertTrue(self.h.stop.is_set())


class WorkerRetryTests(unittest.TestCase):
    def test_deadlock_retries_a_whole_transaction_and_is_bounded(self):
        h = vf.Harness(args("--clients", "1", "--iterations", "1", "--tx-size", "1",
                            "--operations", "insert", "--savepoint-rate", "0"))

        class DeadlockOnce:
            def __init__(self, harness, name):
                self.log = MemoryLog()
                self.events = []
            def begin(self): self.events.append("begin")
            def rollback(self): self.events.append("rollback")
            def execute(self, sql, params=()): self.events.append(sql)
            def close(self): self.events.append("close")

        session = DeadlockOnce(h, "fake")
        calls = []
        def dml(s, rng, op):
            calls.append(op)
            if len(calls) == 1:
                raise RuntimeError(1213, "synthetic deadlock")
        with patch.object(vf, "Session", return_value=session), patch.object(h, "dml", side_effect=dml):
            h.worker(0, threading.Barrier(1))
        self.assertEqual(calls, ["insert", "insert"])
        self.assertEqual(session.events.count("begin"), 2)
        self.assertIn("rollback", session.events)
        self.assertEqual(h.stats["retry:1213"], 1)
        self.assertIsNone(h.failure)


class CoverageFlowTests(unittest.TestCase):
    class Session:
        def __init__(self):
            self.log = MemoryLog()
            self.events = []
        def begin(self): self.events.append("begin")
        def rollback(self): self.events.append("rollback")
        def execute(self, sql, params=()): self.events.append(sql)
        def close(self): self.events.append("close")

    def test_read_only_preflight_checks_every_matrix_index(self):
        h = vf.Harness(args("--operations", "select", "--metrics", "EUCLIDEAN,DOT", "--encodings", "flat,sq8"))
        session = self.Session()
        checked = []
        with patch.object(vf, "Session", return_value=session), patch.object(
                h, "check", side_effect=lambda s, rng, index=None: checked.append(index.name)):
            h.preflight()
        self.assertEqual(checked, [i.name for i in h.indexes])
        self.assertEqual(session.events, ["begin", "rollback", "close"])
        self.assertEqual(h.stats["preflight_indexes"], 8)

    def test_dml_only_and_explicitly_disabled_preflight_never_issue_selects(self):
        for configuration in (("--operations", "insert"), ("--skip-preflight",)):
            h = vf.Harness(args(*configuration))
            with patch.object(vf, "Session", side_effect=AssertionError("Unexpected connection")):
                h.preflight()
            self.assertEqual(h.stats["preflight_skipped"], 1)

    def test_every_index_checked_before_and_after_savepoint_rollback(self):
        h = vf.Harness(args("--clients", "1", "--readers", "0", "--iterations", "1", "--tx-size", "1",
                            "--operations", "payload:1,select:0.000000001", "--check-after-dml", "all",
                            "--read-after-write", "0", "--savepoint-rate", "1",
                            "--savepoint-rollback-rate", "1", "--rollback-rate", "1"))
        session = self.Session()
        with patch.object(vf, "Session", return_value=session), patch.object(
                h, "dml", side_effect=lambda s, rng, op: session.events.append(op)), patch.object(
                h, "check", side_effect=lambda s, rng, index=None: session.events.append(index.name)):
            h.worker(0, threading.Barrier(1))
        names = [i.name for i in h.indexes]
        self.assertEqual(session.events, ["begin", "SAVEPOINT vf_sp", "payload", *names,
                                         "ROLLBACK TO SAVEPOINT vf_sp", *names,
                                         "RELEASE SAVEPOINT vf_sp", "ROLLBACK", "close"])
        self.assertEqual(h.stats["read_own_writes_checks"], 2 * len(h.indexes))

    def test_exhaustive_mode_honors_dml_only_workload(self):
        h = vf.Harness(args("--operations", "insert", "--check-after-dml", "all"))
        with patch.object(h, "check", side_effect=AssertionError("Unexpected SELECT")):
            h.check_own_writes(self.Session(), random.Random(1))
            h.check_own_writes(self.Session(), random.Random(1), after_rollback=True)

    def test_zero_work_guard_and_intentional_deterministic_only_run(self):
        h = vf.Harness(args())
        with self.assertRaisesRegex(vf.Finding, "No random transaction"):
            h.validate_work_performed()
        h.stats["transactions"] = 1
        with self.assertRaisesRegex(vf.Finding, "No correctness query"):
            h.validate_work_performed()
        h.stats["validated_results"] = 1
        h.validate_work_performed()
        h = vf.Harness(args("--iterations", "0"))
        h.validate_work_performed()

    def test_exhaustive_mvcc_probes_every_list_and_requests_the_whole_snapshot(self):
        self.test_mvcc_isolated_mutations_and_writer_rollback_precede_commit(True)

    def test_own_delete_noop_is_not_counted_as_an_affected_row(self):
        self.test_mvcc_isolated_mutations_and_writer_rollback_precede_commit(True, 0)

    def test_mvcc_isolated_mutations_and_writer_rollback_precede_commit(self, exhaustive=False, affected=1):
        h = vf.Harness(args("--columns", "1", "--implementations", "IVF_AUX_TABLE", "--operations", "select,delete",
                            "--mvcc-rounds", "1", *(["--exhaustive-mvcc"] if exhaustive else [])))
        events = []
        class Session(self.Session):
            def __init__(self, harness, name):
                super().__init__()
                self.name = name
            def begin(self): events.append((self.name, "begin"))
            def rollback(self): events.append((self.name, "rollback"))
            def execute(self, sql, params=()):
                events.append((self.name, sql))
                return affected
            def query(self, sql, params=()): return [(1,)]
        def capture(s, q):
            if exhaustive:
                self.assertEqual((q.limit, q.probes, q.shape, q.where, q.params, q.path),
                                 (2, h.args.lists, "plain", "1=1", (), "force"))
            events.append((s.name, "capture"))
            return vf.Baseline(q, [row(1, 0)], [row(1, 0)])
        with patch.object(vf, "Session", Session), patch.object(h, "capture", side_effect=capture), patch.object(
                h, "recheck", side_effect=lambda s, b: events.append((s.name, "recheck"))), patch.object(
                h, "dml", side_effect=lambda s, rng, op, key: events.append((s.name, op))), patch("sys.stdout"):
            h.mvcc()
        own = []
        if exhaustive:
            own = [("mvcc-reader", "SAVEPOINT current_read"),
                   ("mvcc-reader", f"DELETE FROM {h.table} WHERE `id`=%s"),
                   ("mvcc-reader", "capture"),
                   ("mvcc-reader", "ROLLBACK TO SAVEPOINT current_read"),
                   ("mvcc-reader", "recheck")]
            self.assertEqual(h.stats["current_read_checks:delete"], 1)
            self.assertEqual(h.stats["current_read_rows:delete"], affected)
        self.assertEqual(events, [
            ("mvcc-reader", "begin"), ("mvcc-reader", "capture"),
            ("mvcc-writer", "begin"), ("mvcc-writer", "delete"), ("mvcc-reader", "recheck"),
            ("mvcc-writer", "rollback"), ("mvcc-reader", "recheck"),
            ("mvcc-writer", "begin"), ("mvcc-writer", "delete"), ("mvcc-writer", "COMMIT"),
            ("mvcc-reader", "recheck"), *own, ("mvcc-reader", "rollback"),
            ("mvcc-reader", "begin"), ("mvcc-reader", "capture"), ("mvcc-reader", "rollback")])


class TraceTests(unittest.TestCase):
    def test_concurrent_clients_share_one_contiguous_sequence(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shared = vf.EventLog(root / "events.jsonl")
            journals = [vf.Journal(root / f"client-{i}.jsonl", shared, str(i)) for i in range(4)]
            def emit(journal):
                for number in range(20):
                    journal.write("test", number=number)
            threads = [threading.Thread(target=emit, args=(j,)) for j in journals]
            for thread in threads: thread.start()
            for thread in threads: thread.join()
            for journal in journals: journal.close()
            shared.close()
            events = [json.loads(line) for line in (root / "events.jsonl").read_text().splitlines()]
            self.assertEqual([e["seq"] for e in events], list(range(1, 81)))
            for number in range(4):
                local = [json.loads(line) for line in (root / f"client-{number}.jsonl").read_text().splitlines()]
                self.assertEqual(local, [e for e in events if e["client"] == str(number)])

    def test_sql_start_is_flushed_before_driver_and_errors_reference_it(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shared = vf.EventLog(root / "events.jsonl")
            session = vf.Session.__new__(vf.Session)
            session.log = vf.Journal(root / "client.jsonl", shared, "client")
            class Cursor:
                def __enter__(self): return self
                def __exit__(self, *args): pass
                def execute(self, sql, params):
                    events = [json.loads(line) for line in (root / "events.jsonl").read_text().splitlines()]
                    if events[-1]["event"] != "sql_start" or events[-1]["sql"] != sql:
                        raise AssertionError("SQL was not durably logged before execution")
                    if sql == "BROKEN": raise RuntimeError("synthetic error")
                    return 1
                def fetchall(self): return ((1, b"raw-vector"),)
            class Connection:
                def cursor(self): return Cursor()
                def close(self): pass
            session.connection = Connection()
            self.assertEqual(session.execute("UPDATE t SET x=%s", (1,)), 1)
            self.assertEqual(session.query("SELECT x FROM t"), [(1, b"raw-vector")])
            with self.assertRaisesRegex(RuntimeError, "synthetic"):
                session.execute("BROKEN")
            session.close()
            shared.close()
            events = [json.loads(line) for line in (root / "events.jsonl").read_text().splitlines()]
            self.assertEqual([e["event"] for e in events],
                             ["sql_start", "sql_end", "sql_start", "sql_end", "sql_start", "sql_error"])
            self.assertEqual([events[n]["start"] for n in (1, 3, 5)], [1, 3, 5])
            self.assertEqual(len(events[3]["sha256"]), 64)


class CompositeKeyTests(unittest.TestCase):
    def test_old_snapshot_and_own_version_use_full_physical_key(self):
        h = vf.Harness(args("--primary-key", "composite"))
        rows = [(7, "old", 0, 0, b"v", 0.0), (7, "new", 0, 1, b"w", 1.0)]
        keyed = h.key_rows(rows)
        vf.validate_exact(keyed)
        vf.validate_subset(keyed, keyed, 2, 0, 0, full_count=True)
        with self.assertRaises(vf.Finding):
            vf.validate_subset(keyed, [keyed[0], keyed[0]], 2, 0, 0)
        with self.assertRaises(vf.Finding):
            vf.validate_exact(vf.Harness(args()).key_rows(rows))
        q = h.make_query(random.Random(11), h.indexes[0])
        sql, params = h.sql(q, "FORCE INDEX(PRIMARY)", 3, [(7, "old"), (7, "new")])
        self.assertIn("(`id`,`label`) IN ((%s,%s),(%s,%s))", sql)
        self.assertEqual(params, q.params + (7, "old", 7, "new"))

    def test_schema_marker_and_variable_lengths(self):
        normal = vf.Harness(args())
        h = vf.Harness(args("--primary-key", "composite"))
        self.assertNotEqual(normal.marker, h.marker)
        self.assertIn("PRIMARY KEY (`id`,`label`)", h.ddl()[0])
        self.assertIn("UNIQUE KEY `logical_id` (`id`)", h.ddl()[0])
        rng = random.Random(42)
        labels = {h.record(rng, 1)[1] for _ in range(100)}
        self.assertEqual(len({len(label) for label in labels}), 8)
        self.assertLessEqual(max(map(len, labels)), 32)

    def test_adoption_rejects_key_changes_even_with_same_marker(self):
        h = vf.Harness(args("--primary-key", "composite"))
        class Session:
            def __init__(self, ddl): self.ddl = ddl
            def query(self, sql): return [("t", self.ddl)]
        for key in ("PRIMARY KEY (`id`), UNIQUE KEY `logical_id` (`id`)",
                    "PRIMARY KEY (`id`,`label`)"):
            with self.subTest(key=key), self.assertRaises(ValueError):
                h.verify_table(Session(key + " COMMENT='" + h.marker + "'"))


if __name__ == "__main__":
    unittest.main()
