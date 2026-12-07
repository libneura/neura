#!/usr/bin/env python3
"""A program's own .nir builds the program (gap 11 of
docs/design/MemorySafety031.md; docs/lang/Tooling.md, E0706 and E0707).

`neura emit-ir x.nra -o x.nir` and then `neura build x.nir` must succeed and give
the image that `neura build x.nra` gives, byte for byte. The check of a .nir's
standard library files (E0707) compares each file inside the artifact with the
installed file rebuilt from source, and lowering adds to a library file, only
when a program uses it: dependency imports on a primitive wrapper or a
concurrency module (`$primitive`, `$concurrent`), the static.implements facts of
a primitive's companion, the descriptor of an HTML template (`$ui_descriptorN`,
numbered by the symbols the program held), numbered closure, cast and generator
names. This list holds programs that use each of them, so that a library file
that lowering changes only for some programs is met here and not in the field.
No program of the repository has a library file's `defer` or `using` hidden
locals renumbered by its own (`$defer<N>_<k>`, `$using<N>`, `$closed<N>`);
tests/backend/nir_tests.cpp covers those, and a library generator, with a
copied library.
It was chosen from a survey of the 1,169 programs under tests/ and examples/
that build from source (every one of which builds both ways): the two smallest
carrying each marker found in the emitted IR, and every program whose own .nir
was once refused.

Usage: nir-corpus-subset.py <neura> <source-dir>
"""

import concurrent.futures
import pathlib
import subprocess
import sys
import tempfile

NEURA = str(pathlib.Path(sys.argv[1]).resolve())
SOURCE = pathlib.Path(sys.argv[2]).resolve()
PROGRAMS = [line.strip() for line in (SOURCE / "tests/tools/nir-corpus-subset.txt").read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.startswith("#")]


def run(arguments, cwd):
    return subprocess.run([NEURA, *arguments], capture_output=True, encoding="utf-8", cwd=cwd, timeout=300)


def check(relative, scratch):
    source = SOURCE / relative
    work = pathlib.Path(scratch) / relative.replace("/", "_")
    work.mkdir()
    cwd = source.parent
    built = run(["build", str(source), "-o", str(work / "source.nvr")], cwd)
    if built.returncode != 0:
        return f"{relative}: the source does not build: {built.stderr.strip().splitlines()[:1]}"
    emitted = run(["emit-ir", str(source), "-o", str(work / "x.nir")], cwd)
    if emitted.returncode != 0:
        return f"{relative}: emit-ir failed: {emitted.stderr.strip().splitlines()[:1]}"
    rebuilt = run(["build", str(work / "x.nir"), "-o", str(work / "nir.nvr")], cwd)
    if rebuilt.returncode != 0:
        return f"{relative}: its own .nir does not build: {rebuilt.stderr.strip().splitlines()[:1]}"
    if (work / "source.nvr").read_bytes() != (work / "nir.nvr").read_bytes():
        return f"{relative}: the image from the .nir differs from the image from the source"
    return None


with tempfile.TemporaryDirectory(prefix="neura-nir-corpus-") as scratch:
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        results = list(pool.map(lambda relative: check(relative, scratch), PROGRAMS))
failures = [result for result in results if result]
for failure in failures:
    print("FAIL", failure)
print(f"nir corpus subset: {len(PROGRAMS)} programs, {len(failures)} failure(s)")
sys.exit(1 if failures else 0)
