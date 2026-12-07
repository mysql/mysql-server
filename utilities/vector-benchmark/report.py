# Copyright (c) 2026, Oracle and/or its affiliates.
# Licensed under GPLv2; see the repository LICENSE file.
"""Produce CSV/HTML/text tables only from a complete, paired experiment."""
import argparse
import csv
import html
import json
import statistics
from pathlib import Path

from common import require, save, verify_files


def summarize(samples, workload, blocks, query_ids, repeats):
    indexed = {}
    variants = (("google", "traditional"), ("two_ivfs", "traditional"),
                ("two_ivfs", "hypergraph"))
    for sample in samples:
        key = tuple(sample[k] for k in
                    ("backend", "optimizer", "block", "case", "query_id", "repeat"))
        require(key not in indexed, f"Duplicate measurement: {key}")
        require(sample["pfs_seconds"] > 0, "Nonpositive duration")
        indexed[key] = sample
    expected = len(variants) * blocks * len(workload) * len(query_ids) * repeats
    require(len(indexed) == expected, f"Incomplete experiment: {len(indexed)}/{expected}")
    rows = []
    for case in workload:
        for optimizer in ("traditional", "hypergraph"):
            pairs = []
            for block in range(blocks):
                for qid in query_ids:
                    for repeat in range(repeats):
                        tail = (block, case["case"], qid, repeat)
                        pairs.append((indexed[("google", "traditional") + tail],
                                      indexed[("two_ivfs", optimizer) + tail]))
            google, ours = zip(*pairs)
            gt = sum(s["pfs_seconds"] for s in google)
            ot = sum(s["pfs_seconds"] for s in ours)
            gr = sum(len(s["rows"]) for s in google)
            orows = sum(len(s["rows"]) for s in ours)
            block_gains = []
            block_result_gains = []
            for block in range(blocks):
                subset = [(g, o) for g, o in pairs if g["block"] == block]
                block_gains.append(100 * (sum(g["pfs_seconds"] for g, _ in subset) /
                                         sum(o["pfs_seconds"] for _, o in subset) - 1))
                block_gt = sum(g["pfs_seconds"] for g, _ in subset)
                block_ot = sum(o["pfs_seconds"] for _, o in subset)
                block_gr = sum(len(g["rows"]) for g, _ in subset)
                block_or = sum(len(o["rows"]) for _, o in subset)
                block_result_gains.append(100 * ((block_or / block_ot) / (block_gr / block_gt) - 1)
                                          if block_gr and block_or else None)
            def optional_total(items, key, transform=lambda v: v):
                return sum(transform(s[key]) for s in items) if all(key in s for s in items) else None
            def sort_budget(items):
                values = {s.get("sort_buffer_size") for s in items}
                require(len(values) == 1, "Sort budget changed between paired trials")
                return values.pop()
            defined_result_gains = [g for g in block_result_gains if g is not None]
            rows.append(dict(
                **(dict(max_neighbors=500, policy="current_default",
                        integrated_max_neighbors=case.get("max_neighbors", 500)) | case),
                optimizer=optimizer, queries=len(pairs),
                google_median_ms=1000 * statistics.median(s["pfs_seconds"] for s in google),
                ivf_aux_table_median_ms=1000 * statistics.median(s["pfs_seconds"] for s in ours),
                google_mean_ms=1000 * gt / len(pairs), ivf_aux_table_mean_ms=1000 * ot / len(pairs),
                google_rows=gr / len(pairs), ivf_aux_table_rows=orows / len(pairs),
                query_speed_gain_pct=100 * (gt / ot - 1),
                result_throughput_gain_pct=(100 * ((orows / ot) / (gr / gt) - 1)
                                            if gr and orows else None),
                block_gain_min_pct=min(block_gains), block_gain_max_pct=max(block_gains),
                block_result_throughput_gains_pct=block_result_gains,
                block_result_gain_min_pct=(min(defined_result_gains)
                                           if len(defined_result_gains) == blocks else None),
                block_result_gain_max_pct=(max(defined_result_gains)
                                           if len(defined_result_gains) == blocks else None),
                equal_output_count_pairs=sum(len(g["rows"]) == len(o["rows"]) for g, o in pairs),
                identical_ordered_result_pairs=sum(g["rows"] == o["rows"] for g, o in pairs),
                identical_result_set_pairs=sum(sorted(g["rows"]) == sorted(o["rows"]) for g, o in pairs),
                google_sort_buffer_size=sort_budget(google), ivf_aux_table_sort_buffer_size=sort_budget(ours),
                google_sort_rows=optional_total(google, "sort_rows"),
                ivf_aux_table_sort_rows=optional_total(ours, "sort_rows"),
                google_sort_merge_passes=optional_total(google, "sort_merge_passes"),
                ivf_aux_table_sort_merge_passes=optional_total(ours, "sort_merge_passes"),
                google_spilled_queries=optional_total(google, "sort_merge_passes", lambda v: v > 0),
                ivf_aux_table_spilled_queries=optional_total(ours, "sort_merge_passes", lambda v: v > 0),
                google_rows_examined=statistics.mean(s["rows_examined"] for s in google),
                ivf_aux_table_rows_examined=statistics.mean(s["rows_examined"] for s in ours)))
    return rows


def render(root):
    root = Path(root)
    complete = json.loads((root / "complete.json").read_text())
    require(complete.get("passed"), "Experiment did not complete successfully")
    verify_files(root, complete["files"])
    request = json.loads((root / "request.json").read_text())
    samples = []
    for name in sorted(complete["files"]):
        if name.endswith("/samples.jsonl"):
            samples.extend(json.loads(line) for line in (root / name).read_text().splitlines())
    rows = summarize(samples, complete["cases"], request["blocks"],
                     complete["query_ids"], request["repeats"])
    save(root / "summary.json", rows)
    with (root / "summary.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)
    note = ("Positive gain means IVF_AUX_TABLE is faster. Query gain = total Google time / "
            "total IVF_AUX_TABLE time - 1. Result gain compares total returned rows / total time, "
            "including empty queries; it is not a recall or equal-work claim. Medians are "
            "shown separately. Rows examined are SQL executor counts, not postings scored. "
            "Block range shows variation, not a confidence interval. Google uses traditional; "
            "IVF_AUX_TABLE is measured with both optimizers in separate fresh server processes. "
            "Iterative maps to Google's iterative_filtering switch and, on current IVF_AUX_TABLE, "
            "a positive expansion-postings allowance. These are different policies: Google "
            "does not expand plain queries, and candidate capacities can also differ. "
            "Heap policy limit_matched sets only IVF_AUX_TABLE's heap cap to SQL LIMIT in non-expanding "
            "filtered/join controls; Google's settings are unchanged. Sort counters are sums across "
            "the paired queries, not averages. Missing counters in older evidence are n/a, not zero. "
            "Only warmed ANN SELECTs are timed; no DML, index creation or cold-cache claim.")
    revisions = complete["commits"]
    title = f"Google {revisions['google']} vs IVF_AUX_TABLE {revisions['two_ivfs']}"
    fields = ["case", "policy", "optimizer", "shape", "iterative", "probes", "limit", "max_neighbors",
              "integrated_max_neighbors", "google_sort_buffer_size", "ivf_aux_table_sort_buffer_size", "google_median_ms",
              "ivf_aux_table_median_ms", "google_rows", "ivf_aux_table_rows", "query_speed_gain_pct",
              "result_throughput_gain_pct", "block_gain_min_pct", "block_gain_max_pct",
              "block_result_gain_min_pct", "block_result_gain_max_pct",
              "google_spilled_queries", "ivf_aux_table_spilled_queries"]
    session_note = "Requested session overrides: " + json.dumps(request.get("session_variables", {}), sort_keys=True)
    def fmt(value):
        return "n/a" if value is None else f"{value:.3f}" if isinstance(value, float) else str(value)
    table = "<tr>" + "".join(f"<th>{html.escape(f)}</th>" for f in fields) + "</tr>"
    table += "".join("<tr>" + "".join(f"<td>{html.escape(fmt(row[f]))}</td>" for f in fields) +
                     "</tr>" for row in rows)
    (root / "summary.html").write_text(
        "<!doctype html><meta charset='utf-8'><title>Vector benchmark</title>"
        "<style>body{font:15px system-ui;margin:2em}table{border-collapse:collapse}"
        "th,td{padding:.45em;border:1px solid #ccc;text-align:right}"
        "th{position:sticky;top:0;background:#eee}p{max-width:95em}</style>"
        f"<h1>{html.escape(title)}</h1><p>{html.escape(note)}</p>"
        f"<p>{html.escape(session_note)}</p><table>{table}</table>",
        encoding="utf-8")
    text = title + "\n\n" + note + "\n\n" + session_note + "\n\n" + " | ".join(fields) + "\n"
    text += "\n".join(" | ".join(fmt(row[f]) for f in fields) for row in rows) + "\n"
    (root / "summary.txt").write_text(text, encoding="utf-8")
    return text


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    print(render(parser.parse_args().directory))
