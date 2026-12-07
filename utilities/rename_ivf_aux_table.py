#!/usr/bin/env python3
# Copyright (c) 2026, Oracle and/or its affiliates.
# Licensed under GPLv2; see the repository LICENSE file.
"""Mechanically rename IVF_TAB to IVF_AUX_TABLE in a Git working copy.

Run with Python 3.9+ from anywhere inside the checkout (or pass --root PATH):
  python utilities/rename_ivf_aux_table.py          # preview
  python utilities/rename_ivf_aux_table.py --apply  # edit without staging

Both upper- and lowercase spellings are replaced in text and filenames.
The backend's C++ index, backend, scan and factory identifiers are renamed too.
The recorded SDI enum and fuzzer fingerprint fixtures are updated as well.
Existing edits, line endings and file modes are preserved. Deleted tracked
files are left deleted; binary files and symlinks are skipped. Untracked files
are excluded unless --include-untracked is given; ignored files (including
build trees, logs and datadirs) are always excluded. This script skips itself.
Review git diff afterwards. It is safe to run again: completed replacements
are not changed further. Existing CMake caches/datadirs are not migrated;
reconfigure with WITH_IVF_AUX_TABLE and regenerate development test seeds.
"""

import argparse
import os
from pathlib import Path
import re
import subprocess


IDENTIFIERS = {
    b"innobase_vector_tab_index": b"innobase_vector_ivf_aux_table_index",
    b"innobase_vector_tab_backend_impl": b"innobase_vector_ivf_aux_table_backend_impl",
    b"innobase_vector_tab_backend": b"innobase_vector_ivf_aux_table_backend",
    b"tab_scan": b"ivf_aux_table_scan",
}
IDENTIFIER_PATTERN = re.compile(rb"\b(?:" + b"|".join(IDENTIFIERS) + rb")\b")

# The unreleased development DD schema includes the algorithm enum. Its longer
# label changes the column's recorded length and therefore these test checksums.
# Published schema checksums are deliberately not changed.
DD_CHECKSUMS = {
    b"47ef3a9d7d9cf997df9fa4dfe461539bf1ecb9ba414938be22a0eb18d21fe531":
        b"ca881b6d6e22e3c86939236772e75b11c55939d40dfb941bfa110413a4a3bf61",
    b"dc4d22a58068772c62e07343b4b01989fa0d3a5631ed21be766ff51d0051f474":
        b"0d2f7bd96a9225e878ceb06facaada3bcebb6c49279b1ee76472a7022025ddde",
}


def git(root, *args, allow_no_match=False):
    result = subprocess.run(["git", "-C", str(root), *args], capture_output=True)
    if result.returncode and not (allow_no_match and result.returncode == 1):
        raise RuntimeError(result.stderr.decode(errors="replace"))
    return result.stdout


def rename(data):
    data = IDENTIFIER_PATTERN.sub(lambda match: IDENTIFIERS[match[0]], data)
    for old, new in DD_CHECKSUMS.items():
        data = data.replace(old, new)
    data = data.replace(b"IVF_TAB", b"IVF_AUX_TABLE").replace(
        b"ivf_tab", b"ivf_aux_table")
    # SDI spells enum labels both as text and as base64. The longer label also
    # changes the algorithm enum's maximum length from 11 to 13 utf8mb3 chars.
    data = data.replace(b"SVZGX1RBQg==", b"SVZGX0FVWF9UQUJMRQ==")
    if b'"decoded-name": "IVF_AUX_TABLE"' in data:
        data = re.sub(rb'("name": "algorithm",[^{}]*"char_length": )33\b',
                      rb'\g<1>39', data)
    # This fuzzer fixture hashes its configuration, including the backend name.
    # Its expected fingerprint must change along with that name.
    return data.replace(b"vector-fuzzer-v1:4f36ad5bc4e5e5e55f56a2e3",
                        b"vector-fuzzer-v1:4ba4e6629feb2a8663559255")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--apply", action="store_true")
    parser.add_argument("--include-untracked", action="store_true")
    args = parser.parse_args()
    root = Path(os.fsdecode(git(args.root, "rev-parse", "--show-toplevel")).strip())
    if git(root, "ls-files", "--unmerged", "-z"):
        parser.error("Resolve Git conflicts before running this rename.")

    files = git(root, "ls-files", "-z", "--cached", *(
        ["--others", "--exclude-standard"] if args.include_untracked else []))
    paths = {os.fsdecode(p) for p in files.split(b"\0") if p}
    matches = git(root, "grep", "-I", "-l", "-z", *(
        ["--untracked", "--exclude-standard"] if args.include_untracked else []),
        "-e", "IVF_TAB", "-e", "ivf_tab",
        *[arg for name in IDENTIFIERS for arg in ("-e", name.decode())],
        *[arg for checksum in DD_CHECKSUMS for arg in ("-e", checksum.decode())],
        "-e", "SVZGX1RBQg==",
        "-e", "vector-fuzzer-v1:4f36ad5bc4e5e5e55f56a2e3",
        "--", ".", allow_no_match=True)
    candidates = {os.fsdecode(p) for p in matches.split(b"\0") if p}
    candidates.update(p for p in paths if rename(os.fsencode(p)) != os.fsencode(p))

    changes = []
    targets = set()
    for name in sorted(candidates & paths):
        source = root / name
        if source.is_symlink() or not source.is_file() or source.resolve() == Path(__file__).resolve():
            continue
        if not source.resolve().is_relative_to(root.resolve()):
            raise RuntimeError(f"Path leaves the checkout: {name}")
        data = source.read_bytes()
        if b"\0" in data:
            continue
        target_name = os.fsdecode(rename(os.fsencode(name)))
        target = root / target_name
        changed = rename(data)
        if target != source and (target.exists() or target.is_symlink()):
            raise RuntimeError(f"Rename would overwrite {target_name}")
        if target in targets:
            raise RuntimeError(f"Multiple files would become {target_name}")
        targets.add(target)
        if changed != data or target != source:
            changes.append((source, target, changed))

    for source, target, data in changes:
        label = str(source.relative_to(root))
        if source != target:
            label += " -> " + str(target.relative_to(root))
        print(label)
        if args.apply:
            source.write_bytes(data)
            if source != target:
                target.parent.mkdir(parents=True, exist_ok=True)
                source.rename(target)
    print(f"{'Updated' if args.apply else 'Would update'} {len(changes)} files; Git index unchanged.")


if __name__ == "__main__":
    main()
