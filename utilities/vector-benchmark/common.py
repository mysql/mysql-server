# Copyright (c) 2026, Oracle and/or its affiliates.
# Licensed under GPLv2; see the repository LICENSE file.
"""Workload and evidence format shared by the launcher, worker and reporter."""
import hashlib
import itertools
import json
import re
from pathlib import Path


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def sha(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def save(path, value):
    path = Path(path)
    temp = path.with_suffix(path.suffix + ".tmp")
    temp.write_text(json.dumps(value, indent=2, default=str) + "\n", encoding="utf-8")
    temp.replace(path)


def cases(heap_matched=False):
    result = [dict(iterative=False, probes=p, limit=k, shape=s)
              for p, k, s in itertools.product(
                  (1, 3, 100), (1, 10, 100), ("plain", "even", "join", "join_even"))]
    result += [dict(iterative=True, probes=p, limit=k, shape=s)
               for p, k, s in itertools.product(
                   (1, 3, 100), (1, 10, 100), ("even", "join_even", "selective"))]
    # Plain queries also exercise expansion in IVF_AUX_TABLE. Google deliberately
    # retains its own policy: its iterative switch alone does not expand them.
    result += [dict(iterative=True, probes=p, limit=k, shape="plain")
               for p, k in itertools.product((1, 3, 100), (1, 10, 100))]
    # Keep the common request within Google's supported [10, 1000] range.
    result += [dict(iterative=True, probes=p, limit=k, shape="plain", max_neighbors=1000)
               for p, k in ((1, 150), (1, 250), (1, 1000), (3, 500), (3, 750), (3, 1500))]
    result = [dict(case=i, policy="current_default", integrated_max_neighbors=item.get("max_neighbors", 500),
                   **(dict(max_neighbors=500) | item)) for i, item in enumerate(result)]
    if heap_matched:
        for item in list(result):
            if not item["iterative"] and item["shape"] != "plain":
                result.append(dict(item, case=len(result), policy="limit_matched",
                                   integrated_max_neighbors=item["limit"]))
    return result


# These are controlled by the workload or measurement protocol, not session overrides.
MANAGED_SESSION_VARIABLES = {
    "optimizer_switch", "max_execution_time", "vector_search_probes",
    "vector_search_max_neighbors", "vector_search_max_expansion_postings",
    "vector_search_iterative_filtering", "vector_search_parallel",
    "cloudsql_vector_iterative_filtering_max_neighbors",
    "cloudsql_vector_iterative_filtering", "cloudsql_vector_parallel_search",
}


def parse_session_variables(assignments):
    """Parse literal NAME=VALUE settings. Values are bound parameters, never SQL."""
    settings = {}
    for assignment in assignments:
        name, separator, value = assignment.partition("=")
        name = name.strip().lower()
        value = value.strip()
        require(separator and re.fullmatch(r"[a-z][a-z0-9_]*", name),
                f"Expected session variable NAME=VALUE: {assignment}")
        require(name not in MANAGED_SESSION_VARIABLES,
                f"{name} is controlled by the benchmark scenarios")
        require(name not in settings, f"Duplicate session variable: {name}")
        require(value != "", f"Empty session value: {name}")
        # Byte sizes use integers, not SQL expressions such as 8*1024*1024.
        settings[name] = int(value) if re.fullmatch(r"[+-]?[0-9]+", value) else value
    return settings


def session_variables(request, backend):
    """Backend-specific settings override the shared settings."""
    settings = request.get("session_variables", {})
    return dict(settings.get("common", {}), **settings.get(backend, {}))


def apply_session_variables(sql, settings):
    """Apply settings before warmup; reject warnings, clamping or coercion."""
    actual = {}
    for name, expected in settings.items():
        # Revalidate the stored request before using a name as an SQL identifier.
        require(name in parse_session_variables([f"{name}={expected}"]),
                f"Invalid stored session variable name: {name}")
        sql(f"SET SESSION {name}=%s", (expected,))
        warnings = sql("SHOW WARNINGS")
        require(not warnings, f"Session setting {name} produced warnings: {warnings}")
        observed = sql(f"SELECT @@session.{name}")[0][0]
        def normalized(value):
            value = str(value)
            return {"on": "1", "off": "0"}.get(value.lower(), value)
        require(normalized(observed) == normalized(expected),
                f"Session setting changed or clamped: {name}={expected!r}, actual={observed!r}")
        actual[name] = observed
    return dict(requested=settings, actual=actual)


def search_controls(backend, case, population, expansion_allowance):
    """Map a scenario to each revision's controls, not identical stopping rules."""
    cap = case.get("max_neighbors", 500)
    if backend == "google":
        return {"cloudsql_vector_iterative_filtering_max_neighbors": cap,
                "cloudsql_vector_iterative_filtering": int(case["iterative"])}
    controls = {"vector_search_probes": case["probes"],
                "vector_search_max_neighbors": case.get("integrated_max_neighbors", cap)}
    if expansion_allowance:
        controls["vector_search_max_expansion_postings"] = population if case["iterative"] else 0
    else:
        controls["vector_search_iterative_filtering"] = int(case["iterative"])
    return controls


def uses_approximate_fetch(sql):
    """Detect the integrated syntax without assuming a particular commit ID.

    APPROXIMATE was introduced with FETCH APPROXIMATE. Plan checks and the ANN
    execution counter still verify that each measured query uses the index.
    """
    return bool(sql("SELECT 1 FROM information_schema.keywords WHERE WORD='APPROXIMATE'"))


def query(backend, case, approximate_fetch=False):
    text = "SELECT v.id" + (",j.pk" if case["shape"].startswith("join") else "")
    text += " FROM vectors v FORCE INDEX(vi)"
    if case["shape"].startswith("join"):
        text += " JOIN joined j ON j.a=v.id"
    if case["shape"] in ("even", "join_even"):
        text += " WHERE MOD(v.id,2)=0"
    if case["shape"] == "selective":
        text += " WHERE MOD(v.id,100)=0"
    distance = ("APPROX_DISTANCE(v.v,@q,'distance_measure=l2_squared,"
                f"num_leaves_to_search={case['probes']}')" if backend == "google"
                else "VECTOR_DISTANCE(v.v,@q,'EUCLIDEAN')")
    limit = (f" FETCH APPROXIMATE FIRST {case['limit']} ROWS ONLY"
             if backend != "google" and approximate_fetch else f" LIMIT {case['limit']}")
    return text + " ORDER BY " + distance + limit


def trial_order(block):
    # Rotation gives each implementation every position over three blocks.
    variants = [("google", "traditional"), ("two_ivfs", "traditional"),
                ("two_ivfs", "hypergraph")]
    shift = block % len(variants)
    return variants[shift:] + variants[:shift]


def validate_rows(case, rows, population):
    require(len(rows) <= case["limit"], "Result exceeds LIMIT")
    require(len(set(map(tuple, rows))) == len(rows), "Duplicate output row")
    require(all(1 <= row[0] <= population for row in rows), "Invalid base PK")
    if case["shape"] in ("even", "join_even", "selective"):
        divisor = 100 if case["shape"] == "selective" else 2
        require(all(row[0] % divisor == 0 for row in rows), "Predicate violated")
    if case["shape"] == "plain":
        require(bool(rows), "Plain ANN returned no rows")


def manifest(root):
    root = Path(root).resolve()
    files = {}
    for p in sorted(root.rglob("*")):
        require(not p.is_symlink(), f"Symlinks are not allowed in a seed: {p}")
        if p.is_file():
            files[p.relative_to(root).as_posix()] = sha(p)
    require(bool(files), f"Empty seed: {root}")
    return files


def verify_files(root, files, allow_symlinks=False):
    root = Path(root).resolve()
    for name, expected in files.items():
        p = root / name
        require(not Path(name).is_absolute() and p.resolve().is_relative_to(root),
                f"Manifest path escapes root: {name}")
        require((allow_symlinks or not p.is_symlink()) and sha(p) == expected, f"Hash mismatch: {p}")


def check_common(fixture):
    require(fixture.get("schema") == 1, "Unsupported fixture schema")
    require(fixture["rows"] > 0 and fixture["dimensions"] > 0, "Invalid fixture sizes")
    required = {"bench/vectors.ibd", "bench/joined.ibd"}
    common = fixture["common_files"]
    require(required <= set(common), "Missing shared base/join tables")
    require(any(n.startswith("bench/vector_index_") and n.endswith(".ibd")
                for n in common), "Missing shared auxiliary table")
    for name, digest in common.items():
        for backend in ("google", "two_ivfs"):
            require(fixture["seeds"][backend]["files"].get(name) == digest,
                    f"Nonidentical physical seed: {backend}/{name}")
