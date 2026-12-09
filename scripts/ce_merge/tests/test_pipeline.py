# Copyright (c) 2026, Oracle and/or its affiliates.
"""Exercise the fixed pipeline against real disposable Git repositories."""
import copy
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from scripts.ce_merge.git import PublicGraph
from scripts.ce_merge.pipeline import prepare, publish
from scripts.ce_merge.policy import Blocked
from scripts.ce_merge.tests.fixtures import Repo, FakeGitHub, POLICY


class PipelineTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.repo = Repo(self.root / 'source')
        self.remote = self.root / 'remote.git'
        self.repo.git('branch', 'innovation')
        self.repo.git('clone', '--bare', str(self.repo.path), str(self.remote))
        self.repo.git('checkout', '-b', 'fix')
        self.head = self.repo.commit('fix.cc', 'int fix;\n')
        self.repo.git('push', str(self.remote), 'HEAD:refs/pull/1/head')
        self.policy = dict(POLICY, branches=['lts', 'innovation', 'trunk'])
        self.api = FakeGitHub(self)
        self.api.pulls[1]['title'] = 'Public fix'
        case = self

        class Graph(PublicGraph):
            def __init__(self, policy):
                super().__init__(policy, str(case.remote))

        graph = patch('scripts.ce_merge.pipeline.PublicGraph', Graph)
        graph.start()
        self.addCleanup(graph.stop)
        env = patch.dict(os.environ, GITHUB_RUN_ID='123')
        env.start()
        self.addCleanup(env.stop)
        self.directory = self.root / 'pipeline'
        self.directory.mkdir()

    def remote_git(self, *args):
        return subprocess.check_output(['git', '--git-dir', str(self.remote), *args], text=True).strip()

    def plan(self, *resolutions):
        prepare(self.api, self.policy, 1, self.directory, 'owner', resolutions)
        return json.loads((self.directory / 'plan.json').read_text())

    def test_prepare_changes_no_remote_branches_and_exports_testable_bundle(self):
        plan = self.plan()
        self.assertEqual(self.api.branch('lts'), self.repo.base)
        self.assertEqual(self.api.branch('trunk'), self.repo.base)
        self.assertEqual(self.api.branch('innovation'), self.repo.base)
        with PublicGraph(POLICY, str(self.remote)) as graph:
            graph.restore_candidates(plan['steps'], self.directory / 'candidates.bundle')
            for step in plan['steps']:
                self.assertEqual(graph.tree(step['after']), step['tree'])
                self.assertEqual(graph.parents(step['after'])[0], step['base_sha'])

    def test_prepare_exports_bundle_with_relative_output_directory(self):
        before = Path.cwd()
        try:
            os.chdir(self.root)
            prepare(self.api, self.policy, 1, Path('pipeline'), 'owner')
            self.assertTrue((self.directory / 'candidates.bundle').is_file())
            self.assertTrue((self.directory / 'plan.json').is_file())
        finally:
            os.chdir(before)

    def test_publish_updates_all_three_branches_to_the_tested_commits(self):
        plan = self.plan()
        publish(self.api, self.policy, plan, self.directory)
        previous = self.head
        for step in plan['steps']:
            actual = self.api.branch(step['branch'])
            self.assertEqual(actual, step['after'])
            self.assertEqual(self.remote_git('show', '-s', '--format=%P', actual).split(),
                             [self.repo.base, previous])
            self.assertEqual(self.remote_git('rev-parse', actual + '^{tree}'), step['tree'])
            previous = actual

    def test_moved_target_stops_before_first_merge(self):
        plan = self.plan()
        moved = self.repo.commit('other.cc', 'int other;\n')
        self.repo.git('push', str(self.remote), moved + ':trunk')
        with self.assertRaisesRegex(Blocked, 'target moved'):
            publish(self.api, self.policy, plan, self.directory)
        self.assertEqual(self.api.branch('lts'), self.repo.base)

    def test_changed_source_or_revoked_approval_stops_publication(self):
        plan = self.plan()
        for change in ('body', 'head', 'review', 'oca', 'maintainer'):
            self.api = FakeGitHub(self)
            if change == 'body':
                self.api.pulls[1]['body'] = 'Edited'
            elif change == 'head':
                self.api.pulls[1]['head']['sha'] = 'f' * 40
            elif change == 'review':
                self.api.approved = False
            elif change == 'oca':
                self.api.oca_ok = False
            else:
                self.api.authorized = False
            with self.subTest(change=change), self.assertRaises(Blocked):
                publish(self.api, self.policy, plan, self.directory)
            self.assertEqual(self.api.branch('lts'), self.repo.base)

    def test_branch_moving_after_preflight_rejects_the_entire_push(self):
        plan = self.plan()
        moved = self.repo.commit('other.cc', 'int other;\n')
        push = PublicGraph.push_candidates

        def move_then_push(graph, steps, token):
            self.repo.git('push', str(self.remote), moved + ':trunk')
            push(graph, steps, token)

        with patch.object(PublicGraph, 'push_candidates', move_then_push), self.assertRaisesRegex(
                Blocked, 'Atomic push was not confirmed'):
            publish(self.api, self.policy, plan, self.directory)
        self.assertEqual(self.api.branch('lts'), self.repo.base)
        self.assertEqual(self.api.branch('innovation'), self.repo.base)
        self.assertEqual(self.api.branch('trunk'), moved)

    def test_remote_rejecting_one_ref_leaves_every_ref_unchanged(self):
        plan = self.plan()
        hook = self.remote / 'hooks' / 'update'
        hook.write_text('#!/bin/sh\ntest "$1" != refs/heads/trunk\n')
        hook.chmod(0o755)
        with self.assertRaisesRegex(Blocked, 'Atomic push was not confirmed'):
            publish(self.api, self.policy, plan, self.directory)
        for branch in self.policy['branches']:
            self.assertEqual(self.api.branch(branch), self.repo.base)

    def test_conflict_stops_preparation_before_any_merge(self):
        self.repo.git('checkout', 'trunk')
        target = self.repo.commit('fix.cc', 'conflicting change\n')
        self.repo.git('push', str(self.remote), target + ':trunk')
        with patch.object(self.api, 'summary') as summary, self.assertRaisesRegex(Blocked, 'Conflict in trunk'):
            self.plan()
        self.assertIn('fix.cc', summary.call_args.args[0])
        self.assertEqual(self.api.branch('lts'), self.repo.base)
        self.assertTrue((self.directory / 'conflict.bundle').is_file())
        self.assertFalse((self.directory / 'plan.json').exists())

    def resolution_pull(self, reverse_parents=False):
        self.repo.git('checkout', 'innovation')
        target = self.repo.commit('fix.cc', 'later branch change\n')
        self.repo.git('push', str(self.remote), f'{target}:innovation', f'{target}:trunk')
        with self.assertRaisesRegex(Blocked, 'Conflict in innovation'):
            self.plan()

        incoming, resolved = self.open_resolution_pull(
            2, 'innovation', 0, 'int fix, later_branch_change;\n', reverse_parents)
        return incoming, resolved, target

    def open_resolution_pull(self, number, branch, candidate_index, content, reverse_parents=False):
        target = self.api.branch(branch)
        self.repo.git('fetch', str(self.directory / 'conflict.bundle'),
                      f'refs/ce-candidates/{candidate_index}')
        incoming = self.repo.git('rev-parse', 'FETCH_HEAD')
        self.repo.git('checkout', '-b', f'resolve-{branch}', target)
        with self.assertRaises(subprocess.CalledProcessError):
            self.repo.git('merge', '--no-edit', incoming)
        resolved = self.repo.commit('fix.cc', content)
        if reverse_parents:
            tree = self.repo.git('rev-parse', f'{resolved}^{{tree}}')
            resolved = self.repo.git('commit-tree', tree, '-p', incoming, '-p', target,
                                     input=b'Wrong parents\n')
        self.repo.git('push', str(self.remote), f'{resolved}:refs/pull/{number}/head')
        self.api.add_pull(number, resolved, branch, 'example/ce')
        return incoming, resolved

    def test_two_forward_conflicts_require_both_reviews_before_atomic_publication(self):
        self.repo.git('checkout', 'innovation')
        innovation_tip = self.repo.commit('fix.cc', 'int innovation;\n')
        self.repo.git('checkout', 'trunk')
        self.repo.git('merge', '--ff-only', 'innovation')
        trunk_tip = self.repo.commit('fix.cc', 'int trunk;\n')
        self.repo.git('push', str(self.remote), f'{innovation_tip}:innovation', f'{trunk_tip}:trunk')
        branches = self.policy['branches']
        original_tips = [self.repo.base, innovation_tip, trunk_tip]

        def branch_tips():
            return [self.api.branch(branch) for branch in branches]

        with self.assertRaisesRegex(Blocked, 'Conflict in innovation'):
            self.plan()
        self.assertEqual(branch_tips(), original_tips)
        lts_candidate, innovation_resolution = self.open_resolution_pull(
            2, 'innovation', 0, 'int fix, innovation;\n')
        self.api.missing_review.add(2)
        with self.assertRaisesRegex(Blocked, 'Missing current maintainer review'):
            self.plan(2)
        self.assertEqual(branch_tips(), original_tips)

        self.api.missing_review.remove(2)
        with self.assertRaisesRegex(Blocked, 'Conflict in trunk'):
            self.plan(2)
        self.assertEqual(branch_tips(), original_tips)
        trunk_incoming, trunk_resolution = self.open_resolution_pull(
            3, 'trunk', 1, 'int fix, innovation, trunk;\n')
        self.assertEqual(trunk_incoming, innovation_resolution)
        self.api.missing_review.add(3)
        with self.assertRaisesRegex(Blocked, 'Missing current maintainer review'):
            self.plan(2, 3)
        self.assertEqual(branch_tips(), original_tips)

        self.api.missing_review.remove(3)
        plan = self.plan(2, 3)
        candidates = [lts_candidate, innovation_resolution, trunk_resolution]
        self.assertEqual([step['branch'] for step in plan['steps']], branches)
        self.assertEqual([step['after'] for step in plan['steps']], candidates)
        self.assertEqual(branch_tips(), original_tips)

        with PublicGraph(self.policy, str(self.remote)) as graph:
            graph.restore_candidates(plan['steps'], self.directory / 'candidates.bundle')
            expected_content = ['int fix;', 'int fix, innovation;', 'int fix, innovation, trunk;']
            for step, content in zip(plan['steps'], expected_content):
                with self.subTest(branch=step['branch']):
                    self.assertEqual(graph.tree(step['after']), step['tree'])
                    self.assertEqual(graph.run('show', f'{step["after"]}:fix.cc'), content)
                    self.assertEqual(branch_tips(), original_tips)

        for number in (2, 3):
            with self.subTest(revoked_review=number):
                self.api.missing_review.add(number)
                with self.assertRaisesRegex(Blocked, 'Missing current maintainer review'):
                    publish(self.api, self.policy, plan, self.directory)
                self.assertEqual(branch_tips(), original_tips)
                self.api.missing_review.remove(number)

        publish(self.api, self.policy, plan, self.directory)
        self.assertEqual(branch_tips(), candidates)
        self.assertEqual(self.remote_git('show', '-s', '--format=%P', innovation_resolution).split(),
                         [innovation_tip, lts_candidate])
        self.assertEqual(self.remote_git('show', '-s', '--format=%P', trunk_resolution).split(),
                         [trunk_tip, innovation_resolution])

    def test_reviewed_resolution_is_used_in_the_tested_chain_and_atomically_published(self):
        incoming, resolved, target = self.resolution_pull()
        plan = self.plan(2)
        first, second, third = plan['steps']
        self.assertEqual(first['after'], incoming)
        self.assertEqual(second['after'], resolved)
        self.assertEqual([self.api.branch(branch) for branch in self.policy['branches']],
                         [self.repo.base, target, target])

        publish(self.api, self.policy, plan, self.directory)

        self.assertEqual([self.api.branch(branch) for branch in self.policy['branches']],
                         [incoming, resolved, third['after']])
        self.assertEqual(self.remote_git('show', '-s', '--format=%P', third['after']).split(),
                         [target, resolved])

    def test_resolution_with_wrong_parent_order_is_rejected(self):
        self.resolution_pull(reverse_parents=True)
        with patch.object(self.api, 'summary') as summary, self.assertRaisesRegex(Blocked, 'Conflict in innovation'):
            self.plan(2)
        self.assertIn('different parents', summary.call_args.args[0])

    def test_resolution_against_a_stale_base_is_rejected(self):
        self.resolution_pull()
        self.repo.git('checkout', 'innovation')
        moved = self.repo.commit('later.cc', 'int later;\n')
        self.repo.git('push', str(self.remote), f'{moved}:innovation', f'{moved}:trunk')
        with patch.object(self.api, 'summary') as summary, self.assertRaisesRegex(Blocked, 'Conflict in innovation'):
            self.plan(2)
        self.assertIn(moved, summary.call_args.args[0])
        self.assertIn('different parents', summary.call_args.args[0])

    def test_resolution_review_and_head_must_still_match_at_publication(self):
        _, resolved, target = self.resolution_pull()
        self.api.missing_review.add(2)
        with self.assertRaisesRegex(Blocked, 'Missing current maintainer review'):
            self.plan(2)
        self.api.missing_review.clear()
        plan = self.plan(2)

        self.api.missing_review.add(2)
        with self.assertRaisesRegex(Blocked, 'Missing current maintainer review'):
            publish(self.api, self.policy, plan, self.directory)
        self.api.missing_review.clear()
        self.api.pulls[2]['head']['sha'] = self.head
        with self.assertRaisesRegex(Blocked, 'Resolution PR #2 changed'):
            publish(self.api, self.policy, plan, self.directory)
        self.assertEqual([self.api.branch(branch) for branch in self.policy['branches']],
                         [self.repo.base, target, target])


class WorkflowTests(unittest.TestCase):
    def test_workflow_waits_for_all_version_tests_before_publishing(self):
        workflows = Path(__file__).resolve().parents[3] / '.github/workflows'
        workflow = (workflows / 'ce-merge.yml').read_text()
        tests, merge = workflow.split('\n  tests:\n', 1)[1].split('\n  merge:\n', 1)
        self.assertIn('version: ${{ fromJSON(needs.prepare.outputs.versions) }}', tests)
        self.assertIn('uses: ./.github/workflows/merge-version-tests.yml', tests)
        self.assertIn('candidate: ${{ matrix.version.after }}', tests)
        self.assertNotRegex(tests, r'(?m)^ +continue-on-error:')
        version_tests = (workflows / 'merge-version-tests.yml').read_text()
        self.assertNotRegex(version_tests, r'(?m)^ +continue-on-error:')
        self.assertRegex(merge, r'(?m)^    needs: \[prepare, tests\]$')
        self.assertNotRegex(merge, r'(?m)^ +if:')
        self.assertIn('python3 -m scripts.ce_merge.pipeline publish', merge)


class AuthorizationTests(unittest.TestCase):
    def test_only_live_unedited_maintainer_comments_authorize(self):
        from unittest.mock import MagicMock
        from scripts.ce_merge.pipeline import authorize
        comment = dict(id=1, body='/integrate', user=dict(id=2, login='owner'),
                       created_at='2026-11-03T10:00:00Z', updated_at='2026-11-03T10:00:00Z',
                       issue_url='https://api.github.com/repos/example/ce/issues/1')
        event = dict(action='created', comment=copy.deepcopy(comment),
                     issue=dict(number=1, pull_request=dict(url='test')))
        api = MagicMock()
        api.repo.return_value = comment
        api.can_integrate.return_value = True
        with patch.dict(os.environ, GITHUB_REPOSITORY='example/ce'):
            self.assertEqual(authorize(api, POLICY, event), (1, 'owner', []))
            event['comment']['body'] = comment['body'] = '/integrate #23'
            self.assertEqual(authorize(api, POLICY, event), (1, 'owner', [23]))
            event['comment']['body'] = comment['body'] = '/integrate #23 #24'
            three_versions = dict(POLICY, branches=['lts', 'innovation', 'trunk'])
            self.assertEqual(authorize(api, three_versions, event), (1, 'owner', [23, 24]))
            for invalid in ('/integrate 23', '/integrate #23 #23', '/integrate #0', '/integrate #23;'):
                event['comment']['body'] = comment['body'] = invalid
                with self.subTest(command=invalid), self.assertRaises(Blocked):
                    authorize(api, POLICY, event)
            event['comment']['body'] = comment['body'] = '/integrate'
            for change in ('permission', 'edited', 'author', 'issue', 'repository'):
                api.repo.return_value = copy.deepcopy(comment)
                api.can_integrate.return_value = change != 'permission'
                if change == 'edited':
                    api.repo.return_value['updated_at'] = '2026-11-03T10:00:01Z'
                elif change == 'author':
                    api.repo.return_value['user']['id'] = 99
                elif change == 'issue':
                    api.repo.return_value['issue_url'] += '2'
                with self.subTest(change=change), patch.dict(os.environ,
                        GITHUB_REPOSITORY='wrong/repo' if change == 'repository' else 'example/ce'), \
                        self.assertRaises(Blocked):
                    authorize(api, POLICY, event)
