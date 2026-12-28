#!/usr/bin/env python3
"""Checks and fixes do work linear in the number of sites.

Generates each program here at three sizes, n, 2n and 4n sites, and runs
`neura check` (or `neura check --fix`) on each with NEURA_TEST_WORK_COUNTS
set, so that the compiler reports exact counts of the units of work the
cases below once did in time quadratic or worse (util/work_counts.hpp):
expressions lowered, `import { ... }` names read, diagnostics compared to
drop a repeat, edits tested for a conflict, characters written to apply
edits, characters of a line measured to print a diagnostic, type key
characters and type nodes built, and nodes the purity analysis walked. For each count, with c(n), c(2n) and c(4n),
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
  * one runnable program of matches whose `_` arm is unreachable (E0491 at
    each; the fix removes it, in the layouts the fix handles: alone on its
    line with and without a line comment, last without a comma, on one line,
    with a member-chain value, a `return` body or an empty body, after arms
    for every variant of an enum with and without payloads) beside
    matches whose `_` arm is reachable and must stay (after a type arm of a
    derived class, a guarded arm, a `nil` arm of an optional, a literal arm,
    a partial enum, Boolean or tuple, and an 8-bit integer match that omits
    one of the 256 values). See `no_reachable_arm_removed` below;
  * file-level functions declared 'let' (E0582 at each), at 25,000 and at
    100,000 sites, which `neura check --fix` declares 'const', and the
    fixed file checks clean;
  * methods of one singleton declared 'let' (E0582 at each), which the fix
    declares 'const', and the fixed file checks clean;
  * file-level functions declared 'last' (E0582 at each, with no fix);
  * one function that calls every other function and is declared before them:
    a valid program. The purity analysis walks a caller after its callees; a
    caller walked again for each callee does work quadratic in the calls;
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

It also checks that no `--fix` removes a reachable arm. A generated
program calls each of its matches with an input for every arm that can run,
and prints which arm ran. The program is refused before the fix, because
each `_` arm after an arm that covers every value is E0491. So the matches
whose `_` arm is reachable are run alone first, and their output recorded;
then `neura check --fix` fixes the whole program, which must equal the text
the generator expects (the unreachable arms gone, every other byte kept),
and a second `--fix` must change nothing. The fixed program is built and
run, and its output must equal, for every call, the value of the arm that
the language rules pick (the first arm whose pattern fits and whose guard
holds, written beside the call in the generator), and for the matches that
were run alone, the output recorded before. A file that the compiler refuses
for another reason, an arm that repeats a value of an 8-bit match, keeps its
`_` arm under `--fix`.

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


REACH_HEADER = """import Std.Io.Console as console;
import Std.Program as program;

let Shape = class (
    export let sides: int = 0;
);
let Circle = class : Shape (
    export let radius: int = 1;
);
const Color = enum (Red, Green);
const Mark = enum (Dot(int), Dash(int));
const code = func(color: Color) -> int => match (color) {
    Color.Red => 10,
    Color.Green => 20,
};
"""

# Each case: (label, function text before the fix, function text after it, calls). A call is
# (what it runs, the argument text, the arm it reaches as the value the function returns). A match that the fix
# leaves has the same text before and after.
SHAPES = {"circle": "new Circle()", "shape": "new Shape()"}


def removable_cases() -> list[tuple[str, str, str, list[tuple[str, str, int]]]]:
    cases = []

    def case(label: str, before: str, after: str, calls: list[tuple[str, str, int]]) -> None:
        cases.append((label, before, after, calls))

    def shapes(label: str, circle: int, shape: int) -> list[tuple[str, str, int]]:
        return [(f"{label}.circle", SHAPES["circle"], circle), (f"{label}.shape", SHAPES["shape"], shape)]

    case("r1", "const r1 = func(s: Shape) -> int => match (s) {\n    Circle => 1,\n    Shape => 2,\n    _ => 9,\n};\n",
         "const r1 = func(s: Shape) -> int => match (s) {\n    Circle => 1,\n    Shape => 2,\n};\n", shapes("r1", 1, 2))
    # A member chain is the value of the removed arm.
    case("r2", "const r2 = func(s: Shape) -> Color => match (s) {\n    Circle => Color.Red,\n    Shape => Color.Green,\n"
               "    _ => Color.Red,\n};\n",
         "const r2 = func(s: Shape) -> Color => match (s) {\n    Circle => Color.Red,\n    Shape => Color.Green,\n};\n",
         [("r2.circle", f"code(r2({SHAPES['circle']}))", 10), ("r2.shape", f"code(r2({SHAPES['shape']}))", 20)])
    # A `return` body and an empty body.
    case("r3", "const r3 = func(s: Shape) -> int {\n    match (s) {\n        Circle => { return 1; },\n"
               "        Shape => { return 2; },\n        _ => { return 3; },\n    }\n    return 4;\n};\n",
         "const r3 = func(s: Shape) -> int {\n    match (s) {\n        Circle => { return 1; },\n"
         "        Shape => { return 2; },\n    }\n    return 4;\n};\n", shapes("r3", 1, 2))
    case("r4", "const r4 = func(s: Shape) -> int {\n    let r = 0;\n    match (s) {\n        Circle => { r = 1; },\n"
               "        Shape => { r = 2; },\n        _ => { },\n    }\n    return r;\n};\n",
         "const r4 = func(s: Shape) -> int {\n    let r = 0;\n    match (s) {\n        Circle => { r = 1; },\n"
         "        Shape => { r = 2; },\n    }\n    return r;\n};\n", shapes("r4", 1, 2))
    case("r5", "const r5 = func(n: int) -> int => match (n) {\n    m: int => m + 1,\n    _ => -1,\n};\n",
         "const r5 = func(n: int) -> int => match (n) {\n    m: int => m + 1,\n};\n",
         [("r5.five", "5", 6), ("r5.minus", "-3", -2)])
    case("r6", "const r6 = func(s: Shape?) -> int => match (s) {\n    nil => 0,\n    t: Shape => t.sides + 1,\n    _ => 99,\n};\n",
         "const r6 = func(s: Shape?) -> int => match (s) {\n    nil => 0,\n    t: Shape => t.sides + 1,\n};\n",
         [("r6.none", "none", 0), ("r6.some", SHAPES["shape"], 1)])
    # Arms for every variant of an enum, with and without payloads.
    case("r7", "const r7 = func(c: Color) -> int => match (c) {\n    Color.Red => 1,\n    Color.Green => 2,\n    _ => 0,\n};\n",
         "const r7 = func(c: Color) -> int => match (c) {\n    Color.Red => 1,\n    Color.Green => 2,\n};\n",
         [("r7.red", "Color.Red", 1), ("r7.green", "Color.Green", 2)])
    case("r20", "const r20 = func(m: Mark) -> int => match (m) { Mark.Dot(n) => n, Mark.Dash(n) => n + 1, _ => -1, };\n",
         "const r20 = func(m: Mark) -> int => match (m) { Mark.Dot(n) => n, Mark.Dash(n) => n + 1, };\n",
         [("r20.dot", "Mark.Dot(4)", 4), ("r20.dash", "Mark.Dash(4)", 5)])
    case("r8", "const r8 = func(b: bool) -> int => match (b) {\n    true => 1,\n    false => 2,\n    _ => 0,\n};\n",
         "const r8 = func(b: bool) -> int => match (b) {\n    true => 1,\n    false => 2,\n};\n",
         [("r8.true", "true", 1), ("r8.false", "false", 2)])
    # A line comment ends the removed arm's line; a comment on a kept arm stays.
    case("r9", "const r9 = func(s: Shape) -> int => match (s) {\n    Circle => 1, // round\n    Shape => 2,\n"
               "    _ => -1, // never\n};\n",
         "const r9 = func(s: Shape) -> int => match (s) {\n    Circle => 1, // round\n    Shape => 2,\n};\n",
         shapes("r9", 1, 2))
    # The last arm without a comma, with and without a comment.
    case("r10", "const r10 = func(s: Shape) -> int => match (s) {\n    Circle => 1,\n    Shape => 2,\n    _ => -1\n};\n",
         "const r10 = func(s: Shape) -> int => match (s) {\n    Circle => 1,\n    Shape => 2\n};\n", shapes("r10", 1, 2))
    case("r11", "const r11 = func(s: Shape) -> int => match (s) {\n    Circle => 1,\n    Shape => 2,\n    _ => -1 // never\n};\n",
         "const r11 = func(s: Shape) -> int => match (s) {\n    Circle => 1,\n    Shape => 2\n};\n", shapes("r11", 1, 2))
    # One line, with a comma and without.
    case("r12", "const r12 = func(s: Shape) -> int => match (s) { Circle => 1, Shape => 2, _ => -1, };\n",
         "const r12 = func(s: Shape) -> int => match (s) { Circle => 1, Shape => 2, };\n", shapes("r12", 1, 2))
    case("r13", "const r13 = func(s: Shape) -> int => match (s) { Circle => 1, Shape => 2, _ => -1 };\n",
         "const r13 = func(s: Shape) -> int => match (s) { Circle => 1, Shape => 2 };\n", shapes("r13", 1, 2))
    # The arm's value on the next line.
    case("r14", "const r14 = func(s: Shape) -> int => match (s) {\n    Circle => 1,\n    Shape => 2,\n    _ =>\n        -1,\n};\n",
         "const r14 = func(s: Shape) -> int => match (s) {\n    Circle => 1,\n    Shape => 2,\n};\n", shapes("r14", 1, 2))
    return cases


def kept_cases() -> list[tuple[str, str, str, list[tuple[str, str, int]]]]:
    """Matches whose `_` arm a value reaches: none of them is changed."""
    cases = []

    def case(label: str, text: str, calls: list[tuple[str, str, int]]) -> None:
        cases.append((label, text, text, calls))

    case("n1", "const n1 = func(s: Shape) -> int => match (s) {\n    Circle => 1,\n    _ => 2,\n};\n",
         [("n1.circle", SHAPES["circle"], 1), ("n1.shape", SHAPES["shape"], 2)])
    case("n2", "const n2 = func(n: int) -> int => match (n) {\n    m: int if m > 0 => 1,\n    _ => 2,\n};\n",
         [("n2.positive", "5", 1), ("n2.negative", "-5", 2)])
    case("n3", "const n3 = func(s: Shape?) -> int => match (s) {\n    nil => 1,\n    _ => 2,\n};\n",
         [("n3.none", "none", 1), ("n3.some", SHAPES["shape"], 2)])
    case("n4", "const n4 = func(n: int) -> int => match (n) {\n    0 => 1,\n    1 => 2,\n    _ => 3,\n};\n",
         [("n4.zero", "0", 1), ("n4.one", "1", 2), ("n4.other", "7", 3)])
    case("n5", "const n5 = func(t: string) -> int => match (t) {\n    \"a\" => 1,\n    _ => 2, // other\n};\n",
         [("n5.a", "\"a\"", 1), ("n5.b", "\"b\"", 2)])
    case("n6", "const n6 = func(c: Color) -> int => match (c) {\n    Color.Red => 1,\n    _ => 2,\n};\n",
         [("n6.red", "Color.Red", 1), ("n6.green", "Color.Green", 2)])
    case("n7", "const n7 = func(a: Color, b: Color) -> int => match ((a, b)) {\n    (Color.Red, _) => 1,\n    _ => 2,\n};\n",
         [("n7.red", "Color.Red, Color.Green", 1), ("n7.green", "Color.Green, Color.Red", 2)])
    case("n8", "const n8 = func(b: bool) -> int => match (b) {\n    true => 1,\n    _ => 2,\n};\n",
         [("n8.true", "true", 1), ("n8.false", "false", 2)])
    case("n9", "const n9 = func(s: Shape?) -> int => match (s) {\n    c: Circle => 1,\n    _ => 2,\n};\n",
         [("n9.circle", SHAPES["circle"], 1), ("n9.shape", SHAPES["shape"], 2), ("n9.none", "none", 2)])
    case("n10", "const n10 = func(v: any) -> int => match (v) {\n    x: int => 1,\n    _ => 2,\n};\n",
         [("n10.int", "5", 1), ("n10.string", "\"t\"", 2)])
    case("n11", "const n11 = func(s: Shape) -> int => match (s) { Circle => 1, _ => 2, };\n",
         [("n11.circle", SHAPES["circle"], 1), ("n11.shape", SHAPES["shape"], 2)])
    # An 8-bit integer match that omits one value: its `_` arm is reached by that value alone.
    omitted = 11
    arms = "".join(f"    {i} => {i},\n" for i in range(-128, 128) if i != omitted)
    case("n12", f"const n12 = func(v: int8) -> int => match (v) {{\n{arms}    _ => -1,\n}};\n",
         [("n12.omitted", f"{omitted} as int8", -1), ("n12.low", "-128 as int8", -128), ("n12.high", "127 as int8", 127),
          ("n12.next", f"{omitted + 1} as int8", omitted + 1)])
    return cases


def run_program(neura: str, directory: Path, name: str, source: str, problems: list[str]) -> list[str] | None:
    """Builds the source and runs it: the lines it prints, or None after a problem."""
    path = directory / f"{name}.nra"
    image = directory / f"{name}.nvr"
    path.write_text(source, encoding="utf-8")
    built = subprocess.run([neura, "build", str(path), "-o", str(image)], capture_output=True, text=True, timeout=600)
    if built.returncode != 0:
        problems.append(f"{name}: build failed: {built.stderr[:600]}")
        return None
    ran = subprocess.run([neura, "run", str(image)], capture_output=True, text=True, timeout=600)
    if ran.returncode != 0:
        problems.append(f"{name}: run exited {ran.returncode}: {ran.stderr[:400]}")
        return None
    return ran.stdout.splitlines()


def no_reachable_arm_removed(neura: str, directory: Path, problems: list[str]) -> None:
    """No `--fix` removes a reachable arm (the program described above)."""
    removable, kept = removable_cases(), kept_cases()
    def lines(cases) -> list[tuple[str, str]]:
        """(printed line, expected output line) of every call."""
        result = []
        for label, _before, _after, calls in cases:
            for what, arguments, expected in calls:
                result.append((what, f"{what} {expected}"))
        return result

    def main_calls(cases) -> list[tuple[str, str, str]]:
        result = []
        for label, _before, _after, calls in cases:
            for what, arguments, _expected in calls:
                # An argument that is a whole call (`code(r2(...))`) is written as it is.
                text = arguments if arguments.startswith("code(") else f"{label}({arguments})"
                result.append((what, "", text))
        return result

    def source(cases, after: bool) -> str:
        functions = [after_text if after else before for _l, before, after_text, _c in cases]
        calls = "".join(f'        console.println("{what} {{}}", {text});\n' for what, _x, text in main_calls(cases))
        return (REACH_HEADER + "".join("\n" + text for text in functions) +
                "\nexport let Main = module : program.Entry (\n"
                "    export let main = func(args: string[]) -> program.ExitCode {\n"
                "        let none: Shape? = nil;\n" + calls + "        return program.ExitCode.Ok;\n    };\n);\n")

    expected_all = [line for _w, line in lines(removable + kept)]
    expected_kept = [line for _w, line in lines(kept)]
    # (1) The matches that stay, alone: they check, and what they print is recorded.
    alone = run_program(neura, directory, "reach-kept-alone", source(kept, False), problems)
    if alone is None:
        return
    if alone != expected_kept:
        problems.append("reach: the kept matches alone print\n" + "\n".join(alone) + "\nbut the model picks\n" +
                        "\n".join(expected_kept))
    # The whole program is refused before the fix: E0491 at each unreachable arm.
    path = directory / "reach.nra"
    path.write_text(source(removable + kept, False), encoding="utf-8")
    refused = subprocess.run([neura, "check", str(path)], capture_output=True, text=True, timeout=600)
    if refused.stderr.count("error[E0491]") != len(removable) or refused.stderr.count("error[") != len(removable):
        problems.append(f"reach: expected {len(removable)} errors, all E0491, before the fix; found "
                        f"{refused.stderr.count('error[E0491]')} of {refused.stderr.count('error[')}: "
                        f"{refused.stderr[-600:]}")
    # (2) The fix, (6) a second fix.
    subprocess.run([neura, "check", "--fix", str(path)], capture_output=True, timeout=600)
    fixed_text = fixed_twice(neura, directory, "reach", problems)
    wanted = source(removable + kept, True)
    if fixed_text != wanted:
        problems.append("reach: the fixed program is not the one expected: the fix removed or kept the wrong text")
    for label, before, after, _calls in kept:
        if before not in fixed_text:
            problems.append(f"reach: the fix changed the kept match {label}")
    # (3) The fixed program runs, and (4) prints what the model picks, with the recorded lines for the kept matches.
    ran = run_program(neura, directory, "reach-fixed", fixed_text, problems)
    if ran is None:
        return
    if ran != expected_all:
        problems.append("reach: the fixed program prints\n" + "\n".join(ran) + "\nbut the model picks\n" +
                        "\n".join(expected_all))
    if [line for line in ran if line.split(".")[0].startswith("n")] != alone:
        problems.append("reach: the kept matches print differently after the fix")
    reach_fixzero(neura, directory, problems)


def reach_fixzero(neura: str, directory: Path, problems: list[str]) -> None:
    """An 8-bit match that omits 11, with an arm `010` that repeats `10`: the `_` arm is reached by 11, and `--fix`
    leaves the file as it is, the refusal of `010` included."""
    arms = "".join(f"    {i} => {i},\n" for i in range(-128, 128) if i != 11)
    source = (f"const pick = func(v: int8) -> int => match (v) {{\n{arms}    010 => 1000,\n    _ => -1,\n}};\n")
    path = directory / "fixzero.nra"
    path.write_text(source, encoding="utf-8")
    refused = subprocess.run([neura, "check", str(path)], capture_output=True, text=True, timeout=600)
    if "error[E0491]" not in refused.stderr or refused.stderr.count("error[") != 1:
        problems.append(f"fixzero: expected the one error E0491 at '010': {refused.stderr[:400]}")
    subprocess.run([neura, "check", "--fix", str(path)], capture_output=True, timeout=600)
    if path.read_text(encoding="utf-8") != source:
        problems.append("fixzero: --fix changed a file whose '_' arm is reached by 11")
    # Without the repeated arm the file is valid, the '_' arm stays, and 11 reaches it.
    clean = source.replace("    010 => 1000,\n", "")
    program = (REACH_HEADER + "\n" + clean + "\nexport let Main = module : program.Entry (\n"
               "    export let main = func(args: string[]) -> program.ExitCode {\n"
               '        console.println("{} {}", pick((args.length + 11) as int8), pick((args.length + 12) as int8));\n'
               "        return program.ExitCode.Ok;\n    };\n);\n")
    (directory / "fixzero-clean.nra").write_text(program, encoding="utf-8")
    subprocess.run([neura, "check", "--fix", str(directory / "fixzero-clean.nra")], capture_output=True, timeout=600)
    if (directory / "fixzero-clean.nra").read_text(encoding="utf-8") != program:
        problems.append("fixzero-clean: --fix changed a valid file")
    ran = run_program(neura, directory, "fixzero-clean", program, problems)
    if ran is not None and ran != ["-1 12"]:
        problems.append(f"fixzero-clean: printed {ran}, expected ['-1 12']")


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


def one_caller(n: int) -> str:
    return ("const all = func(x: int) -> int {\n    let sum = x;\n" + "".join(f"    sum += f{name(i)}(x);\n" for i in range(n)) +
            "    return sum;\n};\n" + "".join(f"const f{name(i)} = func(x: int) -> int => x + {number(i)};\n" for i in range(n)))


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
        # A function that holds a match takes several times as long to check
        # as one of the calls above, so the two match cases start at half the
        # size; a Debug build then finishes them inside the limit. A quarter
        # is too few: the symbol numbers in the type keys gain a digit between
        # those sizes, which the count of key characters reads as growth.
        matches = 8_000
        compare(neura, directory, "match-is-fix", match_is, True, problems, matches)
        text = fixed_twice(neura, directory, f"match-is-fix-{matches}", problems)
        if text.count("=> match (s) {") != matches or "match.is" in text:
            problems.append("match-is-fix: the fix did not rewrite every match.is")
        compare(neura, directory, "fallback-fix", fallbacks, True, problems, matches)
        text = fixed_twice(neura, directory, f"fallback-fix-{matches}", problems)
        if "_ =>" in text or text.count("    t: Shape => t.sides,\n};\n") != matches:
            problems.append("fallback-fix: the fix did not remove every '_' arm")
        no_reachable_arm_removed(neura, directory, problems)
        compare(neura, directory, "closed-fix", open_functions, True, problems, 25_000)
        fixed = directory / "closed-fix-25000.nra"
        if fixed.read_text(encoding="utf-8").count("const f") != 25_000:
            problems.append("closed-fix: the fix did not declare every function 'const'")
        compare(neura, directory, "singleton-fix", singleton_methods, True, problems)
        fixed = directory / f"singleton-fix-{SMALL}.nra"
        if fixed.read_text(encoding="utf-8").count("export const m") != SMALL:
            problems.append("singleton-fix: the fix did not declare every method 'const'")
        compare(neura, directory, "last-functions", last_functions, False, problems, error="E0582")
        compare(neura, directory, "one-caller", one_caller, False, problems, 1_000)
        compare(neura, directory, "listed-imports", lambda n: listed_imports(directory, n, False), False, problems,
                4_000)
        compare(neura, directory, "listed-import-aliases", lambda n: listed_imports(directory, n, True), False,
                problems, 4_000)
    for problem in problems:
        print(f"FAIL: {problem}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
