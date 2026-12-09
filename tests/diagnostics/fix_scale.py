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
  * a '+' chain of 1,000 and of 4,000 operands (the syntax allows 4,096
    levels) whose first operand is an error, an unknown name or an optional
    access whose receiver's wrapper the loader adds on demand: each level
    of the chain once asked whether its failed operand was an `any` by
    lowering it again, which took time exponential in the operands;
  * array literals in square brackets, one per statement and all in one
    global: a valid program, whose literals lowering types without a note
    for the retired tuple spelling (E0288);
  * tuple literals in square brackets (E0288 at each), which `neura check
    --fix` writes in parentheses, and the fixed file checks clean;
  * character literals (E0290 at each), one per statement, all in one list
    and all in the holes of one interpolated string, which `neura check`
    reports, each with its fix, and which `neura check --fix` writes as byte
    literals, after which the file checks clean. A diagnostic shows the line
    that holds its literal, so on one line of n literals a renderer that
    walks the line for each takes time n squared; those two shapes compare
    8,000 sites with 32,000, where that would take minutes rather than hours;
  * file-level functions declared 'let' (E0582 at each), at 25,000 and at
    100,000 sites, which `neura check --fix` declares 'const', and the
    fixed file checks clean;
  * methods of one singleton declared 'let' (E0582 at each), which the fix
    declares 'const', and the fixed file checks clean;
  * file-level functions declared 'last' (E0582 at each, with no fix);
  * `import { ... } from M;` listing 4,000 and 16,000 exports of a module,
    with and without `as`, and a use of each listed name: a valid program.

It also checks a literal and a pattern nested 500 and 2,000 deep: an
array, a one-tuple, and a one-tuple pattern that a match takes apart. Each
level's type holds every level inside it, and the stages copy each node's
type, so these take time quadratic in the depth: the deeper must take less
than 32 times as long as the shallower. Sixteen is quadratic, and 64 is
cubic, as checking each level's type by copying or keying the whole of it
at each of its own levels was.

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
    return ("const bump = func(value: &int) {\n    ++value;\n};\nconst run = func {\n    let count = 1;\n" +
            f"    bump({mark}count);\n" * n + "};\n")


def appends(n: int) -> str:
    return ("const f = func(a: string) -> string {\n    let t = a;\n" + "    t ..= a .. a;\n" * n +
            "    return t;\n};\n")


def error_chain(n: int, first: str) -> str:
    return "const f = func(n: int64) -> string => " + " + ".join([first] + ['"a"'] * n) + ";\n"


def arrays(n: int) -> str:
    return ("const run = func() -> int32 {\n" + "".join(f"    let a{i}: int32[] = [{i}, 1];\n" for i in range(n)) +
            "    return 0;\n};\n")


def nested_arrays(n: int) -> str:
    return "let xs: int32[][] = [" + ", ".join(f"[{i}]" for i in range(n)) + "];\n"


def bracket_tuples(n: int) -> str:
    return ("const run = func() -> int32 {\n" +
            "".join(f"    let a{i}: (int32, int32) = [{i}, 1];\n" for i in range(n)) + "    return 0;\n};\n")


def nested_array(n: int) -> str:
    return "let t = " + "[" * n + "1" + "]" * n + ";\n"


def nested_tuple(n: int) -> str:
    value = "1"
    for _ in range(n):
        value = f"({value},)"
    return f"let t = {value};\n"


def nested_pattern(n: int) -> str:
    pattern, kind, value = "x", "int32", "1"
    for _ in range(n):
        pattern, kind, value = f"({pattern},)", f"({kind},)", f"({value},)"
    return f"let p: {kind} = {value};\nlet r = match (p) {{ {pattern} => 0, }};\n"


def characters(n: int) -> str:
    return "const f = func() {\n" + "".join(f"    let a{i}: int32 = 'A';\n" for i in range(n)) + "};\n"


def character_list(n: int) -> str:
    return "let a: int64[] = [" + ", ".join(["'A'"] * n) + "];\n"


def character_holes(n: int) -> str:
    return 'let s = $"' + "{'A'}" * n + '";\n'


def open_functions(n: int) -> str:
    return "".join(f"let f{i} = func -> int => {i};\n" for i in range(n))


def singleton_methods(n: int) -> str:
    return "const One = singleton (\n" + "".join(f"    export let m{i} = func -> int => {i};\n" for i in range(n)) + ");\n"


def last_functions(n: int) -> str:
    return "".join(f"last f{i} = func -> int => {i};\n" for i in range(n))


def listed_imports(directory: Path, n: int, alias: bool) -> str:
    """`import { f0, ... } from M;` (or `f0 as g0, ...`) listing n exports of
    a module written beside the program, and a use of each name: a valid
    program, whose names lowering finds without a scan of the list."""
    module = f"Listed{n}"
    (directory / f"listed{n}.nra").write_text(
        f"let {module} = module (\n" + "".join(f"    export let f{i} = func() -> int32 => {i};\n" for i in range(n)) +
        ");\n", encoding="utf-8")
    bound = "g" if alias else "f"
    return ("import { " + ", ".join(f"f{i} as g{i}" if alias else f"f{i}" for i in range(n)) + f" }} from {module};\n" +
            "const run = func() -> int32 {\n" + "".join(f"    let v{i} = {bound}{i}();\n" for i in range(n)) +
            "    return 0;\n};\n")


def timed(arguments: list[str]) -> tuple[int, float]:
    start = time.monotonic()
    result = subprocess.run(arguments, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=600)
    return result.returncode, time.monotonic() - start


def measure(neura: str, directory: Path, name: str, source, fix: bool, problems: list[str],
            error: str = "") -> float:
    best = None
    for attempt in range(2):
        path = directory / f"{name}-{attempt}.nra"
        path.write_text(source, encoding="utf-8")
        if error:
            start = time.monotonic()
            result = subprocess.run([neura, "check", str(path)], capture_output=True, text=True, timeout=600)
            seconds = time.monotonic() - start
            if f"error[{error}]" not in result.stderr:
                problems.append(f"{name}: expected {error}: {result.stderr[:400]}")
            best = seconds if best is None else min(best, seconds)
            continue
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
            sizes: tuple[int, int] = (SMALL, LARGE), error: str = "", errors: bool = False) -> None:
    low, high = sizes
    if errors:
        small = reported(neura, directory, f"{name}-{low}", make(low), low, problems)
        large = reported(neura, directory, f"{name}-{high}", make(high), high, problems)
    else:
        small = measure(neura, directory, f"{name}-{low}", make(low), fix, problems, error)
        large = measure(neura, directory, f"{name}-{high}", make(high), fix, problems, error)
    ratio = large / max(small, 1e-3)
    print(f"{name}: {low} sites {small:.2f} s, {high} sites {large:.2f} s, ratio {ratio:.1f}")
    if ratio >= RATIO:
        problems.append(f"{name}: {high} sites take {ratio:.1f} times as long as {low}, not about four")


def abandoned_sibling(neura: str, directory: Path, problems: list[str]) -> None:
    """The statement before the one that fails keeps its fix; the failing one's literal has none."""
    path = directory / "abandoned-sibling.nra"
    path.write_text("const f = func() -> int32 {\n"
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
        compare(neura, directory, "error-chain", lambda n: error_chain(n, "missing"), False, problems,
                (1_000, 4_000), "E0304")
        compare(neura, directory, "restart-chain",
                lambda n: error_chain(n, '(n.checked_add(1)?.to_string() ?? "x")'), False, problems,
                (1_000, 4_000), "E0494")
        fixed = directory / f"append-fix-{SMALL}-0.nra"
        if fixed.read_text(encoding="utf-8").count("t += a + a;") != SMALL:
            problems.append("append-fix: the fix did not rewrite every statement")
        compare(neura, directory, "arrays", arrays, False, problems)
        compare(neura, directory, "nested-arrays", nested_arrays, False, problems)
        compare(neura, directory, "bracket-tuples-fix", bracket_tuples, True, problems)
        fixed = directory / f"bracket-tuples-fix-{SMALL}-0.nra"
        if fixed.read_text(encoding="utf-8").count(", 1);") != SMALL:
            problems.append("bracket-tuples-fix: the fix did not rewrite every literal")
        for name, make in (("nested-array", nested_array), ("nested-tuple", nested_tuple),
                           ("nested-pattern", nested_pattern)):
            shallow = measure(neura, directory, f"{name}-500", make(500), False, problems)
            deep = measure(neura, directory, f"{name}-2000", make(2000), False, problems)
            ratio = deep / max(shallow, 1e-3)
            print(f"{name}: depth 500 {shallow:.2f} s, depth 2000 {deep:.2f} s, ratio {ratio:.1f}")
            if ratio >= 32.0:
                problems.append(f"{name}: depth 2000 takes {ratio:.1f} times as long as depth 500, not about 16")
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
        compare(neura, directory, "closed-fix", open_functions, True, problems, (25_000, 100_000))
        fixed = directory / "closed-fix-25000-0.nra"
        if fixed.read_text(encoding="utf-8").count("const f") != 25_000:
            problems.append("closed-fix: the fix did not declare every function 'const'")
        compare(neura, directory, "singleton-fix", singleton_methods, True, problems)
        fixed = directory / f"singleton-fix-{SMALL}-0.nra"
        if fixed.read_text(encoding="utf-8").count("export const m") != SMALL:
            problems.append("singleton-fix: the fix did not declare every method 'const'")
        compare(neura, directory, "last-functions", last_functions, False, problems, error="E0582")
        compare(neura, directory, "listed-imports", lambda n: listed_imports(directory, n, False), False, problems,
                (4_000, 16_000))
        compare(neura, directory, "listed-import-aliases", lambda n: listed_imports(directory, n, True), False,
                problems, (4_000, 16_000))
    for problem in problems:
        print(f"FAIL: {problem}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
