#!/usr/bin/env python3
"""Hostile and large input for the patterns of `match` (docs/lang/Types.md, Match).

Generates each program here, so no large input is checked in, and checks
that `neura check` ends with an ordinary exit status and its diagnostics,
never a crash or a hang:

  * a program that uses every pattern kind, cut off after each of its
    tokens, and with each of its tokens removed;
  * one match of 2,000 integer literal arms and one of 2,000 string literal
    arms, which check clean and report the arm a repeated literal repeats;
  * 3,000 matches with literal, record and type patterns, which check clean;
  * one match of 5,000 integer literal arms, which must check within
    WIDE_BOUND seconds;
  * matches whose coverage is costly to decide, each within COVER_BOUND
    seconds: 22 optional class columns whose second row repeats the first
    (E0491), 24 bool columns whose rows fix neighbours, with and without a
    final `_`, the same of 30 enum columns, and 30 enum columns whose 800
    random rows each fix three, which pass the step limit (E0810).

The old nil-reference analysis takes time cubic in the arms of a match, and
5,000 arms take minutes with it. Until it is removed, the test runs with
--expect-slow-wide: the 5,000-arm check must then overrun the bound, which
it is stopped at, and a check within the bound fails the test with the
request to drop the option, so that the bound holds from then on.

Usage: hostile.py [--expect-slow-wide] <neura>
"""
from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import os
import time
from pathlib import Path

# Seconds for 5,000 integer literal arms. Without the old nil-reference
# analysis they take 0.15 s on Linux x86-64.
WIDE_BOUND = 20 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))

# Seconds for each costly coverage case: the step limit is about one.
COVER_BOUND = 10 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))


def columns_match(kind: str, count: int, rows: list[list[str]], tail: str = "") -> str:
    """A function that matches `count` values of type `kind` with `rows`."""
    params = ", ".join(f"v{i}: {kind}" for i in range(count))
    subject = ", ".join(f"v{i}" for i in range(count))
    body = "".join(f"    ({', '.join(row)}) => {n},\n" for n, row in enumerate(rows))
    return f"const f = func({params}) -> int => match ({subject}) {{\n{body}{tail}}};\n"


def neighbour_rows(count: int, values: tuple[str, str]) -> list[list[str]]:
    """Rows that fix two neighbouring columns to the same value each, and
    the two alternating rows that those leave uncovered."""
    rows = [[value if j in (i, i + 1) else "_" for j in range(count)] for i in range(count - 1) for value in values]
    rows += [[values[(j + start) % 2] for j in range(count)] for start in (0, 1)]
    return rows


def cover_cases() -> list[tuple[str, str, str]]:
    """(name, program, the diagnostic code expected, or "" for a clean check)."""
    import random
    shapes = "let Shape = class ();\nlet Circle = class : Shape ();\n"
    repeated = ["_: Circle?"] * 22
    enum = "const E = enum (T, F);\n"
    three = "const E = enum (A, B, C);\n"
    pick = random.Random(1)
    entangled = []
    for _ in range(800):
        fixed = set(pick.sample(range(30), 3))
        entangled.append([f"E.{pick.choice('ABC')}" if j in fixed else "_" for j in range(30)])
    return [
        ("or22", shapes + columns_match("Shape?", 22, [repeated, repeated], "    _ => 0,\n"), "E0491"),
        ("bools24", columns_match("bool", 24, neighbour_rows(24, ("true", "false"))[:-2], "    _ => -1,\n"), ""),
        ("bools24-open", columns_match("bool", 24, neighbour_rows(24, ("true", "false"))[:-1]), "E0410"),
        ("bools24-closed", columns_match("bool", 24, neighbour_rows(24, ("true", "false"))), ""),
        ("enums30", enum + columns_match("E", 30, neighbour_rows(30, ("E.T", "E.F"))), ""),
        ("enums30-entangled", three + columns_match("E", 30, entangled), "E0810"),
    ]


PROGRAM = '''let Shape = class (
    export let sides: int = 0;
);
let Circle = class : Shape (
    export let radius: int = 1;
);
const Reply = enum (Text(string), Code(int), Empty);
const Point = record (x: int, y: int);
const f = func(s: Shape?, r: Reply, p: Point, n: int, v: any?) -> int {
    let a = match (s, n) {
        (nil, -1) => 0,
        (c: Circle, _) if c.radius > 0 => c.radius,
        (_: Shape, 7) => 1,
        _ => 2,
    };
    let b = match (r) {
        Reply.Text("x") => 3,
        Reply.Code(c) => c,
        _ => 4,
    };
    let c = match (p) {
        Point { x: 0, y } => y,
        Point(x, _) => x,
    };
    let d = match (v) {
        nil => 0,
        i: int => i,
        Shape => 1,
        _ => 2,
    };
    return a + b + c + d + match (true) { true => 1, false => 0, };
};
'''

# Exit statuses of a check that ended normally: clean, or with diagnostics.
ORDINARY = (0, 1)


def check(neura: str, path: Path, timeout: float = 60) -> subprocess.CompletedProcess:
    return subprocess.run([neura, "check", "--color=never", str(path)], capture_output=True, text=True,
                          timeout=timeout)


def tokens(text: str) -> list[int]:
    """The end offset of each token of `text`, roughly: names, numbers, strings and single punctuation."""
    return [m.end() for m in re.finditer(r'"[^"\n]*"|[A-Za-z_][A-Za-z0-9_]*|-?[0-9]+|=>|::|\S', text)]


def main() -> int:
    expect_slow = '--expect-slow-wide' in sys.argv
    if expect_slow:
        sys.argv.remove('--expect-slow-wide')
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    neura = sys.argv[1]
    problems: list[str] = []
    with tempfile.TemporaryDirectory() as scratch:
        directory = Path(scratch)
        path = directory / "whole.nra"
        path.write_text(PROGRAM, encoding="utf-8")
        result = check(neura, path)
        if result.returncode != 0:
            problems.append(f"the whole program does not check clean: {result.stderr[:600]}")
        ends = tokens(PROGRAM)
        starts = [m.start() for m in re.finditer(r'"[^"\n]*"|[A-Za-z_][A-Za-z0-9_]*|-?[0-9]+|=>|::|\S', PROGRAM)]
        cases = [("cut", PROGRAM[:end]) for end in ends[:-1]]
        cases += [("removed", PROGRAM[:start] + PROGRAM[end:]) for start, end in zip(starts, ends)]
        for index, (kind, text) in enumerate(cases):
            path = directory / f"{kind}-{index}.nra"
            path.write_text(text, encoding="utf-8")
            try:
                result = check(neura, path)
            except subprocess.TimeoutExpired:
                problems.append(f"{kind} {index}: check did not end")
                continue
            if result.returncode not in ORDINARY or (result.returncode == 1 and "error[" not in result.stderr):
                problems.append(f"{kind} {index}: check exited {result.returncode}: {result.stderr[-400:]}\n{text}")
        print(f"{len(cases)} damaged programs checked")

        # 2,000 arms: the nil-reference analysis takes time cubic in the arms of
        # a general match (about 9 s here, 160 s at 5,000).
        arms = 2_000
        for name, literal in (("integers", lambda i: str(1_000_000 + i)), ("strings", lambda i: f'"s{i:06d}"')):
            kind = "int" if name == "integers" else "string"
            body = "".join(f"    {literal(i)} => {i},\n" for i in range(arms))
            path = directory / f"wide-{name}.nra"
            path.write_text(f"const pick = func(v: {kind}) -> int => match (v) {{\n{body}    _ => -1,\n}};\n",
                            encoding="utf-8")
            began = time.monotonic()
            result = check(neura, path, 300)
            print(f"wide-{name}: {arms} arms checked in {time.monotonic() - began:.1f} s")
            if result.returncode != 0:
                problems.append(f"wide-{name}: {result.stderr[:600]}")
            path.write_text(f"const pick = func(v: {kind}) -> int => match (v) {{\n{body}    {literal(17)} => 0,\n"
                            "    _ => -1,\n};\n", encoding="utf-8")
            result = check(neura, path, 300)
            if "error[E0491]" not in result.stderr or f":{arms + 2}:5" not in result.stderr:
                problems.append(f"wide-{name} repeated: {result.stderr[:600]}")

        sites = 3_000
        head = PROGRAM.split("const f = ")[0]
        body = "".join(f'''const f{i:05d} = func(s: Shape?, p: Point, n: int) -> int {{
    let a = match (s) {{
        nil => 0,
        c: Circle => c.radius,
        t: Shape => t.sides,
    }};
    let b = match (p, n) {{
        (Point {{ x: 0, y }}, 1) => y,
        (Point(x, _), _) => x,
    }};
    return a + b;
}};
''' for i in range(sites))
        path = directory / "sites.nra"
        path.write_text(head + body, encoding="utf-8")
        began = time.monotonic()
        result = check(neura, path, 600)
        print(f"sites: {sites} functions checked in {time.monotonic() - began:.1f} s")
        if result.returncode != 0:
            problems.append(f"sites: {result.stderr[:600]}")
        arms = 5_000
        body = "".join(f"    {1_000_000 + i} => {i},\n" for i in range(arms))
        path = directory / "wide-5000.nra"
        path.write_text(f"const pick = func(v: int) -> int => match (v) {{\n{body}    _ => -1,\n}};\n",
                        encoding="utf-8")
        began = time.monotonic()
        try:
            result = check(neura, path, WIDE_BOUND)
        except subprocess.TimeoutExpired:
            result = None
        elapsed = time.monotonic() - began
        if result is None:
            if expect_slow:
                print(f"wide-5000: over {WIDE_BOUND} s, as expected while the old nil analysis runs")
            else:
                problems.append(f"wide-5000: {arms} arms took more than {WIDE_BOUND} s")
        else:
            print(f"wide-5000: {arms} arms checked in {elapsed:.1f} s")
            if result.returncode != 0:
                problems.append(f"wide-5000: {result.stderr[:600]}")
            elif expect_slow:
                problems.append(f"wide-5000: checked within {WIDE_BOUND} s; drop --expect-slow-wide "
                                "from the matching-hostile test in CMakeLists.txt")
        for name, text, code in cover_cases():
            path = directory / f"{name}.nra"
            path.write_text(text, encoding="utf-8")
            began = time.monotonic()
            try:
                result = check(neura, path, COVER_BOUND)
            except subprocess.TimeoutExpired:
                problems.append(f"{name}: coverage took more than {COVER_BOUND} s")
                continue
            print(f"{name}: checked in {time.monotonic() - began:.1f} s")
            if code == "" and result.returncode != 0:
                problems.append(f"{name}: {result.stderr[:600]}")
            elif code and (f"error[{code}]" not in result.stderr or result.returncode != 1):
                problems.append(f"{name}: expected {code}: {result.stderr[:600]}")
            elif code == "E0810" and ("60,000,000 steps" not in result.stderr or ".nra:2:" not in result.stderr):
                problems.append(f"{name}: E0810 names neither the match nor the limit: {result.stderr[:600]}")
    for problem in problems:
        print(f"FAIL: {problem}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
