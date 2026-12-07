"""Campaign construction tests; never start a server."""
import unittest
import sys
if sys.platform == 'linux':
    from run_continuous import profile_args, SEARCH_PROFILES, scheduled_case


@unittest.skipUnless(sys.platform == 'linux', 'The process supervisor is Linux-only')
class ProfileTests(unittest.TestCase):
    def test_each_scheduled_configuration_runs_both_optimizers(self):
        for number in range(0, 960, 2):
            a, b = scheduled_case(number), scheduled_case(number + 1)
            self.assertEqual(a[:2], b[:2])
            self.assertEqual((a[2], b[2]), ('hypergraph', 'traditional'))
        first_eight = [scheduled_case(n) for n in range(8)]
        self.assertEqual({(c[0][0], c[0][1], c[2]) for c in first_eight},
                         {(f, b, o) for f in ('vector_fuzzer', 'vector-fuzzer')
                          for b in ('debug', 'release') for o in ('hypergraph', 'traditional')})

    def args(self):
        return ['--lists', '8', '--probes', '1,4,8', '--limits', '1,10,50',
                '--primary-key', 'bigint', '--column', 'image:3:EUCLIDEAN:flat',
                '--column', 'text:7:EUCLIDEAN:flat']

    def test_profiles_do_not_fix_the_primary_key_type(self):
        observed = {profile: set() for profile in SEARCH_PROFILES}
        for number in range(16 * len(SEARCH_PROFILES)):
            case, profile, _ = scheduled_case(number)
            observed[profile].add(case[5])
        for profile, keys in observed.items():
            self.assertEqual({'composite', 'bigint'}, keys, profile)

    def test_overfetch_really_has_capacity_above_limit(self):
        a = profile_args(self.args(), 'overfetch', 'vector_fuzzer')
        self.assertGreater(int(a[a.index('--max-neighbors') + 1]),
                           max(map(int, a[a.index('--limits') + 1].split(','))))
        self.assertEqual(a[a.index('--max-expansion-postings') + 1], '1000000')

    def test_capacity_profiles_check_both_full_and_capped_results(self):
        for profile in ('capacity-off', 'capacity-on'):
            a = profile_args(self.args(), profile, 'vector_fuzzer')
            cap = int(a[a.index('--max-neighbors') + 1])
            limits = list(map(int, a[a.index('--limits') + 1].split(',')))
            self.assertTrue(any(0 < k <= cap for k in limits))
            self.assertTrue(any(k > cap for k in limits))

    def test_expansion_profile_allows_scanning_past_two_groups(self):
        for label in ('vector_fuzzer', 'vector-fuzzer'):
            a = profile_args(self.args(), 'expansion', label)
            self.assertEqual(a[a.index('--max-expansion-postings') + 1], '1000000')
            self.assertEqual(a[a.index('--max-neighbors') + 1], '4096')
            self.assertEqual(a[a.index('--limits') + 1], '1,250,750,4096')
            self.assertEqual(a[a.index('--probes') + 1], '1,2,3,8')

    def test_structural_profile_reaches_wide_vectors_and_long_keys(self):
        a = profile_args(self.args(), 'structural', 'vector-fuzzer')
        self.assertIn('image:1024:EUCLIDEAN:flat', a)
        self.assertEqual(a[a.index('--label-length') + 1], '600')
        self.assertEqual(a[a.index('--primary-key') + 1], 'composite')

    def test_history_options_only_passed_to_implementing_fuzzer(self):
        self.assertIn('--history-rounds', profile_args(self.args(), 'history', 'vector-fuzzer'))
        self.assertNotIn('--history-rounds', profile_args(self.args(), 'history', 'vector_fuzzer'))
        for profile in SEARCH_PROFILES:
            self.assertIn('--filtered-completeness', profile_args(self.args(), profile, 'vector_fuzzer'))


if __name__ == '__main__':
    unittest.main()
