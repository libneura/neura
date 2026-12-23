#!/usr/bin/env python3
"""Builds the seed images of the NVR image fuzzer (tests/fuzz/README.md).

    tests/fuzz/make-seeds.py --neura build/neura --out build-asan/fuzz-seeds

Assembles the trap cases of tests/backend/runtime-checks (the load cases do not
assemble: `neura assemble` refuses an invalid image), builds the programs below
without a source map, copies the class hook images (tests/backend/released and
tests/fuzz/seeds/hook-*.nvr) and tests/fuzz/corpus. Every seed is a .nvr file.
"""

import argparse
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]

PROGRAMS = [
    "tests/fuzz/seeds/append-runs.nra",
    "tests/fuzz/seeds/append-run-clamps.nra",
    "tests/fuzz/seeds/records.nra",
    "tests/fuzz/seeds/tasks.nra",
    "tests/backend/tier/program-tasks.nra",
    "tests/backend/tier/program-task-alloc.nra",
    "tests/backend/tier3/heap.nra",
    "tests/backend/tier3/remove-while-indexing.nra",
    "tests/backend/traps/index-out-of-bounds.nra",
    "tests/backend/traps/use-after-destroy.nra",
    "tests/backend/traps/text-slice-boundary.nra",
    "tests/backend/traps/uninitialized-field.nra",
    "tests/backend/traps/for-each-append.nra",
]

FORMS = ["hook-enter", "hook-leave", "read-field", "read-global", "write-field", "write-global",
         "write-component", "class-cast"]
EXIT = re.compile(r"^(\s*)exit state ([a-z-]+) immediate \d+ arguments \[([^\]]*)\] result \S+ resume (\d+) assign (\[.*\])$")
# Arguments past these counts make a reference state form of class hooks.
PLAIN_ARGUMENTS = {"read-field": 1, "read-global": 0, "write-field": 2, "write-global": 1, "write-component": 3,
                   "class-cast": 1}


def hook_form(line):
    match = EXIT.match(line)
    if not match:
        return None
    operation, count = match.group(2), len(match.group(3).split())
    if operation in ("hook-enter", "hook-leave"):
        return operation
    if operation in PLAIN_ARGUMENTS and count > PLAIN_ARGUMENTS[operation]:
        return operation
    return None


def keep_one_form(listing, kept):
    lines, found = [], False
    for line in listing.split("\n"):
        form = hook_form(line)
        if form is None or (form == kept and not found):
            found = found or form == kept
            lines.append(line)
            continue
        match = EXIT.match(line)
        lines.append(f"{match.group(1)}exit continue resume {match.group(4)} assign {match.group(5)}")
    if not found:
        sys.exit(f"hooks030.nvr has no {kept} form")
    return "\n".join(lines)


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
    # Images before NVR 1.16 that hold the class hook operations and reference
    # state forms: the 0.3.0-format hook image, and one image per form cut
    # from it, which keeps the first exit of that form and turns every other
    # hook exit into a continue.
    released = ROOT / "tests/backend/released/hooks030.nvr"
    shutil.copy(released, out / released.name)
    count += 1
    listing = subprocess.run([args.neura, "disassemble", str(released)], check=True, capture_output=True,
                             text=True).stdout
    for name in FORMS:
        text = keep_one_form(listing, name)
        source = out / f"hooks030-{name}.nvra"
        source.write_text(text)
        subprocess.run([args.neura, "assemble", str(source), "-o", str(out / f"hooks030-{name}.nvr")], check=True)
        source.unlink()
        count += 1
    for image in sorted((ROOT / "tests/fuzz/corpus").glob("*.nvr")):
        shutil.copy(image, out / ("corpus-" + image.name))
        count += 1
    print(f"{count} seeds in {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
