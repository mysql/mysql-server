"""Generate native MySQL weight pages from UCA 18 allkeys.txt and UCD PropList.txt."""

import re
import sys
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path


def bounds(value):
    limits = [int(s, 16) for s in value.split("..")]
    return limits[0], limits[-1]


def rows(values):
    for i in range(0, len(values), 16):
        print("  " + ", ".join(str(x) for x in values[i:i+16]) + ",")


def generate(keys, properties, cldr=None, locale=None):
    explicit, sequences, ranges, origins = {}, {}, [], {}
    for line in keys.read_text().splitlines():
        body = line.partition("#")[0].strip()
        if body.startswith("@implicitweights"):
            span, lead = body.split()[1], int(body.split()[2], 16)
            lo, hi = bounds(span.rstrip(";"))
            ranges.append((lo, hi, lead, origins.setdefault(lead, lo)))
        elif body and body[0] in "0123456789ABCDEF":
            lhs, rhs = body.split(";")
            seq = tuple(int(k, 16) for k in lhs.split())
            weights = [tuple(int(x, 16) for x in ce.split("."))
                       for ce in re.findall(r"\[[*.]([0-9A-F.]+)\]", rhs)]
            assert weights and all(len(w) == 3 for w in weights)
            if len(seq) == 1:
                explicit[seq[0]] = weights
            else:
                sequences[seq] = weights
    for line in properties.read_text().splitlines():
        fields = line.partition("#")[0].split(";")
        if len(fields) == 2 and fields[1].strip() == "Unified_Ideograph":
            lo, hi = bounds(fields[0].strip())
            ranges.append((lo, hi, 0xFB40 if 0x4E00 <= lo <= 0x9FFF or
                           0xF900 <= lo <= 0xFAFF else 0xFB80, -1))
    ranges.sort()
    print("// Generated from Unicode 18.0.0 allkeys.txt and PropList.txt.")
    if cldr:
        variant = "standard" if locale == "ja" else "pinyin"
        print(f"// Includes CLDR 49 {locale} ({variant}) collation data.")
    print("// See strings/README-uca1800.md for inputs and regeneration.")
    print("struct ImplicitRange18 { unsigned lo, hi, lead; int origin; };")
    print("static constexpr ImplicitRange18 implicit_ranges18[] = {")
    for r in ranges:
        print("  {%d, %d, %d, %d}," % r)
    print("};")

    def get(cp):
        if cp in explicit:
            return explicit[cp]
        if 0xAC00 <= cp <= 0xD7A3:
            h = cp - 0xAC00
            seq = [0x1100 + h//588, 0x1161 + h//28 % 21]
            if h % 28:
                seq.append(0x11A7 + h % 28)
            return [ce for j in seq for ce in explicit[j]]
        lead, origin = 0xFBC0, -1
        for lo, hi, base, offset in ranges:
            if lo <= cp <= hi:
                lead, origin = base, offset
                break
        if origin < 0:
            lead += cp >> 15
            trail = cp & 0x7FFF
        else:
            trail = cp - origin
        return [(lead, 32, 2), (0x8000 | trail, 0, 0)]

    used = {cp >> 8 for cp in explicit}
    if cldr:
        with zipfile.ZipFile(cldr) as archive:
            tree = ET.fromstring(archive.read(f"common/collation/{locale}.xml"))
        variant = "standard" if locale == "ja" else "pinyin"
        rule = tree.find(f".//collation[@type='{variant}']/cr").text
        order = "".join(line.partition("<*")[2].partition("#")[0].strip()
                        for line in rule.splitlines() if "<*" in line and
                        (locale == "zh" or "[last regular]" in line))
        rank = {ord(c): i+1 for i, c in enumerate(order)}
        assert len(order) == len(rank) < 65535
        latin = explicit[0x61][0][0]
        greek = explicit[0x3b1][0][0]
        kana = explicit[0x3041][0][0]
        kana_end = explicit[0x1b11e][0][0]+1
        width = kana_end-kana
        anchor = greek+width if locale == "ja" else latin

        def reorder(p):
            if locale == "ja":
                if kana <= p < kana_end:
                    return greek+p-kana
                if greek <= p < kana:
                    return p+width+64
                if kana_end <= p < 0x8000:
                    return p+64
            elif latin <= p < 0x8000:
                return p+64
            return p

        def map_ces(ces):
            result = []
            i = 0
            while i < len(ces):
                p, s, t = ces[i]
                if 0xfb40 <= p < 0xfbc0 and i+1 < len(ces):
                    tail, s2, t2 = ces[i+1]
                    origin = 0xfb80 if p >= 0xfb80 else 0xfb40
                    cp = ((p-origin)<<15) | (tail & 0x7fff)
                    head = anchor if cp in rank else anchor+1+(origin==0xfb80)*32+p-origin
                    result.extend([(head, s, t), (rank.get(cp, tail), s2, t2)])
                    i += 2
                else:
                    result.append((reorder(p), s, t))
                    i += 1
            return result

        base_get = get
        def locale_get(cp):
            if cp in rank:
                return [(anchor, 32, 2), (rank[cp], 0, 0)]
            return map_ces(base_get(cp))
        get = locale_get
        used.update(cp >> 8 for cp in rank)
        for lo, hi, lead, _ in ranges:
            if lead in (0xfb40, 0xfb80):
                used.update(range(lo >> 8, (hi >> 8)+1))
        sequences = {seq: map_ces(ces) for seq, ces in sequences.items()}
    for page in sorted(used):
        entries = [get(256*page+i) for i in range(256)]
        print(f"static uint16_t u18p{page:x}[] = {{")
        rows([len(e) for e in entries])
        for i in range(max(map(len, entries))):
            for level in range(3):
                rows([e[i][level] if i < len(e) else 0 for e in entries])
        print("};")
    print("static uint16_t *uca1800_weight[] = {")
    rows([f"u18p{i:x}" if i in used else "nullptr" for i in range(0x1100)])
    print("};")

    nodes, flags = {}, [0]*4096
    for seq, ces in sequences.items():
        node = nodes
        for i, cp in enumerate(seq):
            node = node.setdefault(cp, {})
            flags[cp & 4095] |= 1 if i == 0 else 2 if i+1 == len(seq) else 4 << (i-1)
        node[None] = (ces, len(seq))

    def emit_nodes(node):
        for cp in sorted(key for key in node if key is not None):
            child = node[cp]
            ces, length = child.get(None, ([], 0))
            flat = [w for ce in ces for w in ce]
            assert len(flat) <= 24
            print(f"  {{{cp}, {{")
            emit_nodes(child)
            weights = flat + [0]*(24-len(flat)) + [len(ces)]
            print("  }, {}, {" + ",".join(map(str, weights)) +
                  "}, " + ("true" if length else "false") + f", {length}}},")
    print("static std::vector<MY_CONTRACTION> root_nodes18 = {")
    emit_nodes(nodes)
    print("};\nstatic MY_UCA_INFO::flags_type root_flags18 = {")
    rows(flags)
    print("};")


if __name__ == "__main__":
    generate(Path(sys.argv[1]), Path(sys.argv[2]), *sys.argv[3:])
