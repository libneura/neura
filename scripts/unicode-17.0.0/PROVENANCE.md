# Unicode 17.0.0 data files: provenance

The Unicode data that `scripts/generate-idna-tables.py` and the UTS 46 conformance test read.

## Files kept in the repository

These two files are kept as they are, under the Unicode License v3 that their headers name. They were copied from other projects' source trees on the development machine (the full local paths are not recorded here), because no download was approved. Only the two files were copied, never the trees.

| File | SHA-256 | Size (bytes) | Header line | Copied from |
| --- | --- | --- | --- | --- |
| `scripts/unicode-17.0.0/ArabicShaping.txt` | `39afa01e680e27d0fd10b67a9b27be13fbaa3d0efecfb5be45991de9a0d267d0` | 41,441 | `# ArabicShaping-17.0.0.txt` | a Qt 6 (qtbase) source tree in a vcpkg build tree: `qtbase/src/…/util/unicode/data/ArabicShaping.txt` |
| `tests/stdlib/net-core/data/IdnaTestV2.txt` | `beb5d0be20e896189b03209a82fdc34f06351502bbd4b8e2523583fc2954d9cf` | 775,973 | `# Version: 17.0.0` (UTS #46 test data) | an ICU 78 (icu4c-78) source tree in a vcpkg build tree: `icu/src/icu4c-78-…/source/test/testdata/IdnaTestV2.txt` |

**Checked against unicode.org:** with the owner's approval, unicode.org's originals, <https://www.unicode.org/Public/17.0.0/ucd/ArabicShaping.txt> and <https://www.unicode.org/Public/idna/17.0.0/IdnaTestV2.txt>, were downloaded, and both match the SHA-256 hashes above exactly.

## Files the generator reads from a directory it is given

The generator pins these three by SHA-256 in `FILES` and reads them from the directory passed as its argument. They are not kept here. The copies used for the current tables have these hashes, and they were found in the same Qt 6 tree, `util/unicode/data/`:

| File | SHA-256 |
| --- | --- |
| `IdnaMappingTable.txt` | `87f05505dc026fdb2bff16132bdc68a8014675836882a9a2b1844540ad3be382` |
| `UnicodeData.txt` | `2e1efc1dcb59c575eedf5ccae60f95229f706ee6d031835247d843c11d96470c` |
| `DerivedNormalizationProps.txt` | `71fd6a206a2c0cdd41feb6b7f656aa31091db45e9cedc926985d718397f9e488` |

`ArabicShaping.txt` is read from this directory instead, and is pinned in `FILES` as well.
