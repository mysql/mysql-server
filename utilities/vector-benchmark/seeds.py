# Copyright (c) 2026, Oracle and/or its affiliates.
# Licensed under GPLv2; see the repository LICENSE file.
"""Construct matched physical fixtures using ordinary DDL and cold file copies.

This is a controlled benchmark recipe, not general tablespace transport. Engine
and SDI identities, physical layouts and redo/transaction horizons must match.
If a revision changes that contract, stop rather than rewrite IDs or checksums.
"""
import csv
import gzip
import hashlib
import itertools
import json
import math
from pathlib import Path
import random
import re
import struct
import subprocess
import time

from common import check_common, manifest, require, save, sha, verify_files
from worker import Server, check_data, clean_clone, clone, output, space

RECIPE = 1


def props(text):
    return dict(item.split("=", 1) for item in text.split(";") if "=" in item)


def sdi(runtime, path):
    values = json.loads(output([Path(runtime["build"]) / "runtime_output_directory/ibd2sdi", path]))
    return [v for v in values if isinstance(v, dict) and "object" in v]


def table(items):
    return next(v["object"]["dd_object"] for v in items if v["type"] == 1)


def identity(items):
    t = table(items)
    primary = props(next(i for i in t["indexes"] if i["name"] == "PRIMARY")["se_private_data"])
    return dict(table=int(t["se_private_id"]), index=int(primary["id"]),
                space=int(primary["space_id"]), dd=next(v["id"] for v in items if v["type"] == 1))


def padding_plan(identities):
    """Align next object IDs with real tables/indexes, without editing a file.

    A file-per-table dummy consumes one table/DD/space ID and its index count.
    A system-tablespace dummy consumes table/DD/index IDs, but no new space ID.
    These operations cannot repair an unrelated DD-vs-engine offset; reject it.
    """
    require(len({v["dd"] - v["table"] for v in identities.values()}) == 1,
            "DD and InnoDB table-ID offsets differ; seed recipe needs review")
    target_space = max(v["space"] for v in identities.values())
    target_table = max(v["table"] + target_space - v["space"] for v in identities.values()) + 1
    for _ in range(100):
        target_index = max(v["index"] + target_table - v["table"] for v in identities.values())
        if all(target_index - v["index"] <= 64 * (target_table - v["table"])
               for v in identities.values()):
            break
        target_table += 1
    else:
        raise RuntimeError("Cannot align IDs with bounded padding")
    result = {}
    for backend, v in identities.items():
        n = target_table - v["table"]
        require(n <= 1000, "Unexpectedly large dictionary offset")
        extra = target_index - v["index"] - n
        counts = []
        for i in range(n):
            secondary = min(extra, 63)
            extra -= secondary
            counts.append(dict(file_per_table=i < target_space-v["space"], secondary=secondary))
        require(extra == 0, "Index padding overflow")
        result[backend] = counts
    return result


def physical(items):
    t = table(items)
    columns = [{k: c.get(k) for k in ("name", "type", "is_nullable", "is_unsigned",
               "char_length", "collation_id", "hidden", "ordinal_position")} for c in t["columns"]]
    indexes = []
    for index in t["indexes"]:
        private = props(index["se_private_data"])
        # The logical VECTOR index has no physical B-tree. Its algorithm enum
        # and DD representation legitimately differ; physical indexes must not.
        indexes.append(dict(name=index["name"], private={k: private[k] for k in
                            ("id", "root", "space_id", "table_id")},
                            elements=index["elements"] if private["root"] != "4294967295" else None))
    return dict(table_id=t["se_private_id"], columns=columns, indexes=indexes,
                row_format=t["row_format"], sdi_keys=sorted((v["type"], v["id"]) for v in items))


def check_model(google, integrated, parameters):
    a = next(i for i in table(google)["indexes"] if i["name"] == "vi")
    b = next(i for i in table(integrated)["indexes"] if i["name"] == "vi")
    ap, bp = props(a["se_private_data"]), props(b["se_private_data"])
    ao, bo = props(a["options"]), props(b["options"])
    require(ap["gcp_vector_tree_size"] == bp["ivf_aux_table_tree_size"],
            "Serialized model lengths differ; cannot borrow model with receiver metadata")
    require(ap["gcp_vector_sub_table_id"] == bp["ivf_aux_table_sub_table_id"], "Model owner differs")
    require(ao["gcp_quantizer"] == bo["encoding"] == "SQ8" and
            ao["gcp_distance_measure"] == "L2_SQUARED" and bo["distance"] == "EUCLIDEAN" and
            int(ao["gcp_num_partitions"]) == int(bo["lists"]) == parameters["lists"],
            "Model configuration differs")
    ac, bc = json.loads(ap["gcp_vector_index_config"]), json.loads(bp["ivf_aux_table_config"])
    for name, value in bc.items():
        require(ac.get(name) == value, f"Private model setting differs: {name}")


def horizon(server):
    text = server.sql("SHOW ENGINE INNODB STATUS")[0][2]
    return dict(trx=int(re.search(r"Trx id counter (\d+)", text)[1]),
                lsn=int(re.search(r"Log sequence number\s+(\d+)", text)[1]))


def generate(path, parameters, query_count):
    n, d, seed = (parameters[k] for k in ("rows", "dimensions", "random_seed"))
    rng = random.Random(seed)
    def vector():
        values = [rng.gauss(0, 1) for _ in range(d)]
        norm = math.sqrt(sum(x*x for x in values))
        # Persist float32 once, so both parsers receive the identical coordinates.
        return struct.unpack("<" + "f"*d, struct.pack("<" + "f"*d, *(x/norm for x in values)))
    sample = {}
    with gzip.open(path / "vectors.csv.gz", "wt", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        for i in range(1, n+1):
            values = vector()
            writer.writerow((i, json.dumps(values, separators=(",", ":"))))
            if i == 1 or i == n or i % max(1, n//100) == 0:
                sample[str(i)] = struct.pack("<" + "f"*d, *values).hex().upper()
            if i % 10000 == 0:
                space(path, 3)
    with gzip.open(path / "queries.csv.gz", "wt", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        for i in range(query_count):
            writer.writerow((i, json.dumps(vector(), separators=(",", ":"))))
    rng = random.Random(seed + 1)
    with gzip.open(path / "joined.csv.gz", "wt", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        for i in range(1, n+1):
            writer.writerow((i, rng.randint(1, n)))
    save(path / "data-samples.json", sample)
    return sample


def load(server, seed, parameters, samples):
    for filename, name, columns in [("vectors.csv.gz", "vectors", "(id,@v) SET v=STRING_TO_VECTOR(@v)"),
                                     ("joined.csv.gz", "joined", "(pk,a)")]:
        count = 0
        with gzip.open(seed / filename, "rb") as stream:
            while True:
                lines = list(itertools.islice(stream, 1000))
                if not lines:
                    break
                chunk = server.work / "tmp/input.csv"
                chunk.write_bytes(b"".join(lines))
                server.sql("LOAD DATA LOCAL INFILE %s INTO TABLE " + name +
                           " FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '\"' "
                           "ESCAPED BY '' LINES TERMINATED BY '\\n' " + columns, (str(chunk),))
                require(not server.sql("SHOW WARNINGS"), "Warnings loading fixture")
                chunk.unlink()
                count += len(lines)
                space(seed, 3)
        require(count == parameters["rows"], "Input row count mismatch")
    for key, value in samples.items():
        require(server.sql("SELECT HEX(v) FROM vectors WHERE id=%s", (int(key),)) == ((value,),),
                f"Float32 input changed at row {key}")
    server.sql("ANALYZE TABLE vectors,joined")


def seed_policy(existing, commits, parameters, mode):
    candidates = [f for f in existing if f.get("parameters") == parameters and f.get("recipe") == RECIPE]
    exact = [f for f in candidates if f["commits"] == commits]
    if mode == "regenerate":
        return None
    if exact:
        return exact[-1]
    if mode == "reuse":
        require(bool(candidates), "No compatible workload seed to reuse; use --regenerate-seed")
        return candidates[-1]
    require(not existing, "Seed commits/recipe/workload differ. Choose --reuse-seed or --regenerate-seed")
    return None


def create_seed(root, runtimes, commits, parameters, query_count, bp):
    seed = root / "seeds" / (time.strftime("%Y%m%d-%H%M%S") + "-" + str(time.time_ns()))
    seed.mkdir(parents=True)
    save(seed / "request.json", dict(commits=commits, parameters=parameters, recipe=RECIPE))
    socket = root / "bench.sock"
    identities = {}
    for backend in runtimes:
        work = seed / backend
        with Server(runtimes[backend], backend, work, socket, bp, initialize=True) as server:
            server.sql("CREATE DATABASE pad")
            server.sql("CREATE DATABASE bench")
            server.sql("CREATE TABLE pad.marker(id BIGINT PRIMARY KEY,a BIGINT,payload LONGBLOB) ENGINE=InnoDB")
        identities[backend] = identity(sdi(runtimes[backend], work / "data/pad/marker.ibd"))
    plan = padding_plan(identities)
    save(seed / "padding.json", dict(identities=identities, plan=plan))
    samples = generate(seed, parameters, max(16, query_count))
    donor_horizon = None
    for backend, runtime in runtimes.items():
        with Server(runtime, backend, seed / backend, socket, bp) as server:
            for i, dummy in enumerate(plan[backend]):
                keys = "".join(f",KEY k{j}(a)" for j in range(dummy["secondary"]))
                tablespace = "" if dummy["file_per_table"] else " TABLESPACE=innodb_system"
                server.sql(f"CREATE TABLE pad.p{i}(id BIGINT PRIMARY KEY,a BIGINT{keys}) ENGINE=InnoDB" + tablespace)
            server.sql("USE bench")
            column = f"VECTOR({parameters['dimensions']})" + (" USING VARBINARY" if backend == "google" else "")
            server.sql("CREATE TABLE vectors(id BIGINT PRIMARY KEY,v " + column + " NOT NULL) ENGINE=InnoDB")
            server.sql("CREATE TABLE joined(pk BIGINT AUTO_INCREMENT PRIMARY KEY,a BIGINT NOT NULL,KEY(a)) ENGINE=InnoDB")
            load(server, seed, parameters, samples)
            ddl = ("CREATE VECTOR INDEX vi ON vectors(v) USING TREE QUANTIZER=SQ8 "
                   f"DISTANCE_MEASURE=l2_squared NUM_LEAVES={parameters['lists']}" if backend == "google" else
                   f"CREATE VECTOR INDEX vi ON vectors(v) USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists={parameters['lists']})")
            server.sql(ddl)
            show = server.sql("SHOW CREATE TABLE vectors")
            save(seed / (backend + "-create.json"), dict(sql=ddl, show=show))
            # Google accepts explicit QUANTIZER=SQ8 but omits it from SHOW.
            # IVF_AUX_TABLE currently supports only SQ8 and publishes it in SHOW.
            if backend != "google":
                require("sq8" in str(show).lower(), "Expected SQ8 encoding")
            check_data(server, parameters)
            if backend == "google":
                donor_horizon = horizon(server)
    # Both source and receiver are now cleanly stopped. Compare every shared
    # physical tree and SDI key before touching the receiving copy.
    donor = seed / "google/data"
    receiver = seed / "two_ivfs/data"
    names = sorted(p.name for p in (donor / "bench").glob("*.ibd"))
    require(names == sorted(p.name for p in (receiver / "bench").glob("*.ibd")),
            "Auxiliary table identities differ")
    require(len(names) == 3, "Unexpected physical layout; recipe requires review")
    layouts = {}
    max_lsn = 0
    for name in names:
        a = sdi(runtimes["google"], donor / "bench" / name)
        b = sdi(runtimes["two_ivfs"], receiver / "bench" / name)
        require(physical(a) == physical(b), f"SDI/physical layout mismatch: {name}")
        if name == "vectors.ibd":
            check_model(a, b, parameters)
        layouts[name] = dict(google=a, two_ivfs=b)
        with (donor / "bench" / name).open("rb") as stream:
            for page in iter(lambda: stream.read(16384), b""):
                require(len(page) == 16384, "Unexpected page size")
                max_lsn = max(max_lsn, struct.unpack_from(">Q", page, 16)[0])
    save(seed / "layouts.json", layouts)
    with Server(runtimes["two_ivfs"], "two_ivfs", seed / "two_ivfs", socket, bp) as server:
        server.sql("INSERT INTO pad.marker VALUES(1,0,REPEAT('a',1048576))")
        for i in range(10000):
            now = horizon(server)
            if now["trx"] > donor_horizon["trx"] + 256 and now["lsn"] > max_lsn + 1048576:
                break
            server.sql("UPDATE pad.marker SET payload=REPEAT(%s,1048576) WHERE id=1", ("a" if i % 2 else "b",))
            space(seed, 3)
        else:
            raise RuntimeError("Could not advance receiver transaction/redo horizon")
        server.sql("DELETE FROM pad.marker")
        save(seed / "horizons.json", dict(donor=donor_horizon, receiver=now, max_page_lsn=max_lsn))
    common = {}
    for name in names:
        source, dest = donor / "bench" / name, receiver / "bench" / name
        temp = dest.with_suffix(".copy")
        subprocess.run(["cp", "--reflink=never", "--preserve=mode,timestamps", str(source), str(temp)], check=True)
        require(sha(temp) == sha(source), "Copy verification failed")
        temp.replace(dest)
        common["bench/" + name] = sha(source)
    # Flush both copied data and the renames before any compatibility startup.
    subprocess.run(["sync"], check=True)
    fixture = dict(schema=1, recipe=RECIPE, commits=commits, parameters=parameters, **parameters,
                   runtimes={k: dict(binary_sha256=sha(Path(v["build"]) / "runtime_output_directory/mysqld"),
                                     configuration=v.get("config")) for k, v in runtimes.items()},
                   generator_sha256=sha(Path(__file__)),
                   queries=dict(path=str(seed / "queries.csv.gz"), sha256=sha(seed / "queries.csv.gz")),
                   common_files=common, seeds={backend: dict(path=str(seed / backend / "data"),
                                files=manifest(seed / backend / "data")) for backend in runtimes})
    check_common(fixture)
    # Validate through each branch's DD on disposable copies. The golden is
    # never started. ALTER/DROP cover SDI identity as well as SELECT/DML paths.
    for backend, runtime in runtimes.items():
        work = seed / ("validate-" + backend)
        work.mkdir()
        clone(fixture["seeds"][backend]["path"], work / "data")
        with Server(runtime, backend, work, socket, bp) as server:
            check_data(server, fixture)
            server.sql("START TRANSACTION")
            server.sql("DELETE FROM vectors WHERE id=1")
            server.sql("UPDATE vectors SET v=STRING_TO_VECTOR(%s) WHERE id=2",
                       (json.dumps([0.0]*parameters["dimensions"]),))
            server.sql("ROLLBACK")
            require(server.sql("SELECT HEX(v) FROM vectors WHERE id=1") == ((samples['1'],),), "Rollback failed")
            server.sql("ALTER TABLE vectors COMMENT='seed compatibility check'")
            server.sql("ALTER TABLE joined COMMENT='seed compatibility check'")
            server.sql("DROP INDEX vi ON vectors")
            require(all(row[-1] == "OK" for row in server.sql("CHECK TABLE vectors,joined")), "DDL check failed")
        clean_clone(work / "data", work)
        clean_clone(work / "tmp", work)
    for entry in fixture["seeds"].values():
        verify_files(entry["path"], entry["files"])
    save(seed / "fixture.json", fixture)
    return fixture


def get_seed(root, run, runtimes, commits, request):
    parameters = {key: request[key] for key in ("rows", "dimensions", "lists", "random_seed")}
    existing = [json.loads(p.read_text()) for p in sorted((root / "seeds").glob("*/fixture.json"))]
    selected = seed_policy(existing, commits, parameters, request["seed_mode"])
    if selected is None:
        selected = create_seed(root, runtimes, commits, parameters, request["query_count"],
                               request["buffer_pool_bytes"])
    save(run / "seed-selection.json", dict(requested_commits=commits, seed_commits=selected["commits"],
                                            exact=commits == selected["commits"], mode=request["seed_mode"]))
    return selected
