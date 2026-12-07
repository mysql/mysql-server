#!/usr/bin/env python3
"""Run the two independent fuzzers against a validated branch checkpoint.

The controller promotes a new tip by atomically replacing the config after
building/testing it. Each bounded campaign rereads and verifies that config.
Create PAUSE or STOP in the artifact directory to yield the VM between campaigns.
Failures retain the datadir and stop; successful disposable datadirs are removed.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import time
import traceback


SEARCH_PROFILES = ('ordinary', 'capacity-off', 'capacity-on', 'overfetch',
                   'history', 'structural', 'restart', 'expansion')


def scheduled_case(number):
    """Pair optimizers without correlating them with another test dimension."""
    workloads = [('IVF_AUX_TABLE', 'EUCLIDEAN', 'sq8'), ('IVF_AUX_TABLE', 'COSINE', 'sq8'),
                 ('IVF_AUX_TABLE', 'DOT', 'sq8')]
    pair = number // 2
    case = (('vector_fuzzer', 'vector-fuzzer')[pair % 2],
            ('release', 'debug')[(pair // 2) % 2],
            workloads[(pair // 12) % len(workloads)],
            ('mixed', 'duplicates', 'zero', 'clustered', 'uniform')[(pair // 24) % 5],
            bool((pair // 120) % 2),
            ('composite', 'bigint')[(pair // (4 * len(SEARCH_PROFILES))) % 2])
    return case, SEARCH_PROFILES[(pair // 4) % len(SEARCH_PROFILES)], ('hypergraph', 'traditional')[number % 2]


def profile_args(args, profile, label):
    """Keep independent experimental dimensions explicit in provenance."""
    def set_option(key, value):
        args[args.index(key) + 1] = str(value)
    args += ['--filtered-completeness']
    if profile in ('capacity-off', 'capacity-on'):
        # Keep some LIMITs within N so this campaign also exercises the strict
        # full-probe cardinality oracle, alongside intentionally capped scans.
        for key, value in (('--lists', 1), ('--probes', '1'), ('--limits', '1,10,499,500,501,1000')):
            set_option(key, value)
        args += ['--max-neighbors', '10', '--max-expansion-postings',
                 '1000000' if profile == 'capacity-on' else '0']
    elif profile == 'overfetch':
        args += ['--max-neighbors', '500', '--max-expansion-postings', '1000000']
        set_option('--limits', '1,10,50')
    elif profile == 'expansion':
        # With 2048 rows and eight lists, these LIMITs exercise early stops,
        # the cached second group and continuation beyond it. Actual group
        # counts depend on training and filtering; MTR checks exact boundaries.
        args += ['--max-neighbors', '4096', '--max-expansion-postings', '1000000']
        set_option('--probes', '1,2,3,8')
        set_option('--limits', '1,250,750,4096')
    elif profile == 'structural':
        set_option('--primary-key', 'composite')
        args += ['--label-length', '600']
        # Retain metrics/encodings, change dimensions only.
        for n, arg in enumerate(args):
            if arg == '--column':
                name, _, metric, encoding = args[n + 1].split(':')
                args[n + 1] = ':'.join((name, '1024' if name == 'image' else '129', metric, encoding))
        if label == 'vector-fuzzer':
            args += ['--dml', 'update_all,delete']
    if profile == 'history' and label == 'vector-fuzzer':
        # These schedules pin old views and check every boundary themselves.
        # Other profiles exercise the older coordinated suite independently.
        args += ['--history-rounds', '2', '--lifecycle-rounds', '1', '--skip-coordinated']
    return args


def digest(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as f:
        for block in iter(lambda: f.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def save(path, value):
    tmp = path.with_suffix(path.suffix + '.tmp')
    tmp.write_text(json.dumps(value, indent=2) + '\n')
    tmp.replace(path)


def verify(config):
    assert len(config['revision']) == 40
    assert config['validated'] is True
    assert config['hashes']
    for path, expected in config['hashes'].items():
        assert digest(path) == expected, 'checkpoint changed: ' + path
    for build in config['builds'].values():
        assert str(Path(build) / 'bin/mysqld') in config['hashes']
    for name in ('vector_fuzzer', 'vector-fuzzer'):
        assert str(Path(config['fuzzers']) / name / 'vector_fuzzer.py') in config['hashes']


def run_fuzzer(args, log_path):
    with log_path.open('wb') as log:
        child = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            return child.wait(timeout=900)
        finally:
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGINT)
                try:
                    child.wait(timeout=60)
                except subprocess.TimeoutExpired:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait()


def ready(server, mysql):
    for _ in range(240):
        assert server.poll() is None, 'mysqld exited during startup'
        try:
            subprocess.check_output(mysql + ['-e', 'SELECT 1'], stderr=subprocess.DEVNULL, timeout=10)
            return
        except subprocess.CalledProcessError:
            time.sleep(.5)
    raise RuntimeError('server readiness timeout')


def campaign(config, work, data, case, seed, search_profile='ordinary', optimizer='hypergraph'):
    assert search_profile in SEARCH_PROFILES
    assert optimizer in ('hypergraph', 'traditional')
    label, flavor, workload, distribution, parallel, primary_key = case
    backend, metric, encoding = workload
    if label == 'vector-fuzzer' and distribution == 'duplicates':
        distribution = 'ties'
    build = Path(config['builds'][flavor])
    source = Path(config['source'])
    temp = work / 'tmp'
    temp.mkdir()
    socket = str(data.parent / ('ivf-%d.sock' % os.getpid()))
    assert len(socket.encode()) < 104, 'scratch socket path too long'
    options = ['--no-defaults', '--basedir=' + str(build),
               '--tmpdir=' + str(temp),
               '--datadir=' + str(data), '--socket=' + socket,
               '--pid-file=' + str(work / 'mysqld.pid'),
               '--log-error=' + str(work / 'mysqld.log'),
               '--lc-messages-dir=' + str(build / 'share'),
               '--character-sets-dir=' + str(source / 'share/charsets'),
               '--skip-networking', '--mysqlx=OFF', '--skip-log-bin',
               '--innodb-buffer-pool-size=256M', '--innodb-redo-log-capacity=64M',
               '--innodb-parallel-read-threads=4',
               '--vector-search-parallel=' + ('ON' if parallel else 'OFF')]
    mysql = [str(build / 'bin/mysql'), '--no-defaults', '-uroot', '--socket=' + socket]
    args = [config['python'], str(Path(config['fuzzers']) / label / 'vector_fuzzer.py')]
    if label == 'vector_fuzzer':
        args += ['all', '--unix-socket', socket, '--output', str(work / 'fuzzer'),
                 '--iterations', '20', '--tx-size', '2', '--mvcc-rounds', '10',
                 '--encoding', encoding, '--distance', metric, '--hold-ms', '5',
                 '--query-shapes', 'plain,bucket,range,label,empty',
                 '--check-after-dml', 'all', '--savepoint-rollback-rate', '1']
    else:
        args += ['--socket', socket, '--log-dir', str(work / 'fuzzer'),
                 '--transactions', '20', '--steps', '2', '--read-pause-ms', '5',
                 '--encodings', encoding, '--metrics', metric,
                 '--queries', 'plain,bucket,range,label,empty']
    args += ['--database', 'vf_test', '--table', 'campaign', '--records', '2048',
             '--columns', '2', '--implementations', backend, '--clients', '4',
             '--readers', '2', '--seed', str(seed), '--lists', '8',
             '--probes', '1,4,8', '--limits', '1,10,50', '--distribution', distribution,
             '--column', 'image:3:' + metric + ':' + encoding,
             '--column', 'text:7:' + metric + ':' + encoding,
             '--savepoint-rate', '0.5', '--exhaustive-mvcc', '--scalar-oracle', 'python',
             '--ann-stability', 'diagnostic', '--primary-key', primary_key]
    args += ['--optimizer', optimizer]
    args = profile_args(args, search_profile, label)
    save(work / 'provenance.json', dict(config=config, case=case, seed=seed,
                                      search_profile=search_profile, optimizer=optimizer,
                                      server_options=options, fuzzer_command=args))
    server = None
    with (work / 'server-console.log').open('wb') as console:
        try:
            subprocess.run([str(build / 'bin/mysqld')] + options + ['--initialize-insecure'],
                           stdout=console, stderr=subprocess.STDOUT, check=True, timeout=240)
            server = subprocess.Popen([str(build / 'bin/mysqld')] + options,
                                      stdout=console, stderr=subprocess.STDOUT)
            ready(server, mysql)
            subprocess.run(mysql + ['-e', 'CREATE DATABASE vf_test'], check=True)
            rc = run_fuzzer(args, work / 'fuzzer.log')
            summary = json.loads((work / 'fuzzer/summary.json').read_text())
            assert summary['optimizer'] == optimizer
            save(work / 'result.json', dict(exit=rc, summary=summary))
            assert rc == 0, 'fuzzer reported a failure'
            assert server.poll() is None, 'server crashed'
            stats, coverage = summary['stats'], summary['coverage']
            if search_profile != 'history' or label != 'vector-fuzzer':
                assert stats.get('exhaustive_mvcc_rounds', 0) > 0
            counts = stats if label == 'vector_fuzzer' else coverage
            assert counts.get('python_distance_rows', 0) > 0
            assert counts.get('unfiltered_cardinality_checks', 0) > 0
            assert not (coverage['unobserved_vector_indexes'] if label == 'vector_fuzzer'
                        else summary['unobserved_indexes'])
            assert stats.get('filtered_completeness_checks', 0) > 0
            if search_profile == 'history' and label == 'vector-fuzzer':
                assert stats.get('history_rounds', 0) == 2
                assert stats.get('lifecycle_rounds', 0) == 1
            if search_profile == 'restart':
                # Compare every committed base-row byte across clean shutdown.
                snapshot_sql = ('SELECT id,HEX(label),bucket,revision,HEX(image),HEX(text) '
                                'FROM vf_test.campaign FORCE INDEX(PRIMARY) ORDER BY id,label')
                def snapshot():
                    return hashlib.sha256(subprocess.check_output(
                        mysql + ['-B', '-N', '-e', snapshot_sql], timeout=120)).hexdigest()
                before = snapshot()
                subprocess.run([str(build / 'bin/mysqladmin'), '--no-defaults', '-uroot',
                                '--socket=' + socket, 'shutdown'], check=True, timeout=60)
                assert server.wait(timeout=120) == 0
                server = subprocess.Popen([str(build / 'bin/mysqld')] + options,
                                          stdout=console, stderr=subprocess.STDOUT)
                ready(server, mysql)
                after = snapshot()
                save(work / 'restart.json', dict(before=before, after=after, kind='clean shutdown'))
                assert before == after, 'committed base rows changed across restart'
                reopen = list(args)
                reopen.remove('--filtered-completeness')  # Old tables contain history.
                if label == 'vector_fuzzer':
                    reopen[2] = 'run'
                    reopen[reopen.index('--output') + 1] = str(work / 'reopen')
                else:
                    reopen += ['--mode', 'run']
                    reopen[reopen.index('--log-dir') + 1] = str(work / 'reopen')
                save(work / 'reopen-command.json', reopen)
                reopen_rc = run_fuzzer(reopen, work / 'reopen.log')
                reopened = json.loads((work / 'reopen/summary.json').read_text())
                assert reopened['optimizer'] == optimizer
                save(work / 'reopen-result.json', dict(exit=reopen_rc, summary=reopened))
                assert reopen_rc == 0 and server.poll() is None, 'reopened fuzzer failed'
                assert reopened['correctness_checks_performed']
                assert not (reopened['coverage']['unobserved_vector_indexes'] if label == 'vector_fuzzer'
                            else reopened['unobserved_indexes'])
        finally:
            if server is not None and server.poll() is None:
                try:
                    subprocess.run([str(build / 'bin/mysqladmin'), '--no-defaults', '-uroot',
                                    '--socket=' + socket, 'shutdown'], check=True, timeout=60)
                    assert server.wait(timeout=120) == 0
                finally:
                    if server.poll() is None:
                        server.terminate()
                        try:
                            server.wait(timeout=60)
                        except subprocess.TimeoutExpired:
                            server.kill()
                            server.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--config', type=Path, required=True)
    parser.add_argument('--artifacts', type=Path, required=True)
    parser.add_argument('--scratch', type=Path, required=True)
    parser.add_argument('--lock', type=Path, default=Path('/export/home/tmp/scratch/.remote-tools.lock'))
    parser.add_argument('--campaigns', type=int, default=0, help='0 runs continuously; positive values bound a smoke run')
    args = parser.parse_args()
    workspace = Path('/export/home/tmp/scratch').resolve()
    for path in (args.artifacts, args.scratch):
        assert workspace in path.resolve().parents, 'working artifacts must be below scratch'
    args.artifacts.mkdir(parents=True, exist_ok=True)
    args.scratch.mkdir(parents=True, exist_ok=True)
    scratch = args.scratch.resolve()
    assert scratch != Path('/') and scratch.stat().st_uid == os.getuid()
    with (args.artifacts / 'supervisor.lock').open('a') as single:
        fcntl.flock(single, fcntl.LOCK_EX | fcntl.LOCK_NB)
        save(args.artifacts / 'pid.json', dict(pid=os.getpid(), runner=digest(__file__)))
        # Cycle every dimension independently so both fuzzers/backends/builds
        # run early, rather than leaving a whole build until the end of a day.
        number = 0
        while args.campaigns == 0 or number < args.campaigns:
            if (args.artifacts / 'STOP').exists():
                break
            if (args.artifacts / 'PAUSE').exists():
                save(args.artifacts / 'status.json', dict(phase='paused', pid=os.getpid()))
                time.sleep(5)
                continue
            with args.lock.open('a') as operation:
                try:
                    fcntl.flock(operation, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    save(args.artifacts / 'status.json', dict(phase='waiting-operation-lock', pid=os.getpid()))
                    time.sleep(5)
                    continue
                config = json.loads(args.config.read_text())
                verify(config)
                assert shutil.disk_usage(str(scratch)).free > 4 * 1024**3
                for p in Path('/proc').glob('[0-9]*/cmdline'):
                    try:
                        cmd = p.read_bytes().split(b'\0')
                    except OSError:
                        continue
                    if cmd and cmd[0]:
                        assert Path(os.fsdecode(cmd[0])).name not in ('mysqld', 'mysqltest', 'ninja', 'ninja-build', 'perf', 'ctest')
                        assert not any(b'mysql-test-run.pl' in a for a in cmd)
                seed = time.time_ns() & 0x7fffffff
                # Run each scheduled configuration under both optimizers before
                # advancing the other dimensions. This avoids correlating an
                # optimizer with one fuzzer, backend, build or search profile.
                case, search_profile, optimizer = scheduled_case(number)
                tag = '%s-%d-%d' % (config['revision'][:12], time.time_ns(), number)
                work, data = args.artifacts / tag, scratch / tag
                work.mkdir(); data.mkdir()
                save(args.artifacts / 'status.json', dict(phase='campaign', pid=os.getpid(), path=str(work), case=case, search_profile=search_profile, optimizer=optimizer))
                try:
                    campaign(config, work, data, case, seed, search_profile, optimizer)
                    verify(config)
                except BaseException:
                    (work / 'failure.txt').write_text(traceback.format_exc())
                    save(args.artifacts / 'status.json', dict(phase='failed', pid=os.getpid(), path=str(work), datadir=str(data)))
                    raise
                # This fresh, successful campaign's datadir only. Evidence and
                # fuzzer SQL logs remain; no prior failed artifact is removed.
                assert data.resolve().parent == scratch and not data.is_symlink()
                shutil.rmtree(str(data))
                save(work / 'complete.json', dict(passed=True, disposable_datadir_removed=True))
                number += 1
            time.sleep(2)
        save(args.artifacts / 'status.json', dict(phase='stopped', pid=os.getpid()))


if __name__ == '__main__':
    try:
        main()
    except BaseException:
        # Also retain preflight failures (changed checkpoint, disk space, or
        # another server) before a per-campaign artifact directory exists.
        import sys
        if '--artifacts' in sys.argv:
            out = Path(sys.argv[sys.argv.index('--artifacts') + 1])
            if out.is_dir():
                (out / 'supervisor-failure.txt').write_text(traceback.format_exc())
        raise
