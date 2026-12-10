#!/usr/bin/env python3
"""What a test of an optional class reference costs (docs/lang/Types.md, Optional types).

`C?` is one word, nil when absent. A `match` on it, with its `nil` arm first
or last, and `if (o != nil)` followed by a narrowed read, take exactly the
tier-0 steps of the same dispatch on an enum of two variants, which is what
the optional cost before it was one word: no program pays more for it.

Usage: optional-steps.py <neura>
"""

from pathlib import Path
import re
import subprocess
import sys
import tempfile

NEURA = Path(sys.argv[1]).resolve()

PROGRAM = """import Std.Program as program;
import Std.Io.Console as console;
import * from Std.Core.Optional;

let Box = class (export let n: int = 1;);
const Maybe = enum (Nothing, Just(Box));

const pick = func(i: int, b: Box) -> {result} => if (i % 3 == 0) {absent} else {present};

export let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {{
        let b = new Box();
        let t = 0;
        let i = 0;
        while (i < 1000) {{
            let o = pick(i, b);
            {test}
            i += 1;
        }}
        console.print_line(t.to_string());
        return program.ExitCode.Ok;
    }};
);
"""

OPTIONAL = dict(result="Box?", absent="nil", present="b")
SHAPES = {
    # The cost of the dispatch before C? was one word: an enum of two words.
    "enum": dict(result="Maybe", absent="Maybe.Nothing", present="Maybe.Just(b)",
                 test="match (o) { Maybe.Just(x) => { t += x.n; }, Maybe.Nothing => { t += 2; }, }"),
    "match": dict(OPTIONAL, test="match (o) { Optional.Some(x) => { t += x.n; }, Optional.None => { t += 2; }, }"),
    "match-nil-first": dict(OPTIONAL, test="match (o) { nil => { t += 2; }, Optional.Some(x) => { t += x.n; }, }"),
    "if-narrowed": dict(OPTIONAL, test="if (o != nil) { t += o.n; } else { t += 2; }"),
}
# Exact counts at tier 0; a change that moves them must say why.
EXPECTED_STEPS = 7691


def steps(directory, name, shape):
    source = directory / f"{name}.nra"
    source.write_text(PROGRAM.format(**shape), encoding="utf-8")
    image = directory / f"{name}.nvr"
    built = subprocess.run([NEURA, "build", source, "-o", image], capture_output=True, text=True, timeout=300)
    assert built.returncode == 0, (name, built.stderr)
    ran = subprocess.run([NEURA, "run", "--tier=0", "--stats", image], capture_output=True, text=True, timeout=300)
    assert ran.returncode == 0 and ran.stdout == "1334\n", (name, ran.stdout, ran.stderr)
    found = re.search(r"stats: steps (\d+)", ran.stderr)
    assert found, (name, ran.stderr)
    return int(found.group(1))


with tempfile.TemporaryDirectory(prefix="neura-optional-steps-") as scratch:
    counts = {name: steps(Path(scratch), name, shape) for name, shape in SHAPES.items()}
for name, count in counts.items():
    assert count == EXPECTED_STEPS, f"{name}: {count} tier-0 steps, expected {EXPECTED_STEPS} ({counts})"
print("optional-steps: " + ", ".join(f"{name} {count}" for name, count in counts.items()))
