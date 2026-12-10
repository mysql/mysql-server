# Copyright (c) 2026, Oracle and/or its affiliates.
"""A single Actions run: prepare, test every version, then publish atomically."""
import argparse
import json
import os
import re
from pathlib import Path

from .git import MergeConflict, PublicGraph
from .github import GitHub, authorization_identity
from .policy import Blocked, require, load, sha


SUITES = {
    'replication': 'binlog,binlog_gtid,binlog_nogtid,clone,federated,group_replication,rpl,rpl_gtid,rpl_nogtid',
    'storage': 'encryption,innodb,innodb_fts,innodb_gis,innodb_undo,innodb_zip,parts',
    'core': 'auth_sec,collations,component_connection_control,component_keyring_file,connection_control,funcs_2,gcol,gis,information_schema,interactive_utilities,jdv,json,main,opt_trace,query_rewrite_plugins,x',
    'services': 'perfschema,router,secondary_engine,service_status_var_registration,service_sys_var_registration,service_udf_registration,sys_vars,sysschema,test_service_sql_api,test_services',
}


def source(github, policy, number, identity=None):
    pr = github.pull(number)
    require(pr['base']['repo']['full_name'] == policy['repository'], 'Wrong repository')
    require(pr['base']['ref'] in policy['branches'], 'Unsupported target branch')
    require(pr['state'] == 'open' and not pr['draft'],
            'Source PR is not in the expected state')
    require(identity is None or authorization_identity(pr) == identity, 'Source PR changed; start a new run')
    body = re.sub(r'<!--.*?-->', '', pr.get('body') or '', flags=re.S)
    require(not re.search(r'^\s*(?:Resolution-PR|Merge-Through|Merge-Reason|Upmerge[^:]*|Backport[^:]*):',
                          body, re.M | re.I), 'Remove obsolete merge metadata; this pipeline uses only the fixed branch chain')
    github.oca(pr)
    github.reviewed(pr, require_approval=False)
    return pr


def authorize(github, policy, event):
    require(os.environ['GITHUB_REPOSITORY'] == policy['repository'], 'Wrong workflow repository')
    require(event.get('action') == 'created' and event.get('issue', {}).get('pull_request'),
            'A new PR comment is required')
    comment = event['comment']
    body = comment['body'].strip()
    require(re.fullmatch(r'/integrate(?: #[1-9][0-9]{0,9})*', body),
            'Use /integrate or /integrate #<resolution-PR> on the original PR')
    resolutions = [int(word[1:]) for word in body.split()[1:]]
    require(len(resolutions) < len(policy['branches']) and len(set(resolutions)) == len(resolutions),
            'Specify at most one resolution PR per forward merge')
    live = github.repo(f'/issues/comments/{int(comment["id"])}')
    require(live['body'] == comment['body'] and live['created_at'] == live['updated_at']
            and live['created_at'] == comment['created_at'] and live['user']['id'] == comment['user']['id'],
            'Integration comment changed')
    require(live['issue_url'].endswith(f'/repos/{policy["repository"]}/issues/{event["issue"]["number"]}'),
            'Wrong PR comment')
    require(github.can_integrate(live['user']['login']), 'Only a collaborator with Write, Maintain, or Admin access may integrate')
    return int(event['issue']['number']), live['user']['login'], resolutions


def reviewed_resolution(github, policy, number):
    pr = github.pull(number)
    require(pr['base']['repo']['full_name'] == policy['repository'],
            f'Resolution PR #{number} targets another repository')
    require(pr['state'] == 'open' and not pr['draft'],
            f'Resolution PR #{number} must be open and ready for review')
    github.reviewed(pr, require_approval=False)
    return dict(number=number, branch=pr['base']['ref'], head=sha(pr['head']['sha']),
                identity=authorization_identity(pr))


def build_candidates(graph, github, number, head, steps, resolutions, directory):
    previous = head
    for index, step in enumerate(steps):
        branch, base = step['branch'], step['base_sha']
        resolution = resolutions.get(branch)
        graph.inspect(base, previous)
        try:
            tree = graph.merge_tree(base, previous)
        except MergeConflict as conflict:
            if not resolution or graph.parents(resolution['head']) != [base, previous]:
                details = (f'Merge conflict in `{branch}`. The first parent must be `{base}` '
                           f'and the second must be `{previous}`.\n\n')
                details += ''.join(f'    {json.dumps(path)}\n' for path in conflict.paths[:50])
                if index == 0:
                    details += '\nResolve the conflict on the original PR and rerun /integrate.'
                else:
                    graph.export_candidates(steps[:index], directory / 'conflict.bundle')
                    details += (
                        f'\nDownload the `merge-conflict` artifact and extract `conflict.bundle`. '
                        f'Fetch `refs/ce-candidates/{index - 1}` from the bundle. Start a temporary '
                        f'branch at `{base}`, merge `{previous}` into it, and open a resolution PR '
                        f'targeting `{branch}`. Then comment `/integrate #<resolution-PR>` '
                        'on the original PR and include any earlier resolution PRs.')
                if resolution:
                    details += f'\n\nResolution PR #{resolution["number"]} has different parents.'
                github.summary(details)
                raise Blocked(f'Conflict in {branch}; see the run summary for the exact merge inputs') from None
            candidate = resolution['head']
            tree = graph.tree(candidate)
        else:
            if resolution:
                raise Blocked(f'Resolution PR #{resolution["number"]} is unnecessary for {branch}')
            candidate = graph.commit(tree, [base, previous], f'CE integration #{number} into {branch}')
        graph.inspect(base, candidate)
        step.update(tree=tree, after=candidate)
        previous = candidate


def prepare(github, policy, number, directory, actor, resolution_numbers=()):
    pr = source(github, policy, number)
    chain = policy['branches']
    affected = chain[chain.index(pr['base']['ref']):]
    resolutions = {}
    for resolution_number in resolution_numbers:
        resolution = reviewed_resolution(github, policy, resolution_number)
        branch = resolution['branch']
        require(branch in affected[1:] and branch not in resolutions,
                f'Resolution PR #{resolution_number} must target a distinct later branch')
        resolutions[branch] = resolution
    pr_heads = {number: pr['head']['sha']}
    pr_heads.update((resolution['number'], resolution['head']) for resolution in resolutions.values())
    with PublicGraph(policy) as graph:
        heads = {b: sha(github.branch(b)) for b in chain}
        refs = {f'refs/pull/{pr_number}/head': head for pr_number, head in pr_heads.items()}
        graph.fetch([*heads.values(), *refs])
        for ref, head in refs.items():
            require(graph.run('rev-parse', graph.cache_ref(ref)) == head, 'A PR changed while preparing')
        for lower, higher in zip(chain, chain[1:]):
            require(graph.ancestor(heads[lower], heads[higher]), 'Version branches need forward merging first')
        steps = [{'branch': b, 'base_sha': heads[b]} for b in affected]
        build_candidates(graph, github, number, pr['head']['sha'], steps, resolutions, directory)
        require(steps[0]['tree'] != graph.tree(steps[0]['base_sha']), 'Source has no changes')
        graph.export_candidates(steps, directory / 'candidates.bundle')
    for step in steps:
        step['suites'] = policy.get('ci_suites', {}).get(step['branch'], SUITES)
    plan = dict(pr=number, actor=actor, identity=authorization_identity(pr), head=pr['head']['sha'],
                steps=steps, resolutions=list(resolutions.values()))
    (directory / 'plan.json').write_text(json.dumps(plan, indent=2))
    return steps


def publish(github, policy, plan, directory):
    require(github.can_integrate(plan['actor']), 'Integration maintainer no longer has access')
    pr = source(github, policy, plan['pr'], plan['identity'])
    chain = policy['branches']
    steps = plan['steps']
    require([step['branch'] for step in steps] == chain[chain.index(pr['base']['ref']):],
            'Test plan does not match the release branches')
    require(plan['head'] == pr['head']['sha'], 'Test plan does not match the source PR head')
    with PublicGraph(policy) as graph:
        graph.restore_candidates(steps, directory / 'candidates.bundle')
        previous = plan['head']
        for step in steps:
            base, candidate = step['base_sha'], step['after']
            require(graph.parents(candidate) == [base, previous]
                    and graph.tree(candidate) == step['tree'],
                    'Candidate differs from the tested merge plan')
            previous = candidate
        source(github, policy, plan['pr'], plan['identity'])
        candidates = {step['branch']: step['after'] for step in steps[1:]}
        for resolution in plan['resolutions']:
            require(candidates.get(resolution['branch']) == resolution['head']
                    and reviewed_resolution(github, policy, resolution['number']) == resolution,
                    f'Resolution PR #{resolution["number"]} changed; start a new run')
        require(github.can_integrate(plan['actor']), 'Integration maintainer no longer has access')
        require(all(github.branch(step['branch']) == step['base_sha'] for step in steps),
                'A target moved during testing; rerun the whole pipeline')
        graph.push_candidates(steps, github.token())

    links = [f'- `{step["branch"]}` [`{step["after"][:12]}`]'
             f'(https://github.com/{policy["repository"]}/commit/{step["after"]})' for step in steps]
    summary = 'Published all demo candidates in one atomic push. Version CI was skipped.\n\n' + '\n'.join(links)
    github.summary(summary)
    github.status(pr, 'Merge check', 'success', 'Demo only: version CI skipped; candidates published')
    github.comment(pr, 'publication', summary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('phase', choices=['prepare', 'publish'])
    parser.add_argument('--directory', default='pipeline')
    args = parser.parse_args()
    policy = load('.github/ce-merge-policy.json')
    github = GitHub(policy)
    github.verify_identity()
    directory = Path(args.directory)
    if args.phase == 'prepare':
        event = json.loads(Path(os.environ['GITHUB_EVENT_PATH']).read_text())
        number, actor, resolutions = authorize(github, policy, event)
        github.comment(github.pull(number), 'pipeline',
                       'Integration pipeline: ' + os.environ['GITHUB_SERVER_URL'] + '/'
                       + policy['repository'] + '/actions/runs/' + os.environ['GITHUB_RUN_ID']
                       + '\nDemo only: version CI is skipped. Review, conflicts, and moved-branch checks still apply.')
        directory.mkdir(parents=True, exist_ok=True)
        steps = prepare(github, policy, number, directory, actor, resolutions)
        with open(os.environ['GITHUB_OUTPUT'], 'a') as output:
            output.write('versions=' + json.dumps(steps) + '\n')
    else:
        publish(github, policy, json.loads((directory / 'plan.json').read_text()), directory)


if __name__ == '__main__':
    try:
        main()
    except Blocked as error:
        raise SystemExit(str(error)) from None
