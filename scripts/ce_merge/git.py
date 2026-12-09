# Copyright (c) 2026, Oracle and/or its affiliates.
"""Inspect public Git objects without checking out or executing contributor code."""
import base64
import hashlib
import logging
import os
import signal
import subprocess
import tempfile
import time
from pathlib import Path

from .policy import Blocked, branch_name, check_content, require, sha


class MergeConflict(Blocked):
    """A content conflict, distinct from a missing object or failed Git command."""

    def __init__(self, paths):
        super().__init__("Content conflict requires a reviewed resolution")
        self.paths = paths


class PublicGraph:
    def __init__(self, policy, remote=None):
        self.policy = policy
        self.remote = remote or "https://github.com/" + policy["repository"] + ".git"
        cache = os.environ.get("CE_GIT_CACHE") if remote is None else None
        if cache:
            require(Path(cache).is_absolute(), "Git cache must use an absolute private filesystem path")
            Path(cache).mkdir(parents=True, exist_ok=True)
            marker = Path(cache) / "ce-cache-repository"
            if (Path(cache) / "HEAD").exists():
                require(marker.is_file() and marker.read_text() == policy["repository"],
                        "Cache is not dedicated to this public CE repository")
            else:
                marker.write_text(policy["repository"])
        self.temp = None if cache else tempfile.TemporaryDirectory(prefix="ce-graph-")
        self.path = cache or self.temp.name
        self.run("init", "--bare", ".")

    def __enter__(self):
        return self

    def __exit__(self, *args):
        if self.temp:
            self.temp.cleanup()

    def run(self, *args, input=None, token=None, commit_date=None):
        fetching = args[0] == "fetch"
        timeout = 600
        if fetching:
            try:
                timeout = int(os.environ.get("CE_GIT_FETCH_TIMEOUT", "3600"))
            except ValueError:
                raise Blocked("CE_GIT_FETCH_TIMEOUT must be a positive integer in seconds") from None
            require(timeout > 0, "CE_GIT_FETCH_TIMEOUT must be a positive integer in seconds")
            logging.info("Public Git fetch started (timeout: %s seconds)", timeout)
        started = time.monotonic()
        env = dict(os.environ, GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
                   GIT_TERMINAL_PROMPT="0", GIT_AUTHOR_NAME="CE Merge Coordinator",
                   GIT_AUTHOR_EMAIL="ce-merge@localhost", GIT_COMMITTER_NAME="CE Merge Coordinator",
                   GIT_COMMITTER_EMAIL="ce-merge@localhost", GIT_NO_REPLACE_OBJECTS="1")
        if commit_date is not None:
            env.update(GIT_AUTHOR_DATE=commit_date, GIT_COMMITTER_DATE=commit_date)
        if token:
            credentials = base64.b64encode(("x-access-token:" + token).encode()).decode()
            env.update(GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="http.https://github.com/.extraheader",
                       GIT_CONFIG_VALUE_0="AUTHORIZATION: basic " + credentials)
        # Terminate helpers as well as Git on timeout/interruption. Otherwise
        # inherited pipes can keep communicate() waiting past the deadline.
        with subprocess.Popen(["git", "-c", "core.hooksPath=/dev/null", *args], cwd=self.path,
                              env=env, stdin=subprocess.PIPE if input is not None else None,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              start_new_session=True) as process:
            try:
                stdout, _ = process.communicate(input, timeout=timeout)
            except BaseException as error:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                process.communicate()
                if fetching and isinstance(error, subprocess.TimeoutExpired):
                    message = (f"Public Git fetch timed out after {timeout} seconds; "
                               "check connectivity or increase CE_GIT_FETCH_TIMEOUT")
                    logging.warning(message)
                    raise Blocked(message) from None
                raise
        if process.returncode:
            if args[0] == "merge-tree" and process.returncode == 1:
                paths = stdout.decode("utf-8", errors="replace").split("\0")[1:]
                raise MergeConflict(list(dict.fromkeys(path for path in paths if path)))
            if fetching:
                logging.warning("Public Git fetch failed (exit code: %s)", process.returncode)
            raise Blocked("Git validation failed; inspect the operation privately")
        if fetching:
            logging.info("Public Git fetch completed in %.1f seconds", time.monotonic() - started)
        return stdout.decode("utf-8", errors="strict").strip()

    def fetch(self, refs):
        # FETCH_HEAD alone is overwritten on the next fetch and is not a durable
        # negotiation tip. Keep public source tips so Git can advertise cached
        # ancestry after restart instead of downloading the same history again.
        refspecs = [f'+{ref}:{self.cache_ref(ref)}' for ref in dict.fromkeys(refs)]
        require(refspecs, "Public fetch requires at least one source ref")
        self.run("fetch", "--atomic", "--no-tags", self.remote, *refspecs)

    @staticmethod
    def cache_ref(source):
        return "refs/ce-cache/" + hashlib.sha256(source.encode()).hexdigest()

    def ancestor(self, lower, higher):
        try:
            self.run("merge-base", "--is-ancestor", sha(lower), sha(higher))
            return True
        except Blocked:
            return False

    def tree(self, commit):
        return self.run("rev-parse", sha(commit) + "^{tree}")

    def parents(self, commit):
        return self.run("show", "-s", "--format=%P", sha(commit)).split()

    def paths(self, base, head):
        value = self.run("diff", "--name-only", "--no-renames", "-z", sha(base), sha(head))
        return [p for p in value.split("\0") if p]

    def inspect(self, base, head):
        self.run("merge-base", sha(base), sha(head))  # Reject unrelated history.
        commits = self.run("rev-list", sha(head), "--not", sha(base)).splitlines()
        require(len(commits) <= 10000, "Candidate history exceeds inspection limit")
        paths = self.paths(base, head)
        for commit in commits:
            changed = self.run("diff-tree", "--root", "-m", "--no-commit-id", "--name-only",
                               "--no-renames", "-r", "-z", sha(commit)).split("\0")
            message = self.run("show", "-s", "--format=%B%n%an%n%ae%n%cn%n%ce", sha(commit))
            check_content(changed, message, self.policy)
        check_content(paths, "", self.policy)
        return paths, commits

    def merge_tree(self, base, head):
        result = self.run("merge-tree", "--write-tree", "--name-only", "--no-messages",
                          "-z", sha(base), sha(head))
        return sha(result.split("\0", 1)[0])

    def commit(self, tree, parents, message):
        parents = [sha(parent) for parent in parents]
        # Recreate the same candidate on a later run so a reviewed resolution
        # can refer to its exact SHA even though it was never published.
        timestamps = self.run("show", "-s", "--format=%ct", *parents).splitlines()
        date = f"@{max(map(int, timestamps))} +0000"
        return self.run("commit-tree", sha(tree), "-p", parents[0], "-p", parents[1],
                        input=(message + "\n").encode(), commit_date=date)

    def push_candidates(self, steps, token):
        leases, refspecs = [], []
        for step in steps:
            ref = "refs/heads/" + branch_name(step["branch"])
            base, candidate = sha(step["base_sha"]), sha(step["after"])
            # An explicit lease pins the old tip and permits force updates.
            # Independently require a fast-forward before using it.
            require(self.ancestor(base, candidate), "Candidate would rewrite release history")
            leases.append(f"--force-with-lease={ref}:{base}")
            refspecs.append(f"{candidate}:{ref}")
        require(refspecs, "Atomic push requires at least one candidate")
        try:
            self.run("push", "--atomic", *leases, self.remote, *refspecs, token=token)
        except (Blocked, OSError, subprocess.TimeoutExpired):
            raise Blocked("Atomic push was not confirmed. Compare the remote branch tips with the "
                          "tested plan before starting a new integration.") from None

    def export_candidates(self, steps, path):
        path = Path(path).resolve()
        refs = []
        for i, step in enumerate(steps):
            ref = f"refs/ce-candidates/{i}"
            self.run("update-ref", ref, step["after"])
            refs.append(ref)
        temporary = str(path) + ".tmp"
        self.run("bundle", "create", temporary, *refs,
                 *["^" + step["base_sha"] for step in steps])
        with open(temporary, "rb") as stream:
            os.fsync(stream.fileno())
        os.replace(temporary, path)
        directory = os.open(Path(path).parent, os.O_RDONLY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)

    def restore_candidates(self, steps, path):
        self.fetch([step["base_sha"] for step in steps])
        self.run("fetch", "--no-tags", str(Path(path).resolve()),
                 *[f"refs/ce-candidates/{i}" for i in range(len(steps))])
