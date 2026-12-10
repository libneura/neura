#!/usr/bin/env python3
"""Conversions and their fixes do work linear in the number of sites.

Generates each program here at three sizes, n, 2n and 4n sites, and runs
`neura check` (or `neura check --fix`) on each with NEURA_TEST_WORK_COUNTS
set, so that the compiler reports exact counts of the units of work it does
(util/work_counts.hpp). For each count, with c(n), c(2n) and c(4n), the
growth from 2n to 4n must be at most twice the growth from n to 2n, plus a
small allowance: a linear count grows by exactly twice as much, and one that
compares each site with every other by four times as much. Counts are
exact, so the result does not depend on the machine or its load; work the
counts leave out is not checked. The programs:

  * classes that conform to Convertible<int64> and Convertible<string>,
    each converted with 'as' to both and passed to one function that
    converts through a Convertible<string> reference: a valid program,
    which `neura check` accepts;
  * the same classes declared with the retired 'let.as' (E0223 at each
    class), which `neura check --fix` rewrites as conformances, importing
    Convertible once, and the fixed file checks clean;
  * calls whose argument relied on the implicit conversion (E0584 at each),
    which `neura check --fix` writes with 'as int64', and the fixed file
    checks clean.

Classes are a second measure: a program grows the number of classes that
conform to Convertible<int64> and Convertible<string>, each with a .Pure
function that converts it with 'as' and through a Convertible<int64>
reference, from 500 to 1,000 to 2,000. The same program with two ordinary
interfaces, which `neura check` already analyses against every class that
implements one, is measured beside it. The counts of each grow linearly
with the classes: the test checks the growth of each shape, not one
against the other.

It also checks an argument that relied on the conversion inside 4,000
parentheses, which `neura check --fix` writes with 'as int64' and which
then checks clean, and inside 40,000, past the syntax nesting limit, which
ends with E0809 and an ordinary exit status; and every prefix of a file
that declares a retired conversion and passes an argument that relied on
it, each of which `neura check` and `neura check --fix` end with an
ordinary exit status, never a crash.

It also checks that `neura check --fix` writes 'as T' for an argument in a
statement that completed, beside one in a statement that lowering left at
an error, whose argument it leaves as written.

Usage: conversion_scale.py <neura>
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

# The growth beyond its linear share that a count may have: a hundredth of its
# first growth, and at least 16 units for a count that barely grows.
ALLOWANCE = 0.01
ALLOWANCE_UNITS = 16
IMPORT = "import { Convertible } from Std.Core.Convertible;\n"
CLASSES = 8


def number(i: int) -> int:
    """A fixed-width integer literal for the i-th site."""
    return 1_000_000 + i


def name(i: int) -> str:
    """A fixed-width suffix for the i-th site, so that a count of characters grows with the sites alone."""
    return f"{i:06d}"


def conforming(n: int) -> str:
    # Eight classes and n functions that convert them: the sites grow, the
    # classes that implement each Convertible<T> do not (each call through
    # an interface is analysed against every class that implements it).
    parts = [IMPORT, "const text = func(v: Convertible<string>) -> int64 => v.convert().byte_length as int64;\n"]
    for k in range(CLASSES):
        parts.append(f"let C{k} = class implements Convertible<int64>, Convertible<string> (\n"
                     f"    export let convert = func -> int64 => {k}\n"
                     f"        or func -> string => \"{k}\";\n"
                     f");\n")
    for i in range(n):
        parts.append(f"const u{name(i)} = func() -> int64 {{\n"
                     f"    let c = new C{i % CLASSES}();\n"
                     f"    return (c as int64) + (c as string).byte_length as int64 + text(c);\n"
                     f"}};\n")
    return "".join(parts)


def two_conformances(n: int) -> str:
    parts = [IMPORT, "const through = func(v: Convertible<int64>) -> int64 => v.convert();\n"]
    for i in range(n):
        parts.append(f"let C{name(i)} = class implements Convertible<int64>, Convertible<string> (\n"
                     f"    export let convert = func -> int64 => {number(i)}\n"
                     f"        or func -> string => \"{number(i)}\";\n"
                     f");\n"
                     f".Pure\n"
                     f"const use{name(i)} = func(c: C{name(i)}) -> int64 => (c as int64) + through(c);\n")
    return "".join(parts)


def two_interfaces(n: int) -> str:
    parts = ["let Valued = interface ( let value = func() -> int64; );\n",
             "let Named = interface ( let name = func() -> string; );\n",
             "const through = func(v: Valued) -> int64 => v.value();\n"]
    for i in range(n):
        parts.append(f"let C{name(i)} = class implements Valued, Named (\n"
                     f"    export let value = func -> int64 => {number(i)};\n"
                     f"    export let name = func -> string => \"{number(i)}\";\n"
                     f");\n"
                     f".Pure\n"
                     f"const use{name(i)} = func(c: C{name(i)}) -> int64 => c.value() + through(c);\n")
    return "".join(parts)


def classes(neura: str, directory: Path, problems: list[str]) -> None:
    sizes = (500, 1_000, 2_000)
    for name, make in (("two-conformances", two_conformances), ("two-interfaces", two_interfaces)):
        counts = [measure(neura, directory, f"{name}-{n}", make(n), False, "", problems) for n in sizes]
        grows(name, sizes, counts, 2, problems)


def retired(n: int) -> str:
    return "".join(f"let C{name(i)} = class (\n"
                   f"    export let.as int64 = func -> int64 => {number(i)}\n"
                   f"        or as string = func -> string => \"{number(i)}\";\n"
                   f");\n" for i in range(n))


def implicit(n: int) -> str:
    return (IMPORT + "let M = class implements Convertible<int64> (\n"
            "    export let convert = func -> int64 => 1;\n"
            ");\n"
            "const wide = func(value: int64) -> int64 => value;\n"
            "const f = func(m: M) -> int64 {\n"
            "    let total: int64 = 0;\n"
            + "".join("    total += wide(m);\n" for _ in range(n)) +
            "    return total;\n"
            "};\n")


def counted(arguments: list[str], directory: Path, name: str,
            stdin: str | None = None, cwd: Path | None = None) -> tuple[subprocess.CompletedProcess, dict[str, int]]:
    """Runs `arguments` with the work counts on; its result and the counts."""
    path = directory / f"{name}.counts"
    environment = dict(os.environ, NEURA_TEST_WORK_COUNTS=str(path))
    result = subprocess.run(arguments, input=stdin, capture_output=True, text=True, timeout=600, env=environment,
                            cwd=cwd)
    counts = {}
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            key, value = line.split()
            counts[key] = int(value)
    return result, counts


def measure(neura: str, directory: Path, name: str, source: str, fix: bool, error: str,
            problems: list[str], syntax: bool = False) -> dict[str, int]:
    path = directory / f"{name}.nra"
    path.write_text(source, encoding="utf-8")
    if syntax:
        # The parser's fixes alone, over standard input: the fixed text
        # is the output, and a dry run over it finds nothing to fix.
        stdin = ["--fix", "--syntax-only", "--stdin-filepath", path.name]
        result, counts = counted([neura, "check", *stdin], directory, name, source, directory)
        path.write_text(result.stdout, encoding="utf-8")
        after = subprocess.run([neura, "check", "--dry-run", *stdin], input=result.stdout, capture_output=True,
                               text=True, cwd=directory, timeout=600)
        if result.returncode != 0 or error in after.stdout + after.stderr:
            problems.append(f"{name}: the syntax fix left {error}: {after.stdout[:200]}{after.stderr[:200]}")
        return counts
    arguments = [neura, "check", "--fix", str(path)] if fix else [neura, "check", str(path)]
    result, counts = counted(arguments, directory, name)
    if fix:
        if error and f"[{error}]" in result.stderr:
            problems.append(f"{name}: --fix left {error}: {result.stderr[:400]}")
        after = subprocess.run([neura, "check", str(path)], capture_output=True, text=True, timeout=600)
        if after.returncode != 0:
            problems.append(f"{name}: the fixed file does not check clean: {after.stderr[:400]}")
    elif result.returncode != 0:
        problems.append(f"{name}: check exited {result.returncode}: {result.stderr[:400]}")
    return counts


def grows(name: str, sizes: tuple[int, int, int], counts: list[dict[str, int]], factor: int,
          problems: list[str]) -> None:
    """Each count grows from the middle size to the largest by at most `factor` times its growth from the
    smallest to the middle (2 for linear work, 4 for quadratic), plus the allowance."""
    if not counts[0] or not any(counts[0].values()):
        problems.append(f"{name}: the compiler reported no work counts")
        return
    for key in counts[0]:
        first, middle, last = (count.get(key, 0) for count in counts)
        growth, then = middle - first, last - middle
        bound = factor * growth + max(ALLOWANCE_UNITS, int(ALLOWANCE * growth))
        if first or middle or last:
            print(f"{name}: {key} {first} / {middle} / {last} at {sizes[0]} / {sizes[1]} / {sizes[2]}, "
                  f"growth {growth} then {then} (at most {bound})")
        if then > bound:
            problems.append(f"{name}: {key} grew by {then} from {sizes[1]} to {sizes[2]}, more than {factor} times "
                            f"its growth of {growth} from {sizes[0]} to {sizes[1]}")


def compare(neura: str, directory: Path, name: str, make, smallest: int, fix: bool, error: str,
            problems: list[str], syntax: bool = False) -> None:
    sizes = (smallest, 2 * smallest, 4 * smallest)
    counts = [measure(neura, directory, f"{name}-{n}", make(n), fix, error, problems, syntax) for n in sizes]
    grows(name, sizes, counts, 2, problems)


def reported(neura: str, directory: Path, problems: list[str]) -> None:
    """Without --fix each retired class and each implicit argument is one error."""
    for name, source, code, sites in (("retired-report", retired(500), "E0223", 500),
                                      ("implicit-report", implicit(500), "E0584", 500)):
        path = directory / f"{name}.nra"
        path.write_text(source, encoding="utf-8")
        result = subprocess.run([neura, "check", "--color=never", "--max-errors=100000", str(path)],
                                capture_output=True, text=True, timeout=600)
        found = result.stderr.count(f"error[{code}]")
        if result.returncode != 1 or found != sites or result.stderr.count("error[") != sites:
            problems.append(f"{name}: check exited {result.returncode} with {found} of {sites} {code} errors")


def abandoned_sibling(neura: str, directory: Path, problems: list[str]) -> None:
    """The statement before the one that fails keeps its fix; the failing one's argument has none."""
    path = directory / "abandoned-sibling.nra"
    path.write_text(IMPORT +
                    "let M = class implements Convertible<int64> (\n"
                    "    export let convert = func -> int64 => 1;\n"
                    ");\n"
                    "const wide = func(value: int64) -> int64 => value;\n"
                    "const f = func(m: M) -> int64 {\n"
                    "    let a = wide(m);\n"
                    "    let b = wide(m) + missing;\n"
                    "    return a + b;\n"
                    "};\n", encoding="utf-8")
    subprocess.run([neura, "check", "--fix", str(path)], capture_output=True, timeout=600)
    text = path.read_text(encoding="utf-8")
    if "let a = wide(m as int64);" not in text or "let b = wide(m) + missing;" not in text:
        problems.append(f"abandoned-sibling: --fix wrote\n{text}")


def nested(depth: int) -> str:
    return (IMPORT + "let M = class implements Convertible<int64> (\n"
            "    export let convert = func -> int64 => 1;\n"
            ");\n"
            "const wide = func(value: int64) -> int64 => value;\n"
            "const f = func(m: M) -> int64 => wide(" + "(" * depth + "m" + ")" * depth + ");\n")


def nesting(neura: str, directory: Path, problems: list[str]) -> None:
    path = directory / "nested-4000.nra"
    path.write_text(nested(4_000), encoding="utf-8")
    subprocess.run([neura, "check", "--fix", str(path)], capture_output=True, timeout=600)
    after = subprocess.run([neura, "check", str(path)], capture_output=True, text=True, timeout=600)
    if after.returncode != 0 or ")) as int64);" not in path.read_text(encoding="utf-8"):
        problems.append(f"nested-4000: the fixed file does not check clean: {after.stderr[:400]}")
    path = directory / "nested-40000.nra"
    path.write_text(nested(40_000), encoding="utf-8")
    for arguments in (["check"], ["check", "--fix"]):
        result = subprocess.run([neura, *arguments, str(path)], capture_output=True, text=True, timeout=600)
        if result.returncode != 1 or "[E0809]" not in result.stderr:
            problems.append(f"nested-40000: {' '.join(arguments)} exited {result.returncode}: "
                            f"{result.stderr[:400]}")


TRUNCATED = """import Std.Io.Console as console;
let Reading = class (
    let value: int64 = 0;
    export let.as int64 = func -> int64 => value
        or as string = func -> string => value.to_string();
);
const wide = func(value: int64) -> int64 => value;
const f = func(r: Reading) -> int64 => wide(r) + wide(r as int64);
"""


def truncated(neura: str, directory: Path, problems: list[str]) -> None:
    for cut in range(len(TRUNCATED)):
        path = directory / "truncated.nra"
        for arguments in (["check"], ["check", "--fix"]):
            path.write_text(TRUNCATED[:cut], encoding="utf-8")
            result = subprocess.run([neura, *arguments, str(path)], capture_output=True, text=True, timeout=600)
            if result.returncode not in (0, 1) or "internal" in result.stderr.lower():
                problems.append(f"truncated at {cut}: {' '.join(arguments)} exited {result.returncode}: "
                                f"{result.stderr[:400]}")


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    neura = str(Path(sys.argv[1]).resolve())
    problems: list[str] = []
    with tempfile.TemporaryDirectory() as scratch:
        directory = Path(scratch)
        compare(neura, directory, "conforming", conforming, 4_000, False, "", problems)
        classes(neura, directory, problems)
        # The parser's fix, counted alone; the fixed file has as many classes
        # as sites, so it is checked whole at the smaller size only.
        compare(neura, directory, "retired-fix", retired, 4_000, True, "E0223", problems, syntax=True)
        fixed = directory / "retired-fix-4000.nra"
        text = fixed.read_text(encoding="utf-8")
        if text.count("Convertible<int64>, Convertible<string>") != 4_000 or text.count(IMPORT) != 1:
            problems.append("retired-fix: the fix did not rewrite every class with one import")
        small = directory / "retired-small.nra"
        small.write_text(retired(200), encoding="utf-8")
        subprocess.run([neura, "check", "--fix", str(small)], capture_output=True, timeout=600)
        after = subprocess.run([neura, "check", str(small)], capture_output=True, text=True, timeout=600)
        if after.returncode != 0:
            problems.append(f"retired-small: the fixed file does not check clean: {after.stderr[:400]}")
        compare(neura, directory, "implicit-fix", implicit, 8_000, True, "E0584", problems)
        fixed = directory / "implicit-fix-8000.nra"
        if fixed.read_text(encoding="utf-8").count("total += wide(m as int64);") != 8_000:
            problems.append("implicit-fix: the fix did not rewrite every argument")
        reported(neura, directory, problems)
        nesting(neura, directory, problems)
        truncated(neura, directory, problems)
        abandoned_sibling(neura, directory, problems)
    for problem in problems:
        print(f"FAIL: {problem}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
