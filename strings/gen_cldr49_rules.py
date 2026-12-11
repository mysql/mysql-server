"""Emit the European locale rule strings from the CLDR 49 core archive."""

import json
import re
import sys
import unicodedata
import xml.etree.ElementTree as ET
import zipfile


def rules(archive, language, variant):
    root = ET.fromstring(archive.read(f"common/collation/{language}.xml"))
    node = root.find(f".//collation[@type='{variant}']/cr")
    lines = (line.partition("#")[0].strip() for line in node.text.splitlines())
    text = " ".join(line for line in lines if line)
    if language == "ja":
        def unquote(m):
            literal = m[1] or "'"
            literal = re.sub(r"\\u([0-9A-Fa-f]{4})", lambda r: chr(int(r[1], 16)), literal)
            literal = literal.replace("\\\\", "\\")
            return "".join(f"\\u{ord(c):04X}" for c in literal)
        text = re.sub("'([^']*)'", unquote, text)
        text = text.replace(r"=*\u3000￣", r"=\u3000=￣")
    # The MySQL collation descriptor carries these settings separately.
    text = re.sub(r"\[(reorder [^\]]+|caseFirst upper|normalization on)\]", "", text)
    text = unicodedata.normalize("NFC", text)
    return "".join(f"\\u{ord(c):04X}" if ord(c) >= 128 else c for c in text)


if __name__ == "__main__":
    with zipfile.ZipFile(sys.argv[1]) as archive:
        locales = "is lv ro sl pl et es sv tr cs da lt sk eo hu hr vi no".split()
        mappings = [(l, l, "standard") for l in locales]
        mappings.extend([("de_pb", "de", "phonebook"), ("es_trad", "es", "traditional")])
        print("// Generated from CLDR 49 by gen_cldr49_rules.py.")
        for label, language, variant in mappings:
            print(f"static const char cldr49_{label}[] =")
            print("    " + json.dumps(rules(archive, language, variant)) + ";")
        for lang, variant in (("ja", "standard"), ("zh", "pinyin")):
            tree = ET.fromstring(archive.read(f"common/collation/{lang}.xml"))
            text = tree.find(f".//collation[@type='{variant}']/cr").text
            imported = "private-kana" if lang == "ja" else "private-pinyin"
            parts = []
            for raw in text.splitlines():
                line = raw.partition("#")[0].strip()
                if line.startswith("[import"):
                    parts.append(rules(archive, lang, imported).replace("[strength 3]", ""))
                elif line.startswith("&") and "[last regular]" not in line:
                    line = re.sub(r"<\*([^\s]+)", lambda m: "".join("<"+c for c in m[1]), line)
                    parts.append("".join(f"\\u{ord(c):04X}" if ord(c)>=128 else c for c in line))
            print(f"static const char cldr49_{lang}[] =")
            for part in parts:
                print("    " + json.dumps(part))
            print(";")
