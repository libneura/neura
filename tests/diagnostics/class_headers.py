#!/usr/bin/env python3
"""The header-or-body decision of a class (docs/lang/Types.md, Class headers).

After `class` and its generics, the first parenthesised group is a header
exactly when it begins as a header component does (tags, then `export`,
`let`, both or neither, then a name) and has no ';' at its top level.
Checks, with
programs generated here:

  * groups written to confuse the decision: each program's reading is shown
    by what `neura check` reports (a header's default that is not a literal
    is E0485; a body's member without ';' is E0201);
  * a program with a header cut off after every token: `neura check` ends
    with a diagnostic and status 1, never a crash or a hang;
  * thousands of components, of members and of nested classes: the time
    grows linearly (the time at 4n over the time at n stays below 8), and
    E0296 in a file of thousands of retired shorthands;
  * the fix of docs/diagnostics/E0296.md's example is the page's next
    example;
  * tests/ui/classes/accepted-headers.nra, accepted-const-let.nra and
    accepted-open-let.nra build and run, and print their '.expected' text.

Usage: class_headers.py <neura>
"""
from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

NEURA = Path(sys.argv[1]).resolve()
failures: list[str] = []


def check(source: str, *args: str, timeout: int = 120) -> subprocess.CompletedProcess:
    with tempfile.TemporaryDirectory() as scratch:
        path = Path(scratch) / "main.nra"
        path.write_text(source, encoding="utf-8")
        return subprocess.run([str(NEURA), "check", "--color=never", *args, str(path)], capture_output=True,
                              text=True, timeout=timeout, cwd=scratch)


def codes(result: subprocess.CompletedProcess) -> list[str]:
    found = []
    for line in result.stderr.splitlines():
        if line.startswith("error[") and "]" in line:
            found.append(line[len("error["):line.index("]")])
    return found


# Each case: (name, source, the first code expected or None for a clean check).
CASES = [
    ("one let component", "let K = class ( let user: int = 1 );\nlet k = new K();\n", None),
    ("empty group is a body", "let K = class ();\nlet k = new K();\n", None),
    ("empty group with a comment", "let K = class (\n    // nothing\n);\n", None),
    ("body of one member", "let K = class ( let user: int = 1; );\n", None),
    ("body member without ';' after one with it", "let K = class ( let a: int = 1; let b: int = 2 );\n", "E0201"),
    ("generic header", "let K = class<T> (export value: T);\nlet k = new K<int>(1);\n", None),
    ("tags and documentation on components",
     "let K = class (\n    /// The id.\n    .SerialName(\"id\") export id: int64,\n    .Deprecated(\"old\") let note: string = \"\",\n);\n",
     None),
    ("string default with ';'", "let K = class (note: string = \"a; b\");\n", None),
    ("interpolated default with ';'", "let n = 1;\nlet K = class (note: string = $\"a; {n}\");\n", "E0485"),
    ("lambda default with a block", "let K = class (f: func() -> int = func() -> int { let x = 1; return x; });\n",
     "E0485"),
    ("html island default",
     "import Std.Ui as ui;\nlet K = class (view: ui.View = html() { <p>a; b</p> });\n", "E0485"),
    # A stylesheet is the whole initializer of a module-level 'const' (E0255),
    # which a component's default is not: the component is still read.
    ("css island default", "let K = class (sheet: string = css { p { color: red; } });\n", "E0255"),
    ("nested class in a body", "let Outer = class (\n    let Inner = class (export x: int);\n);\n", None),
    ("header then body then nested header",
     "let Outer = class (export x: int) (\n    let Inner = class (export y: int) (\n        export let z = func -> int => y;\n    );\n);\n",
     None),
    ("header then implements", "let I = interface ();\nlet K = class (export x: int) implements I;\n", None),
    ("base then header", "let B = class ();\nlet K = class : B (x: int);\n", "E0202"),
    ("hook clause only is a body", "let K = class ( | );\n", "E0295"),
    ("hook clause after a header", "let K = class (export x: int) (\n    | get: instance;\n);\n", "E0295"),
    ("startup block only is a body", "let K = class (\n    static scope { }\n);\n", "E0218"),
]

for name, source, expected in CASES:
    result = check(source)
    found = codes(result)
    if expected is None and (result.returncode != 0 or found):
        failures.append(f"{name}: expected a clean check, got {found or result.stderr.strip()[:300]}")
    elif expected is not None and (not found or found[0] != expected):
        failures.append(f"{name}: expected {expected} first, got {found or result.stderr.strip()[:300]}")

# Cut off after every token: the scan to a header's ')' meets the end.
PROGRAM = ("let I = interface ();\n"
           "let K = class<T> (/// doc\n .SerialName(\"k\") export key: T, let note: string = \"a; b\") implements I (\n"
           "    export let f = func(x: int) -> int { return x; };\n);\n")
cuts = sorted({i for i, c in enumerate(PROGRAM) if not c.isalnum() or i + 1 == len(PROGRAM) or
               not PROGRAM[i + 1].isalnum()})
for cut in cuts:
    text = PROGRAM[:cut + 1]
    try:
        result = check(text, timeout=30)
    except subprocess.TimeoutExpired:
        failures.append(f"cut at {cut}: timed out")
        continue
    if result.returncode not in (0, 1) or "internal" in result.stderr.lower():
        failures.append(f"cut at {cut}: status {result.returncode}: {result.stderr[-300:]}")


def timed(source: str, *args: str) -> tuple[float, subprocess.CompletedProcess]:
    start = time.monotonic()
    result = check(source, *args, timeout=600)
    return time.monotonic() - start, result


def components(n: int) -> str:
    return "let K = class (" + ", ".join(f"export c{i}: int = {i}" for i in range(n)) + ");\nlet k = new K();\n"


def members(n: int) -> str:
    return "let K = class (export x: int) (\n" + "".join(
        f"    export let m{i} = func -> int => x + {i};\n" for i in range(n)) + ");\n"


def nested_bodies(n: int) -> str:
    # n classes side by side, each with a header and a body: one scan each.
    return "".join(f"let K{i} = class (export x: int) (\n    export let y: int = {i};\n);\n" for i in range(n))


def shorthands(n: int) -> str:
    return "".join(f"let K{i} = class (\n    export last x: int;\n    export let init = func(x: int) => set;\n);\n"
                   for i in range(n))


for name, make, n in (("components", components, 2000), ("members", members, 2000),
                      ("classes", nested_bodies, 2000), ("shorthands", shorthands, 2000)):
    small, first = timed(make(n))
    large, second = timed(make(4 * n))
    if name == "shorthands":
        if codes(second)[:1] != ["E0296"] or second.returncode != 1:
            failures.append(f"{name}: expected E0296, got {second.stderr[:300]}")
    elif first.returncode != 0 or second.returncode != 0:
        failures.append(f"{name}: not accepted: {second.stderr[:300]}")
    if small > 0.05 and large / small > 8:
        failures.append(f"{name}: {4 * n} took {large / small:.1f} times as long as {n}")

# The fix that docs/diagnostics/E0296.md shows is the fix the tool writes:
# the page's first E0296 example, fixed, is the 'check' example after it.
ROOT = Path(__file__).resolve().parents[2]
page = (ROOT / "docs" / "diagnostics" / "E0296.md").read_text(encoding="utf-8")
blocks = re.findall(r"<!-- example: ([^>]*?) -->\n```neura\n(.*?)```", page, re.S)
retired = next((i for i, (kind, _) in enumerate(blocks) if kind == "error: E0296"), None)
if retired is None or retired + 1 >= len(blocks) or blocks[retired + 1][0] != "check":
    failures.append("E0296.md: no 'error: E0296' example followed by a 'check' example")
else:
    with tempfile.TemporaryDirectory() as scratch:
        path = Path(scratch) / "page.nra"
        path.write_text(blocks[retired][1], encoding="utf-8")
        subprocess.run([str(NEURA), "check", "--fix", str(path)], capture_output=True, text=True, timeout=120)
        if path.read_text(encoding="utf-8") != blocks[retired + 1][1]:
            failures.append("E0296.md: the fix writes " + repr(path.read_text(encoding="utf-8")) +
                            ", not the page's example")

# The accepted programs of tests/ui/classes run, and print what their
# '.expected' files hold.
RUNS = ("accepted-headers", "accepted-const-let", "accepted-open-let")
for name in RUNS:
    source = ROOT / "tests" / "ui" / "classes" / f"{name}.nra"
    with tempfile.TemporaryDirectory() as scratch:
        image = Path(scratch) / f"{name}.nvr"
        built = subprocess.run([str(NEURA), "build", str(source), "-o", str(image)], capture_output=True, text=True,
                               timeout=300)
        if built.returncode != 0:
            failures.append(f"{name}: does not build: {built.stderr[:300]}")
            continue
        ran = subprocess.run([str(NEURA), "run", str(image)], capture_output=True, text=True, timeout=120)
        expected = source.with_suffix(".expected").read_text(encoding="utf-8")
        if ran.returncode != 0 or ran.stdout != expected:
            failures.append(f"{name}: status {ran.returncode}, printed {ran.stdout!r}, expected {expected!r}")

if failures:
    for failure in failures:
        print("FAIL", failure)
    sys.exit(1)
print(f"class headers: {len(CASES)} readings, {len(cuts)} cuts, 4 scales, the E0296 page, {len(RUNS)} runs")
