#!/usr/bin/env python3
"""Checks and fixes do work linear in the number of sites.

Generates each program here at three sizes, n, 2n and 4n sites, and runs
`neura check` (or `neura check --fix`) on each with NEURA_TEST_WORK_COUNTS
set, so that the compiler reports exact counts of the units of work the
cases below once did in time quadratic or worse (util/work_counts.hpp):
expressions lowered, `import { ... }` names read, diagnostics compared to
drop a repeat, edits tested for a conflict, characters written to apply
edits, characters of a line measured to print a diagnostic, and type key
characters and type nodes built. For each count, with c(n), c(2n) and c(4n),
the growth from 2n to 4n must be at most twice the growth from n to 2n,
plus a small allowance: a linear count grows by exactly twice as much, one
of n log n by twice as much and 2n more, and a quadratic one by four times
as much. Counts are exact, so the result does not depend on the machine or
its load; work the counts leave out is not checked. Names and numbers in the
programs have a fixed width, so that a count of characters grows with the
sites alone. The programs:

  * calls that bind a place as a reference, written with '&': a valid
    program, which `neura check` accepts, whatever notes lowering keeps of
    the marks;
  * the same calls without '&' (E0286 at each), which `neura check --fix`
    marks, and the fixed file checks clean;
  * the statement `t ..= a .. a;` (E0287 at each), which `neura check --fix`
    writes with '+=' and '+', and the fixed file checks clean;
  * a '+' chain of 1,000, 2,000 and 4,000 operands (the syntax allows 4,096
    levels) whose first operand is an error, an unknown name or an optional
    access whose receiver's wrapper the loader adds on demand: each level
    of the chain once asked whether its failed operand was an `any` by
    lowering it again, which took time exponential in the operands;
  * array literals in square brackets, one per statement and all in one
    global: a valid program, whose literals lowering types without a note
    for the retired tuple spelling (E0288);
  * tuple literals in square brackets (E0288 at each), which `neura check
    --fix` writes in parentheses, and the fixed file checks clean;
  * character literals, one per statement, all in one list and all in the
    holes of one interpolated string: a valid program, each literal a `char`
    (docs/lang/Types.md, Characters);
  * uses of the retired class Character (E0587 at each), which `neura check
    --fix` writes with `char`, after which the file checks clean and a
    second `--fix` leaves it unchanged; and `new character.Character(65)`
    many times in one list, which `neura check` reports, each with its fix.
    A diagnostic shows the line that holds its site, so on one line of n
    sites a renderer that measures the line for each measures n squared
    characters;
  * `match.is` (E0299 at each), which `neura check --fix` writes as
    `match`, and a `_` arm after an arm that covers every value (E0491 at
    each), which the fix removes; the fixed files check clean, and a second
    `--fix` leaves them as they are;
  * file-level functions declared 'let' (E0582 at each), at 25,000 and at
    100,000 sites, which `neura check --fix` declares 'const', and the
    fixed file checks clean;
  * methods of one singleton declared 'let' (E0582 at each), which the fix
    declares 'const', and the fixed file checks clean;
  * file-level functions declared 'last' (E0582 at each, with no fix);
  * `import { ... } from M;` listing 4,000, 8,000 and 16,000 exports of a
    module, with and without `as`, and a use of each listed name: a valid
    program.

It also checks a literal and a pattern nested 500, 1,000 and 2,000 deep: an
array, a one-tuple, and a one-tuple pattern that a match takes apart. Each
level's type holds every level inside it, and the stages copy each node's
type, so these do work quadratic in the depth: the growth from 1,000 to
2,000 must be at most four times the growth from 500 to 1,000, plus the
allowance. Eight times is cubic, as checking each level's type by copying or
keying the whole of it at each of its own levels was.

It also checks that `neura check --fix` writes the fix of a use of the
retired class in a statement that completed, beside one in a statement that
lowering left at an error, whose use it leaves as written.

Usage: fix_scale.py <neura>
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

SMALL = 16_000
# The growth beyond its linear (or quadratic) share that a count may have:
# a hundredth of its first growth, and at least 16 units for a count that
# barely grows. A count of n log n exceeds its share by about 2/log2(n) of
# its first growth, an eighth at 16,000 sites.
ALLOWANCE = 0.01
ALLOWANCE_UNITS = 16


def name(i: int) -> str:
    """A fixed-width suffix for the i-th site."""
    return f"{i:06d}"


def number(i: int) -> int:
    """A fixed-width integer literal for the i-th site."""
    return 1_000_000 + i


def calls(n: int, mark: str) -> str:
    return ("const bump = func(value: &int) {\n    ++value;\n};\nconst run = func {\n    let count = 1;\n" +
            f"    bump({mark}count);\n" * n + "};\n")


def appends(n: int) -> str:
    return ("const f = func(a: string) -> string {\n    let t = a;\n" + "    t ..= a .. a;\n" * n +
            "    return t;\n};\n")


def error_chain(n: int, first: str) -> str:
    return "const f = func(n: int64) -> string => " + " + ".join([first] + ['"a"'] * n) + ";\n"


def arrays(n: int) -> str:
    return ("const run = func() -> int32 {\n" + "".join(f"    let a{name(i)}: int32[] = [{number(i)}, 1];\n" for i in range(n)) +
            "    return 0;\n};\n")


def nested_arrays(n: int) -> str:
    return "let xs: int32[][] = [" + ", ".join(f"[{number(i)}]" for i in range(n)) + "];\n"


def bracket_tuples(n: int) -> str:
    return ("const run = func() -> int32 {\n" +
            "".join(f"    let a{name(i)}: (int32, int32) = [{number(i)}, 1];\n" for i in range(n)) + "    return 0;\n};\n")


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


MATCH_CLASSES = "let Shape = class (\n    export let sides: int = 0;\n);\n"


def match_is(n: int) -> str:
    return MATCH_CLASSES + "".join(f"const f{name(i)} = func(s: Shape?) -> int => match.is (s) {{\n"
                                   "    nil => 0,\n    t: Shape => t.sides,\n};\n" for i in range(n))


def fallbacks(n: int) -> str:
    return MATCH_CLASSES + "".join(f"const f{name(i)} = func(s: Shape) -> int => match (s) {{\n"
                                   "    t: Shape => t.sides,\n    _ => 0,\n};\n" for i in range(n))


def fixed_twice(neura: str, directory: Path, name: str, problems: list[str]) -> str:
    """The text of a fixed file, after a second `--fix` that must leave it as it is."""
    path = directory / f"{name}.nra"
    text = path.read_text(encoding="utf-8")
    subprocess.run([neura, "check", "--fix", str(path)], capture_output=True, timeout=600)
    if path.read_text(encoding="utf-8") != text:
        problems.append(f"{name}: a second --fix changed the file")
    return text


def characters(n: int) -> str:
    return "const f = func() {\n" + "".join(f"    let a{name(i)}: char = 'A';\n" for i in range(n)) + "};\n"


def character_list(n: int) -> str:
    return "let a: char[] = [" + ", ".join(["'A'"] * n) + "];\n"


def character_holes(n: int) -> str:
    return 'let s = $"' + "{'A'}" * n + '";\n'


def retired_characters(n: int) -> str:
    return ("import Std.Core.Character as character;\nconst f = func() {\n" +
            "".join(f"    let c{name(i)}: character.Character = new character.Character({number(i)});\n"
                    f"    let u{name(i)} = c{name(i)}.code_point;\n" for i in range(n)) + "};\n")


def retired_character_list(n: int) -> str:
    return ("import Std.Core.Character as character;\nlet a: char[] = [" +
            ", ".join(["new character.Character(65)"] * n) + "];\n")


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
        f"let {module} = module (\n" + "".join(f"    export let f{name(i)} = func() -> int32 => {number(i)};\n" for i in range(n)) +
        ");\n", encoding="utf-8")
    bound = "g" if alias else "f"
    return ("import { " + ", ".join(f"f{name(i)} as g{name(i)}" if alias else f"f{name(i)}" for i in range(n)) + f" }} from {module};\n" +
            "const run = func() -> int32 {\n" + "".join(f"    let v{name(i)} = {bound}{name(i)}();\n" for i in range(n)) +
            "    return 0;\n};\n")


def counted(arguments: list[str], directory: Path, name: str) -> tuple[subprocess.CompletedProcess, dict[str, int]]:
    """Runs `arguments` with the work counts on; its result and the counts."""
    path = directory / f"{name}.counts"
    environment = dict(os.environ, NEURA_TEST_WORK_COUNTS=str(path))
    result = subprocess.run(arguments, capture_output=True, text=True, timeout=600, env=environment)
    counts = {}
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            key, value = line.split()
            counts[key] = int(value)
    return result, counts


def measure(neura: str, directory: Path, name: str, source, fix: bool, problems: list[str],
            error: str = "") -> dict[str, int]:
    path = directory / f"{name}.nra"
    path.write_text(source, encoding="utf-8")
    command = [neura, "check", "--fix", str(path)] if fix else [neura, "check", str(path)]
    result, counts = counted(command, directory, name)
    if error:
        if f"error[{error}]" not in result.stderr:
            problems.append(f"{name}: expected {error}: {result.stderr[:400]}")
    elif result.returncode != 0:
        problems.append(f"{name}: check{' --fix' if fix else ''} exited {result.returncode}")
    if fix:
        after = subprocess.run([neura, "check", str(path)], capture_output=True, text=True, timeout=600)
        if after.returncode != 0:
            problems.append(f"{name}: the fixed file does not check clean: {after.stderr[:400]}")
    return counts


def reported(neura: str, directory: Path, name: str, source: str, sites: int, problems: list[str]) -> dict[str, int]:
    """`neura check` of a file with `sites` uses of the retired class: it fails with E0587 at each, and no other
    error."""
    path = directory / f"{name}.nra"
    path.write_text(source, encoding="utf-8")
    result, counts = counted([neura, "check", "--color=never", str(path)], directory, name)
    found = result.stderr.count("error[E0587]")
    if result.returncode != 1 or found != sites or result.stderr.count("error[") != sites:
        problems.append(f"{name}: check exited {result.returncode} with {found} of {sites} E0587 errors")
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


def compare(neura: str, directory: Path, name: str, make, fix: bool, problems: list[str],
            smallest: int = SMALL, error: str = "", errors: bool = False) -> None:
    sizes = (smallest, 2 * smallest, 4 * smallest)
    if errors:
        counts = [reported(neura, directory, f"{name}-{n}", make(n), n, problems) for n in sizes]
    else:
        counts = [measure(neura, directory, f"{name}-{n}", make(n), fix, problems, error) for n in sizes]
    grows(name, sizes, counts, 2, problems)


def abandoned_sibling(neura: str, directory: Path, problems: list[str]) -> None:
    """The statement before the one that fails keeps its fix; the failing one's use has none."""
    path = directory / "abandoned-sibling.nra"
    path.write_text("import Std.Core.Character as character;\n"
                    "const f = func() -> uint32 {\n"
                    "    let a = new character.Character(65);\n"
                    "    let b = new character.Character(missing);\n"
                    "    return a as uint32;\n"
                    "};\n", encoding="utf-8")
    subprocess.run([neura, "check", "--fix", str(path)], capture_output=True, timeout=600)
    text = path.read_text(encoding="utf-8")
    if "let a = 65 as char;" not in text or "let b = new character.Character(missing);" not in text:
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
        fixed = directory / f"unmarked-calls-fix-{SMALL}.nra"
        if fixed.read_text(encoding="utf-8").count("bump(&count);") != SMALL:
            problems.append("unmarked-calls-fix: the fix did not mark every call")
        compare(neura, directory, "append-fix", appends, True, problems)
        compare(neura, directory, "error-chain", lambda n: error_chain(n, "missing"), False, problems,
                1_000, "E0304")
        compare(neura, directory, "restart-chain",
                lambda n: error_chain(n, '((n.checked_add(1) ?? 0)?.to_string() ?? "x")'), False, problems,
                1_000, "E0494")
        fixed = directory / f"append-fix-{SMALL}.nra"
        if fixed.read_text(encoding="utf-8").count("t += a + a;") != SMALL:
            problems.append("append-fix: the fix did not rewrite every statement")
        compare(neura, directory, "arrays", arrays, False, problems)
        compare(neura, directory, "nested-arrays", nested_arrays, False, problems)
        compare(neura, directory, "bracket-tuples-fix", bracket_tuples, True, problems)
        fixed = directory / f"bracket-tuples-fix-{SMALL}.nra"
        if fixed.read_text(encoding="utf-8").count(", 1);") != SMALL:
            problems.append("bracket-tuples-fix: the fix did not rewrite every literal")
        for name, make in (("nested-array", nested_array), ("nested-tuple", nested_tuple),
                           ("nested-pattern", nested_pattern)):
            depths = (500, 1_000, 2_000)
            counts = [measure(neura, directory, f"{name}-{depth}", make(depth), False, problems) for depth in depths]
            grows(name, depths, counts, 4, problems)
        lines = 8_000
        compare(neura, directory, "characters", characters, False, problems)
        compare(neura, directory, "character-list", character_list, False, problems, lines)
        compare(neura, directory, "character-holes", character_holes, False, problems, lines)
        retired = 2_000
        compare(neura, directory, "retired-characters-fix", retired_characters, True, problems, retired)
        fixed = directory / f"retired-characters-fix-{retired}.nra"
        text = fixed.read_text(encoding="utf-8")
        if text.count(" as char;") != retired or text.count(" as uint32);") != retired or "Character(" in text:
            problems.append("retired-characters-fix: the fix did not rewrite every use")
        subprocess.run([neura, "check", "--fix", str(fixed)], capture_output=True, timeout=600)
        if fixed.read_text(encoding="utf-8") != text:
            problems.append("retired-characters-fix: a second --fix changed the fixed file")
        compare(neura, directory, "retired-character-list", retired_character_list, False, problems, lines, errors=True)
        abandoned_sibling(neura, directory, problems)
        compare(neura, directory, "match-is-fix", match_is, True, problems)
        text = fixed_twice(neura, directory, f"match-is-fix-{SMALL}", problems)
        if text.count("=> match (s) {") != SMALL or "match.is" in text:
            problems.append("match-is-fix: the fix did not rewrite every match.is")
        compare(neura, directory, "fallback-fix", fallbacks, True, problems)
        text = fixed_twice(neura, directory, f"fallback-fix-{SMALL}", problems)
        if "_ =>" in text or text.count("    t: Shape => t.sides,\n};\n") != SMALL:
            problems.append("fallback-fix: the fix did not remove every '_' arm")
        compare(neura, directory, "closed-fix", open_functions, True, problems, 25_000)
        fixed = directory / "closed-fix-25000.nra"
        if fixed.read_text(encoding="utf-8").count("const f") != 25_000:
            problems.append("closed-fix: the fix did not declare every function 'const'")
        compare(neura, directory, "singleton-fix", singleton_methods, True, problems)
        fixed = directory / f"singleton-fix-{SMALL}.nra"
        if fixed.read_text(encoding="utf-8").count("export const m") != SMALL:
            problems.append("singleton-fix: the fix did not declare every method 'const'")
        compare(neura, directory, "last-functions", last_functions, False, problems, error="E0582")
        compare(neura, directory, "listed-imports", lambda n: listed_imports(directory, n, False), False, problems,
                4_000)
        compare(neura, directory, "listed-import-aliases", lambda n: listed_imports(directory, n, True), False,
                problems, 4_000)
    for problem in problems:
        print(f"FAIL: {problem}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
