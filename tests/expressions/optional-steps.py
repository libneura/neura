#!/usr/bin/env python3
"""What a test of an optional class reference costs (docs/lang/Types.md, Optional types).

`C?` is one word, nil when absent. A `match` on it, with its `nil` arm first
or last, takes exactly the tier-0 steps of the same dispatch on an enum of
two variants, which is what the optional cost before it was one word: no
program pays more for it. A match without `_` tests its last arm's variant
too and traps when no arm matches (Types.md, Match), one step each time the
last arm runs: 334 times when the absent case is last, 666 when the present
case is. `if (o != nil)` followed by a narrowed read takes no such step.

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
EXPECTED_STEPS = {"enum": 8025, "match": 8025, "match-nil-first": 8357, "if-narrowed": 7691}


def steps(directory, name, shape, flags=()):
    source = directory / f"{name}.nra"
    source.write_text(PROGRAM.format(**shape), encoding="utf-8")
    image = directory / f"{name}{''.join(flags)}.nvr"
    built = subprocess.run([NEURA, "build", *flags, source, "-o", image], capture_output=True, text=True, timeout=300)
    assert built.returncode == 0, (name, built.stderr)
    ran = subprocess.run([NEURA, "run", "--tier=0", "--stats", image], capture_output=True, text=True, timeout=300)
    assert ran.returncode == 0 and ran.stdout == "1334\n", (name, ran.stdout, ran.stderr)
    found = re.search(r"stats: steps (\d+)", ran.stderr)
    assert found, (name, ran.stderr)
    return int(found.group(1))


# A tag the program writes, `(o == nil) ? 0 : 1`, and a test of it decide o:
# the nil proof compares the integers by value, and removes the unwrap's test
# where the tag says present. Arms of equal value in another spelling (`0`,
# `00`) are no tag (tests/backend/traps/unwrap-absent-tag-*.nra).
TAGGED = dict(OPTIONAL, test="let k = if (o == nil) 0 else 1; if (k == 1) { t += (o as Box).n; } else { t += 2; }")
TAGGED_SUFFIX = dict(OPTIONAL,
                     test="let k = if (o == nil) 0s32 else 1; if (k == 0'1) { t += (o as Box).n; } else { t += 2; }")

with tempfile.TemporaryDirectory(prefix="neura-optional-steps-") as scratch:
    counts = {name: steps(Path(scratch), name, shape) for name, shape in SHAPES.items()}
    for name, shape in (("tagged", TAGGED), ("tagged-suffix", TAGGED_SUFFIX)):
        removed = steps(Path(scratch), name, shape)
        kept = steps(Path(scratch), name, shape, ("--no-nil-check-elision",))
        assert removed < kept, f"{name}: the unwrap's test was not removed: {removed} steps, {kept} without elision"
for name, count in counts.items():
    assert count == EXPECTED_STEPS[name], f"{name}: {count} tier-0 steps, expected {EXPECTED_STEPS[name]} ({counts})"
print("optional-steps: " + ", ".join(f"{name} {count}" for name, count in counts.items()))
