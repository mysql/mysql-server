# Copyright (c) 2026, Oracle and/or its affiliates.
# Licensed under GPLv2; see the repository LICENSE file.
import copy
import io
import tempfile
import unittest
from contextlib import redirect_stdout, redirect_stderr
from pathlib import Path
from unittest.mock import patch

import bench
from common import (apply_session_variables, cases, check_common, parse_session_variables,
                    query, search_controls, session_variables, trial_order, validate_rows, verify_files,
                    uses_approximate_fetch)
from report import summarize
from seeds import padding_plan, seed_policy


class BenchmarkTests(unittest.TestCase):
    def test_ann_syntax_for_old_and_new_integrated_revisions(self):
        self.assertFalse(uses_approximate_fetch(lambda text: ()))
        self.assertTrue(uses_approximate_fetch(lambda text: ((1,),)))
        for case in cases(True):
            legacy = query("two_ivfs", case)
            current = query("two_ivfs", case, approximate_fetch=True)
            suffix = f" LIMIT {case['limit']}"
            self.assertTrue(legacy.endswith(suffix))
            self.assertEqual(legacy[:-len(suffix)] +
                             f" FETCH APPROXIMATE FIRST {case['limit']} ROWS ONLY", current)
            self.assertEqual(query("google", case),
                             query("google", case, approximate_fetch=True))

    def test_workload(self):
        self.assertEqual(78, len(cases()))
        self.assertEqual(36, sum(not c["iterative"] for c in cases()))
        self.assertEqual([0, 1, 2], sorted(c["case"] for c in cases()[:3]))
        for c in cases():
            # Google declares VALID_RANGE(10, 1000) for this control.
            self.assertGreaterEqual(c["max_neighbors"], 10)
            self.assertLessEqual(c["max_neighbors"], 1000)
            self.assertIn("APPROX_DISTANCE", query("google", c))
            self.assertIn("VECTOR_DISTANCE", query("two_ivfs", c))
        self.assertIn("MOD(v.id,100)=0", query("two_ivfs", cases()[41]))

    def test_search_controls_keep_google_and_both_ivf_dialects(self):
        c = dict(iterative=True, probes=3, limit=1500, max_neighbors=1000)
        self.assertEqual(search_controls("google", c, 1000000, False), {
            "cloudsql_vector_iterative_filtering_max_neighbors": 1000,
            "cloudsql_vector_iterative_filtering": 1})
        current = search_controls("two_ivfs", c, 1000000, True)
        self.assertEqual(current, {"vector_search_probes": 3,
                                  "vector_search_max_neighbors": 1000,
                                  "vector_search_max_expansion_postings": 1000000})
        c["iterative"] = False
        self.assertEqual(search_controls("two_ivfs", c, 1000000, True)
                         ["vector_search_max_expansion_postings"], 0)
        self.assertEqual(search_controls("two_ivfs", c, 1000000, False)
                         ["vector_search_iterative_filtering"], 0)

    def test_rotations(self):
        for position in range(3):
            self.assertEqual(3, len({trial_order(b)[position] for b in range(3)}))

    def test_heap_matched_cases_keep_standard_ids_and_google_controls(self):
        standard, expanded = cases(), cases(True)
        self.assertEqual(standard, expanded[:78])
        self.assertEqual(105, len(expanded))
        self.assertEqual(list(range(105)), [c['case'] for c in expanded])
        for c in expanded[78:]:
            self.assertFalse(c['iterative'])
            self.assertNotEqual('plain', c['shape'])
            self.assertEqual('limit_matched', c['policy'])
            original = next(s for s in standard if all(s[k] == c[k] for k in
                            ('shape', 'iterative', 'probes', 'limit')))
            self.assertEqual(search_controls('google', original, 1000000, True),
                             search_controls('google', c, 1000000, True))
            self.assertEqual(c['limit'], search_controls('two_ivfs', c, 1000000, True)
                             ['vector_search_max_neighbors'])

    def test_session_overrides_and_literal_values(self):
        common = parse_session_variables(['SORT_BUFFER_SIZE=8388608', 'join_buffer_size=262144'])
        request = {'session_variables': dict(common=common, google={'sort_buffer_size': 4194304})}
        self.assertEqual(4194304, session_variables(request, 'google')['sort_buffer_size'])
        self.assertEqual(8388608, session_variables(request, 'two_ivfs')['sort_buffer_size'])
        self.assertEqual(262144, session_variables(request, 'google')['join_buffer_size'])
        for bad in (['x=1', 'X=2'], ['@@x=1'], ['x;SELECT 1=2'], ['x='], ['x'],
                    ['optimizer_switch=anything'], ['vector_search_max_neighbors=10']):
            with self.assertRaises(RuntimeError):
                parse_session_variables(bad)

    def test_session_readback_rejects_clamping_and_warnings(self):
        def fake(actual, warnings=()):
            def sql(statement, params=()):
                if statement.startswith('SET '):
                    self.assertEqual('SET SESSION sort_buffer_size=%s', statement)
                    self.assertEqual((8388608,), params)
                    return ()
                return warnings if statement == 'SHOW WARNINGS' else ((actual,),)
            return sql
        self.assertEqual({'sort_buffer_size': 8388608}, apply_session_variables(
            fake(8388608), {'sort_buffer_size': 8388608})['actual'])
        for sql in (fake(262144), fake(8388608, (('Warning', 1, 'adjusted'),))):
            with self.assertRaises(RuntimeError):
                apply_session_variables(sql, {'sort_buffer_size': 8388608})
        with self.assertRaises(RuntimeError):
            apply_session_variables(fake(1), {'sort_buffer_size=1': 8388608})

    def test_session_boolean_readback(self):
        def sql(statement, params=()):
            return ((1,),) if statement.startswith('SELECT') else ()
        self.assertEqual({'sql_notes': 1}, apply_session_variables(sql, {'sql_notes': 'ON'})['actual'])

    def test_cli_case_selection_and_session_options(self):
        args = ['bench.py', 'run', '--host', 'host', '--path', '/scratch/test',
                '--google', 'a', '--two-ivfs', 'b', '--detach']
        for extra in (['--cases', '77'], ['--heap-matched', '--cases', '21,93,104',
                       '--session', 'sort_buffer_size=8388608',
                       '--google-session', 'sort_buffer_size=4194304']):
            with patch('sys.argv', args + extra), patch('bench.remote', return_value=b'{}') as remote:
                with redirect_stdout(io.StringIO()):
                    bench.main()
                request = remote.call_args.args[1]['request']
                self.assertEqual(list(map(int, extra[extra.index('--cases')+1].split(','))), request['case_ids'])
                if '--heap-matched' in extra:
                    self.assertEqual(4194304, session_variables(request, 'google')['sort_buffer_size'])
                    self.assertEqual(8388608, session_variables(request, 'two_ivfs')['sort_buffer_size'])
        for selection in ('78', '104', '1,1', 'garbage', ''):
            with patch('sys.argv', args + ['--cases', selection]), patch('bench.remote') as remote:
                with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                    bench.main()
                remote.assert_not_called()

    def test_padding_aligns_all_counters(self):
        identities = {"google": dict(table=1063, index=153, space=2, dd=411),
                      "two_ivfs": dict(table=1064, index=154, space=2, dd=412)}
        planned = padding_plan(identities)
        finals = []
        for backend, v in identities.items():
            p = planned[backend]
            finals.append((v["table"]+len(p), v["index"]+sum(1+d["secondary"] for d in p),
                           v["space"]+sum(d["file_per_table"] for d in p), v["dd"]+len(p)))
        self.assertEqual(finals[0], finals[1])
        identities["two_ivfs"]["dd"] += 1
        with self.assertRaisesRegex(RuntimeError, "offsets differ"):
            padding_plan(identities)

    def test_seed_modes(self):
        commits = dict(google="a", two_ivfs="b")
        parameters = dict(rows=100, dimensions=8, lists=1, random_seed=42)
        seed = dict(commits=commits, parameters=parameters, recipe=1)
        self.assertIsNone(seed_policy([], commits, parameters, "auto"))
        self.assertIs(seed, seed_policy([seed], commits, parameters, "auto"))
        changed = dict(google="a", two_ivfs="c")
        with self.assertRaisesRegex(RuntimeError, "Choose"):
            seed_policy([seed], changed, parameters, "auto")
        self.assertIs(seed, seed_policy([seed], changed, parameters, "reuse"))
        self.assertIsNone(seed_policy([seed], commits, parameters, "regenerate"))
        with self.assertRaises(RuntimeError):
            seed_policy([seed], commits, dict(parameters, dimensions=9), "reuse")

    def samples(self):
        samples = []
        for block in range(3):
            for backend, optimizer in trial_order(block):
                for qid, rows in [("0", []), ("1", [[2]])]:
                    samples.append(dict(backend=backend, optimizer=optimizer, block=block,
                                        case=0, query_id=qid, repeat=0,
                                        pfs_seconds=2 if backend == "google" else 1,
                                        rows=rows, rows_examined=12))
        return samples

    def test_report_accounts_for_empty_queries(self):
        rows = summarize(self.samples(), cases()[:1], 3, ["0", "1"], 1)
        for row in rows:
            self.assertEqual(100, row["query_speed_gain_pct"])
            self.assertEqual(100, row["result_throughput_gain_pct"])
            self.assertEqual(.5, row["google_rows"])
            self.assertEqual(6, row["identical_ordered_result_pairs"])
            self.assertIsNone(row['google_spilled_queries'])

    def test_report_spills_budgets_and_set_equality(self):
        data = self.samples()
        for s in data:
            s.update(sort_buffer_size=8388608, sort_rows=2,
                     sort_merge_passes=1 if s['backend'] == 'google' else 0)
            s['rows'] = [[1], [2]] if s['backend'] == 'google' else [[2], [1]]
        r = summarize(data, cases()[:1], 3, ['0', '1'], 1)[0]
        self.assertEqual(6, r['google_spilled_queries'])
        self.assertEqual(0, r['ivf_aux_table_spilled_queries'])
        self.assertEqual(12, r['google_sort_rows'])
        self.assertEqual(8388608, r['ivf_aux_table_sort_buffer_size'])
        self.assertEqual(6, r['identical_result_set_pairs'])
        self.assertEqual(0, r['identical_ordered_result_pairs'])
        self.assertEqual([100, 100, 100], r['block_result_throughput_gains_pct'])
        data[0]['sort_buffer_size'] = 262144
        with self.assertRaisesRegex(RuntimeError, 'Sort budget changed'):
            summarize(data, cases()[:1], 3, ['0', '1'], 1)

    def test_report_underfill_is_not_equal_work(self):
        data = self.samples()
        for s in data:
            if s["backend"] != "google" and s["rows"]:
                s["rows"] = [[2], [4]]
        rows = summarize(data, cases()[:1], 3, ["0", "1"], 1)
        self.assertEqual(300, rows[0]["result_throughput_gain_pct"])
        self.assertEqual(3, rows[0]["equal_output_count_pairs"])

    def test_report_rejects_missing_duplicate_or_mismatched_pair(self):
        data = self.samples()
        for bad in (data[:-1], data + [data[0]]):
            with self.assertRaises(RuntimeError):
                summarize(bad, cases()[:1], 3, ["0", "1"], 1)
        data[0]["query_id"] = "wrong"
        with self.assertRaises(KeyError):
            summarize(data, cases()[:1], 3, ["0", "1"], 1)

    def test_no_result_throughput_claim_for_all_empty(self):
        data = self.samples()
        for s in data:
            s["rows"] = []
        self.assertIsNone(summarize(data, cases()[:1], 3, ["0", "1"], 1)[0]["result_throughput_gain_pct"])

    def test_reject_duplicate_result_and_predicate_violation(self):
        c = dict(limit=100, shape="join_even")
        validate_rows(c, [(2, 1), (2, 2)], 100)
        for bad in ([(2, 1), (2, 1)], [(3, 1)], [(102, 1)]):
            with self.assertRaises(RuntimeError):
                validate_rows(c, bad, 100)

    def test_reject_manifest_escape(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaises(RuntimeError):
                verify_files(directory, {"../escape": "irrelevant"})


if __name__ == "__main__":
    unittest.main()
