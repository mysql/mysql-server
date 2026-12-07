#!/usr/bin/env python3
# Copyright (c) 2026, Oracle and/or its affiliates.
# Licensed under GPLv2; see the repository LICENSE file.
"""Run the Google/IVF_AUX_TABLE ANN comparison on a dedicated Linux host."""
import argparse
import base64
import io
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import tarfile
import time

from common import cases, parse_session_variables

HERE = Path(__file__).resolve().parent
FILES = ("common.py", "worker.py", "seeds.py", "report.py")

# JSON over stdin, never interpolate revisions, host paths or SQL into a shell.
REMOTE = r'''
import base64,io,json,os,pathlib,re,subprocess,sys,tarfile,time,uuid
a=json.load(sys.stdin)
if sys.version_info < (3,9):raise ValueError('Remote bootstrap requires Python >=3.9; use --bootstrap-python')
root=pathlib.Path(a['path'])
if not root.is_absolute() or root == pathlib.Path('/'):
 raise ValueError('Workspace must be an absolute non-root path')
root=root.resolve()
action=a['action']
if action=='configure':
 root.mkdir(parents=True,exist_ok=True)
 p=root/'site.json'
 if p.exists():raise ValueError('site.json exists; review/edit it explicitly rather than overwrite it')
 p.write_text(json.dumps(a['site'],indent=2)+'\n')
 print(json.dumps({'configured':str(p)}))
elif action=='start':
 if not (root/'site.json').is_file():raise ValueError('Configure this workspace first: bench.py configure --site my-site.json')
 site=json.loads((root/'site.json').read_text())
 ident=time.strftime('%Y%m%d-%H%M%S')+'-'+uuid.uuid4().hex[:8]
 run=root/'runs'/ident
 run.mkdir(parents=True)
 (run/'site.json').write_text(json.dumps(site,indent=2)+'\n')
 (run/'request.json').write_text(json.dumps(a['request'],indent=2)+'\n')
 for name,content in a['files'].items():
  if name not in ('common.py','worker.py','seeds.py','report.py'):raise ValueError(name)
  (run/name).write_bytes(base64.b64decode(content))
 with (run/'runner.log').open('xb') as log:
  p=subprocess.Popen([site.get('python','python3'),str(run/'worker.py'),str(root),str(run)],
       stdin=subprocess.DEVNULL,stdout=log,stderr=subprocess.STDOUT,
       start_new_session=True,close_fds=True)
 (run/'launch.json').write_text(json.dumps({'pid':p.pid,'run':ident}))
 print(json.dumps({'pid':p.pid,'run':ident,'path':str(run)}))
else:
 ident=a['run']
 if not re.fullmatch(r'[0-9]{8}-[0-9]{6}-[0-9a-f]{8}',ident):raise ValueError('Invalid run ID')
 run=root/'runs'/ident
 if action=='status':
  p=run/'status.json'
  status=json.loads(p.read_text()) if p.exists() else {'phase':'starting'}
  status['run']=ident
  if (run/'failure.txt').exists():status['failure']=(run/'failure.txt').read_text()[-12000:]
  launch=json.loads((run/'launch.json').read_text())
  try:
   cmd=pathlib.Path('/proc')/str(launch['pid'])/'cmdline'
   status['process_alive']=str(run/'worker.py').encode() in cmd.read_bytes()
  except OSError:status['process_alive']=False
  print(json.dumps(status))
 elif action=='fetch':
  if not (run/'complete.json').exists():raise ValueError('Run is not complete; use status for the failure')
  proof=json.loads((run/'complete.json').read_text())
  names=list(proof['files'])+['complete.json','summary.txt','summary.csv','summary.json','summary.html']
  blob=io.BytesIO()
  with tarfile.open(fileobj=blob,mode='w:gz') as archive:
   for name in names:
    p=run/name
    if p.is_symlink() or not p.resolve().is_relative_to(run.resolve()):raise ValueError(name)
    archive.add(p,arcname=name,recursive=False)
  sys.stdout.buffer.write(blob.getvalue())
 else:raise ValueError(action)
'''


def remote(args, payload):
    if args.host.startswith("-") or re.search(r"\s", args.host):
        raise ValueError("Invalid SSH host")
    payload = dict(payload, path=args.path)
    command = shlex.quote(args.bootstrap_python) + " -c " + shlex.quote(REMOTE)
    executable = Path(args.ssh).name.lower()
    options = ["-batch", "-T"] if executable in ("plink", "plink.exe") else ["-T", "-oBatchMode=yes"]
    result = subprocess.run([args.ssh, *options, args.host, command],
                            input=json.dumps(payload).encode(), stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, timeout=180)
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors="replace") + result.stdout.decode(errors="replace"))
    return result.stdout


def fetch(args, ident):
    dest = args.output / ident
    dest.mkdir(parents=True, exist_ok=False)
    data = remote(args, dict(action="fetch", run=ident))
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        for member in archive:
            path = dest / member.name
            if (not member.isfile() or Path(member.name).is_absolute() or
                    not path.resolve().is_relative_to(dest.resolve())):
                raise RuntimeError("Unsafe evidence archive member")
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(archive.extractfile(member).read())
    from report import render
    print(render(dest))  # Reverify evidence hashes and recompute locally.
    print("\nHTML report:", (dest / "summary.html").resolve())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("configure", "run", "status", "fetch"))
    parser.add_argument("--host", required=True, help="SSH [user@]host; Linux benchmark host")
    parser.add_argument("--path", required=True, help="Absolute remote workspace")
    parser.add_argument("--ssh", default="ssh", help="OpenSSH or path to PuTTY plink.exe")
    parser.add_argument("--bootstrap-python", default="python3", help="Remote Python >=3.9")
    parser.add_argument("--site", type=Path, help="One-time configuration JSON")
    parser.add_argument("--google", help="Google Git commit/ref, resolved in the configured repository")
    parser.add_argument("--two-ivfs", help="Integrated Git commit/ref")
    parser.add_argument("--run", dest="run_id", help="Run ID for status/fetch")
    parser.add_argument("--output", type=Path, default=Path("vector-benchmark-results"))
    parser.add_argument("--detach", action="store_true", help="Continue remotely across disconnect/reboot")
    seeds = parser.add_mutually_exclusive_group()
    seeds.add_argument("--regenerate-seed", "--regenarate-seed", action="store_true")
    seeds.add_argument("--reuse-seed", action="store_true")
    parser.add_argument("--rows", type=int, default=1000000)
    parser.add_argument("--dimensions", type=int, default=768)
    parser.add_argument("--lists", type=int, default=5000)
    parser.add_argument("--random-seed", type=int, default=20261109)
    parser.add_argument("--buffer-pool-gib", type=float, default=12)
    parser.add_argument("--blocks", type=int, default=3)
    parser.add_argument("--query-count", type=int, default=16)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--heap-matched", action="store_true",
                        help="Add non-expanding filtered/join controls with IVF_AUX_TABLE heap cap=LIMIT")
    parser.add_argument("--session", action="append", default=[], metavar="NAME=VALUE",
                        help="Session sysvar for both backends; repeatable, literal values only")
    parser.add_argument("--google-session", action="append", default=[], metavar="NAME=VALUE",
                        help="Google session sysvar; overrides --session for this backend")
    parser.add_argument("--two-ivfs-session", action="append", default=[], metavar="NAME=VALUE",
                        help="IVF_AUX_TABLE session sysvar; overrides --session for this backend")
    parser.add_argument("--cases", help="Comma-separated case IDs: 0..77, or 0..104 with --heap-matched")
    args = parser.parse_args()
    if args.action == "configure":
        if not args.site:
            parser.error("configure needs --site")
        print(remote(args, dict(action="configure", site=json.loads(args.site.read_text()))).decode())
        return
    if args.action in ("status", "fetch"):
        if not args.run_id:
            parser.error("status/fetch needs --run")
        if args.action == "fetch":
            fetch(args, args.run_id)
        else:
            print(remote(args, dict(action="status", run=args.run_id)).decode())
        return
    if not args.google or not args.two_ivfs:
        parser.error("run needs --google and --two-ivfs")
    if any(v <= 0 for v in (args.rows, args.dimensions, args.lists, args.blocks,
                            args.query_count, args.repeats, args.buffer_pool_gib)):
        parser.error("Sizes and repetitions must be positive")
    if args.query_count > 16:
        parser.error("This workload has 16 query vectors; use --query-count <=16")
    if args.buffer_pool_gib*1024 % 128 != 0:
        parser.error("Buffer pool must be a multiple of 128 MiB")
    try:
        case_ids = list(map(int, args.cases.split(","))) if args.cases is not None else None
        sessions = dict(common=parse_session_variables(args.session),
                        google=parse_session_variables(args.google_session),
                        two_ivfs=parse_session_variables(args.two_ivfs_session))
    except (ValueError, RuntimeError) as error:
        parser.error(str(error))
    max_case = len(cases(args.heap_matched)) - 1
    if case_ids is not None and (len(set(case_ids)) != len(case_ids) or
                                 any(i < 0 or i > max_case for i in case_ids)):
        parser.error(f"Case IDs must be distinct integers in 0..{max_case}")
    request = dict(google=args.google, two_ivfs=args.two_ivfs, rows=args.rows,
                   dimensions=args.dimensions, lists=args.lists, random_seed=args.random_seed,
                   buffer_pool_bytes=int(args.buffer_pool_gib*1024**3), blocks=args.blocks,
                   query_count=args.query_count, repeats=args.repeats, case_ids=case_ids,
                   heap_matched=args.heap_matched, session_variables=sessions,
                   seed_mode="regenerate" if args.regenerate_seed else "reuse" if args.reuse_seed else "auto")
    launch = json.loads(remote(args, dict(action="start", request=request,
                        files={name: base64.b64encode((HERE/name).read_bytes()).decode() for name in FILES})))
    print(json.dumps(launch), flush=True)
    if args.detach:
        return
    previous = None
    while True:
        state = json.loads(remote(args, dict(action="status", run=launch["run"])))
        description = {k: v for k, v in state.items() if k != "process_alive"}
        if description != previous:
            print(json.dumps(description), flush=True)
            previous = description
        if state["phase"] == "complete":
            fetch(args, launch["run"])
            return
        if state["phase"] == "failed" or not state["process_alive"]:
            raise RuntimeError("Remote run failed/stopped; evidence retained at " + launch["path"])
        time.sleep(10)


if __name__ == "__main__":
    main()
