"""Emit the simple MySQL case table from UnicodeData.txt and CaseFolding.txt."""

from pathlib import Path
import sys


def generate(unicode_data, case_folding, norm_props):
    folds = {}
    for line in case_folding.read_text().splitlines():
        fields = line.partition("#")[0].split(";")
        if len(fields) > 2 and fields[1].strip() in {"C", "S"}:
            folds[int(fields[0], 16)] = int(fields[2], 16)
    pages = {}
    for line in unicode_data.read_text().splitlines():
        fields = line.split(";")
        cp = int(fields[0], 16)
        triple = (int(fields[12] or fields[0], 16),
                  int(fields[13] or fields[0], 16), folds.get(cp, cp))
        if triple != (cp, cp, cp):
            pages.setdefault(cp >> 8, {})[cp] = triple
    print("// Generated from Unicode 18.0.0 by gen_unicode18_case.py.")
    for page, mappings in pages.items():
        print(f"static const MY_UNICASE_CHARACTER case18_{page:x}[] = {{")
        for cp in range(page * 256, (page + 1) * 256):
            print("    {0x%X, 0x%X, 0x%X}," % mappings.get(cp, (cp, cp, cp)))
        print("};")
    print("static const MY_UNICASE_CHARACTER *case18_pages[] = {")
    for page in range(0x1100):
        print(f"    case18_{page:x}," if page in pages else "    nullptr,")
    print("};\nstatic MY_UNICASE_INFO my_unicase_unicode1800 = {0x10FFFF, case18_pages};")
    print("struct NormalForm18 { unsigned cp, first, second, ccc; };")
    print("static constexpr NormalForm18 nfd18[] = {")
    for line in unicode_data.read_text().splitlines():
        fields = line.split(";")
        ccc = int(fields[3])
        parts = fields[5].split() if not fields[5].startswith("<") else []
        if parts or ccc:
            seq = [int(x, 16) for x in parts] + [0, 0]
            print("  {%d,%d,%d,%d}," % (int(fields[0], 16), *seq[:2], ccc))
    print("};")

    excluded, not_nfc = set(), []
    for line in norm_props.read_text().splitlines():
        fields = [f.strip() for f in line.partition("#")[0].split(";")]
        if len(fields) < 2:
            continue
        limits = [int(s, 16) for s in fields[0].split("..")]
        if fields[1] == "Full_Composition_Exclusion":
            excluded.update(range(limits[0], limits[-1]+1))
        if fields[1] == "NFC_QC" and fields[2] in {"N", "M"}:
            not_nfc.append((limits[0], limits[-1]))
    print("struct NfcRange18 { unsigned lo, hi; };")
    print("static constexpr NfcRange18 nfc_check18[] = {")
    for lo, hi in sorted(not_nfc):
        print(f"  {{{lo},{hi}}},")
    print("};\nstruct Composite18 { uint64_t key; unsigned cp; };")
    print("static constexpr Composite18 composites18[] = {")
    pairs = []
    for line in unicode_data.read_text().splitlines():
        fields = line.split(";")
        cp = int(fields[0], 16)
        parts = fields[5].split()
        if cp not in excluded and len(parts) == 2 and not parts[0].startswith("<"):
            a, b = (int(s, 16) for s in parts)
            pairs.append(((a << 21) | b, cp))
    for key, cp in sorted(pairs):
        print(f"  {{{key}ULL,{cp}}},")
    print("};")


if __name__ == "__main__":
    generate(*map(Path, sys.argv[1:]))
