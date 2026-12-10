#!/usr/bin/env python3
"""Builds the seed images of the NVR image fuzzer (tests/fuzz/README.md).

    tests/fuzz/make-seeds.py --neura build/neura --out build-asan/fuzz-seeds

Assembles the trap cases of tests/backend/runtime-checks (the load cases do not
assemble: `neura assemble` refuses an invalid image), builds the programs below
without a source map, and copies tests/fuzz/corpus. Every seed is a .nvr file.
"""

import argparse
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]

PROGRAMS = [
    "tests/fuzz/seeds/append-runs.nra",
    "tests/fuzz/seeds/append-run-clamps.nra",
    "tests/backend/tier3/heap.nra",
    "tests/backend/tier3/remove-while-indexing.nra",
    "tests/backend/traps/index-out-of-bounds.nra",
    "tests/backend/traps/use-after-destroy.nra",
    "tests/backend/traps/text-slice-boundary.nra",
    "tests/backend/traps/uninitialized-field.nra",
    "tests/backend/traps/for-each-append.nra",
]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    count = 0
    for source in sorted((ROOT / "tests/backend/runtime-checks").glob("*.nvra")):
        if not source.read_text().startswith("; expect: "):
            continue
        subprocess.run([args.neura, "assemble", str(source), "-o", str(out / (source.stem + ".nvr"))], check=True)
        count += 1
    for program in PROGRAMS:
        path = ROOT / program
        target = out / (path.stem + ".nvr")
        subprocess.run([args.neura, "build", "--no-source-map", str(path), "-o", str(target)], check=True,
                       stdout=subprocess.DEVNULL)
        count += 1
    for image in sorted((ROOT / "tests/fuzz/corpus").glob("*.nvr")):
        shutil.copy(image, out / ("corpus-" + image.name))
        count += 1
    print(f"{count} seeds in {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
