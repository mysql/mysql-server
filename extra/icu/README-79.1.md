# ICU4C 79.1 import

The upstream release is [ICU 79.1](https://github.com/unicode-org/icu/releases/tag/release-79.1).
Use the `icu4c-79.1-sources.tgz` archive (SHA-256
`06fa63ecb521048f8082f12ad988f6b678d90cbd88aafce24cbc94902b191d99`)
and `icu4c-79.1-data-bin-b.zip` (SHA-256
`887c90449243c79cbe4a92195ef0813ff4633e7b90f8d766e82e29e5ef96f429`).

Copy LICENSE and the existing vendor subset of source/ (common, i18n,
stubdata and the top-level configuration files) from the extracted sources.
For version 77.1, the MySQL common and i18n directories matched the upstream
source distribution byte for byte. Enumerate the new common and i18n C++
sources in CMake, retaining platform-specific source selection. Update the
data directory and library version used by the installer and package manifests.

Use source/data/in/icudt79l.dat from the source archive and icudt79b.dat
from the big-endian package. For each endian, list the archive contents
with `icupkg -l`, select brkitr/* plus cnvalias.icu, uemoji.icu, ulayout.icu
and unames.icu, one name per line in items.txt. Extract each list:

```sh
icupkg -tl -x items.txt -d icudt79l icudt79l.dat
icupkg -tb -x items.txt -d icudt79b icudt79b.dat
```

Use the existing system ICU configuration for distributions building against
an external library. Its Unicode property results reflect that library's data.
