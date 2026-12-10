#!/usr/bin/env python3
"""Hostile and large input for the patterns of `match` (docs/lang/Types.md, Match).

Generates each program here, so no large input is checked in, and checks
that `neura check` ends with an ordinary exit status and its diagnostics,
never a crash or a hang:

  * a program that uses every pattern kind, cut off after each of its
    tokens, and with each of its tokens removed;
  * one match of 2,000 integer literal arms and one of 2,000 string literal
    arms, which check clean and report the arm a repeated literal repeats;
  * 3,000 matches with literal, record and type patterns, which check clean.

Usage: hostile.py <neura>
"""
from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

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
    for problem in problems:
        print(f"FAIL: {problem}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
