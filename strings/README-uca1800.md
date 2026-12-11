# Reproducing the utf8mb4 1800 data

Use the versioned Unicode 18.0.0 UCA and UCD directories and the CLDR 49
core archive. Do not use the host ICU to construct SQL collation keys.
Run from `strings/` with the four text files and archive in `$DATA`:

```sh
python3 gen_uca1800.py "$DATA/allkeys.txt" "$DATA/PropList.txt" > uca1800_data.h
for lang in ja zh; do
  python3 gen_uca1800.py "$DATA/allkeys.txt" "$DATA/PropList.txt" "$DATA/core.zip" "$lang" > "uca1800_${lang}_data.h"
done
python3 gen_unicode18_case.py "$DATA/UnicodeData.txt" "$DATA/CaseFolding.txt" "$DATA/DerivedNormalizationProps.txt" > uca1800_unicase.h
python3 gen_cldr49_rules.py "$DATA/core.zip" > cldr49_rules.h
```

| Input | SHA-256 |
|---|---|
| allkeys.txt | 9b7539f54715e9b9f6686eee87fd846185e689eef7f182ac23fd5eae1eca5814 |
| PropList.txt | f438f532e8737bb8a2702126cdf9c4af5e357c58c7acf9d9eb2fc7c1a1d955d6 |
| UnicodeData.txt | 0736451de439ae7baf1425136617da495e09ee5afbe6e394374db7009ea08950 |
| CaseFolding.txt | a004797658a457bec4dc11683e39f69249ea3b595b752dbea6721c4c9f587b0d |
| DerivedNormalizationProps.txt | 98ac7f67d985fe781e317f6182e885e94cabb0c314769e6dd73e48b226931ccd |
| core.zip | 78403d8d6fb1fed6e208bf9001bf5be00bb5abfd9f8110dae062bf49309d6a89 |

The root uses non-ignorable DUCET, not ICU sort-key serialization. For
Japanese standard and Chinese pinyin, give ordered Han two primary weights:
a group prefix and the CLDR rank. Unlisted unified ideographs retain their
relative implicit order after that list. Reserve space for these groups
before other scripts. Remap DUCET expansions containing implicit ideograph
pairs as well as single characters. The native parser applies the remaining
locale rules. Keep the 0900 data and default untouched.

The 62 new nonbinary IDs 400..461 avoid built-in IDs and the LDML fixtures
in mysql-test/std_data/Index.xml (including 326..391). These IDs remain
provisional, not an upstream allocation. Do not reuse data directories made
with an earlier experimental ID mapping.
An existing 0900 index is not converted on upgrade. Explicitly selecting a new
collation can change ordering and UNIQUE equivalence; check for duplicates
before converting existing indexed columns.
