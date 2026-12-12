#!/usr/bin/env python3
"""Check that narrowing in nested loops finishes and stays linear in the depth.

Inside 24 nested `while` loops a test of `entry != nil` narrows the read that
follows it, although the innermost body then assigns `entry`; after the loops
the unguarded read is E0592, the only diagnostic. Checking 48 levels takes at
most four times as long as 24 levels plus one second: linear growth doubles the
time, and the bound fails well before a quadratic analysis would.
"""

import json
import pathlib
import subprocess
import sys
import tempfile
import time


def fixture(depth):
    lines = [
        "let Entry = class ( export last ready = true; );",
        "const probe = func(n: int32) -> bool {",
        "    let entry: Entry? = new Entry();",
        "    let ready = false;",
    ]
    for level in range(depth):
        indent = "    " * (level + 1)
        lines += [f"{indent}let i{level} = 0;", f"{indent}while (i{level} < n) {{"]
    indent = "    " * (depth + 1)
    lines += [f"{indent}if (entry != nil) {{",
              f"{indent}    ready = entry.ready;",
              f"{indent}}}",
              f"{indent}entry = nil;"]
    for level in reversed(range(depth)):
        indent = "    " * (level + 1)
        lines += [f"{indent}    i{level} += 1;", f"{indent}}}"]
    unguarded = len(lines) + 1
    lines += ["    return ready || entry.ready;", "};"]
    return "\n".join(lines) + "\n", unguarded


def check(compiler, directory, depth):
    text, unguarded = fixture(depth)
    source = pathlib.Path(directory) / f"nested-while-{depth}.nra"
    source.write_text(text, encoding="utf-8")
    start = time.monotonic()
    try:
        result = subprocess.run([compiler, "check", "--error-format=json", source],
                                capture_output=True, encoding="utf-8", timeout=12)
    except subprocess.TimeoutExpired as error:
        raise SystemExit(f"checking {depth} nested loops exceeded {error.timeout} seconds") from error
    elapsed = time.monotonic() - start
    assert result.returncode == 1, result.stderr
    diagnostics = [json.loads(line) for line in result.stderr.splitlines() if line.startswith("{")]
    assert [item["code"] for item in diagnostics] == ["E0592"], diagnostics
    primary = next(span for span in diagnostics[0]["spans"] if span["primary"])
    assert primary["line"] == unguarded, diagnostics
    return elapsed


compiler = pathlib.Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="neura-nil-loop-") as temporary:
    shallow = check(compiler, temporary, 24)
    deep = check(compiler, temporary, 48)
assert deep <= 4 * shallow + 1, f"24 levels took {shallow:.2f}s and 48 levels {deep:.2f}s"
print(f"24 and 48 nested loops checked ({shallow:.2f}s, {deep:.2f}s) with the one unguarded read rejected")
