#!/usr/bin/env python3
"""Checks and fixes take time linear in the number of sites.

Generates each program here, at 16,000 and at 64,000 sites, and checks that
the larger takes less than eight times as long as the smaller: a pass that is
linear takes about four times as long, and one that compares each site with
every other takes about sixteen. Each size runs twice and its faster run
counts. The programs:

  * calls that bind a place as a reference, written with '&': a valid
    program, which `neura check` accepts, whatever notes lowering keeps of
    the marks;
  * the same calls without '&' (E0286 at each), which `neura check --fix`
    marks, and the fixed file checks clean;
  * the statement `t ..= a .. a;` (E0287 at each), which `neura check --fix`
    writes with '+=' and '+', and the fixed file checks clean;
  * character literals (E0290 at each), one per statement, all in one list
    and all in the holes of one interpolated string, which `neura check`
    reports, each with its fix, and which `neura check --fix` writes as byte
    literals, after which the file checks clean. A diagnostic shows the line
    that holds its literal, so on one line of n literals a renderer that
    walks the line for each takes time n squared; those two shapes compare
    8,000 sites with 32,000, where that would take minutes rather than hours.

It also checks that `neura check --fix` writes the fix of a character
literal in a statement that completed, beside one in a statement that
lowering left at an error, whose literal it leaves as written.

Usage: fix_scale.py <neura>
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
import time
from pathlib import Path

SMALL = 16_000
LARGE = 64_000
RATIO = 8.0


def calls(n: int, mark: str) -> str:
    return ("let bump = func(value: &int) {\n    ++value;\n};\nlet run = func {\n    let count = 1;\n" +
            f"    bump({mark}count);\n" * n + "};\n")


def appends(n: int) -> str:
    return ("let f = func(a: string) -> string {\n    let t = a;\n" + "    t ..= a .. a;\n" * n +
            "    return t;\n};\n")


def characters(n: int) -> str:
    return "let f = func() {\n" + "".join(f"    let a{i}: int32 = 'A';\n" for i in range(n)) + "};\n"


def character_list(n: int) -> str:
    return "let a: int64[] = [" + ", ".join(["'A'"] * n) + "];\n"


def character_holes(n: int) -> str:
    return 'let s = $"' + "{'A'}" * n + '";\n'


def timed(arguments: list[str]) -> tuple[int, float]:
    start = time.monotonic()
    result = subprocess.run(arguments, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=600)
    return result.returncode, time.monotonic() - start


def measure(neura: str, directory: Path, name: str, source, fix: bool, problems: list[str]) -> float:
    best = None
    for attempt in range(2):
        path = directory / f"{name}-{attempt}.nra"
        path.write_text(source, encoding="utf-8")
        status, seconds = timed([neura, "check", "--fix", str(path)] if fix else [neura, "check", str(path)])
        if status != 0:
            problems.append(f"{name}: check{' --fix' if fix else ''} exited {status}")
        if fix:
            after = subprocess.run([neura, "check", str(path)], capture_output=True, text=True, timeout=600)
            if after.returncode != 0:
                problems.append(f"{name}: the fixed file does not check clean: {after.stderr[:400]}")
        best = seconds if best is None else min(best, seconds)
    return best


def reported(neura: str, directory: Path, name: str, source: str, sites: int, problems: list[str]) -> float:
    """`neura check` of a file with `sites` retired character literals: it fails with E0290 at each, and no other
    error."""
    best = None
    for attempt in range(2):
        path = directory / f"{name}-{attempt}.nra"
        path.write_text(source, encoding="utf-8")
        start = time.monotonic()
        result = subprocess.run([neura, "check", "--color=never", str(path)], capture_output=True, text=True,
                                timeout=600)
        seconds = time.monotonic() - start
        found = result.stderr.count("error[E0290]")
        if result.returncode != 1 or found != sites or result.stderr.count("error[") != sites:
            problems.append(f"{name}: check exited {result.returncode} with {found} of {sites} E0290 errors")
        best = seconds if best is None else min(best, seconds)
    return best


def compare(neura: str, directory: Path, name: str, make, fix: bool, problems: list[str],
            sizes: tuple[int, int] = (SMALL, LARGE), errors: bool = False) -> None:
    small_sites, large_sites = sizes
    if errors:
        small = reported(neura, directory, f"{name}-{small_sites}", make(small_sites), small_sites, problems)
        large = reported(neura, directory, f"{name}-{large_sites}", make(large_sites), large_sites, problems)
    else:
        small = measure(neura, directory, f"{name}-{small_sites}", make(small_sites), fix, problems)
        large = measure(neura, directory, f"{name}-{large_sites}", make(large_sites), fix, problems)
    ratio = large / max(small, 1e-3)
    print(f"{name}: {small_sites} sites {small:.2f} s, {large_sites} sites {large:.2f} s, ratio {ratio:.1f}")
    if ratio >= RATIO:
        problems.append(f"{name}: {large_sites} sites take {ratio:.1f} times as long as {small_sites}, not about four")


def abandoned_sibling(neura: str, directory: Path, problems: list[str]) -> None:
    """The statement before the one that fails keeps its fix; the failing one's literal has none."""
    path = directory / "abandoned-sibling.nra"
    path.write_text("let f = func() -> int32 {\n"
                    "    let a: int32 = 'A';\n"
                    "    let b: int32 = 'B' + missing;\n"
                    "    return a + b;\n"
                    "};\n", encoding="utf-8")
    subprocess.run([neura, "check", "--fix", str(path)], capture_output=True, timeout=600)
    text = path.read_text(encoding="utf-8")
    if "let a: int32 = b'A' as int32;" not in text or "let b: int32 = 'B' + missing;" not in text:
        problems.append(f"abandoned-sibling: --fix wrote\n{text}")


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    neura = sys.argv[1]
    problems: list[str] = []
    with tempfile.TemporaryDirectory() as scratch:
        directory = Path(scratch)
        compare(neura, directory, "marked-calls", lambda n: calls(n, "&"), False, problems)
        compare(neura, directory, "unmarked-calls-fix", lambda n: calls(n, ""), True, problems)
        fixed = directory / f"unmarked-calls-fix-{SMALL}-0.nra"
        if fixed.read_text(encoding="utf-8").count("bump(&count);") != SMALL:
            problems.append("unmarked-calls-fix: the fix did not mark every call")
        compare(neura, directory, "append-fix", appends, True, problems)
        fixed = directory / f"append-fix-{SMALL}-0.nra"
        if fixed.read_text(encoding="utf-8").count("t += a + a;") != SMALL:
            problems.append("append-fix: the fix did not rewrite every statement")
        lines = (8_000, 32_000)
        compare(neura, directory, "characters", characters, False, problems, errors=True)
        compare(neura, directory, "character-list", character_list, False, problems, lines, errors=True)
        compare(neura, directory, "character-holes", character_holes, False, problems, lines, errors=True)
        compare(neura, directory, "characters-fix", characters, True, problems)
        fixed = directory / f"characters-fix-{SMALL}-0.nra"
        if fixed.read_text(encoding="utf-8").count("= b'A' as int32;") != SMALL:
            problems.append("characters-fix: the fix did not rewrite every literal")
        compare(neura, directory, "character-list-fix", character_list, True, problems, lines)
        compare(neura, directory, "character-holes-fix", character_holes, True, problems, lines)
        abandoned_sibling(neura, directory, problems)
    for problem in problems:
        print(f"FAIL: {problem}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
