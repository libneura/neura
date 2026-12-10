#!/usr/bin/env python3
"""A law over a body from a forged `.nir` is not proved past an unmatched-arm trap.

`neura prove` proves the laws of a `.nir` module again from its bodies. `f`
matches a `bool` with an arm for each value and no `_`, so lowering ends the
match with a branch that traps with `no match arm matches the value` when no
arm's test selected one. The prover reaches that branch only where its own
facts leave the arm index at the sentinel; it does not skip the branch by
its message.

The test forges the module: it rewrites each `0` byte to `2`, one place at a
time, which among others turns the index that the `true` arm stores into the
sentinel. For each forged module that the prover proves, the image, where it
builds, runs `f(true)` and `f(false)` and must not trap with the match's
reason: a proved law is total. At least one forged module must be refused
with E1411 at the match (the trap is reachable). A forged module that runs
another arm without trapping (a forged selector constant) is not refused by
this test: the law still holds of it.

Usage: forged-match.py <neura>
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
from pathlib import Path

SOURCE = """import Std.Io.Console as console;
import Std.Program as program;

let M = module (
    .Pure
    export let f = func(flag: bool) -> bool => match (flag) {
        true => true,
        false => false,
    };

    export let Total = law (
        for flag: bool;
        claim: { f(flag) == f(flag) : bool };
    );
        | proof: {
            match (flag) {
                true => {==},
                false => {==},
            }
        };
);

export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(M.f(true).to_string() + " " + M.f(false).to_string());
        return program.ExitCode.Ok;
    };
);
"""
REASON = "no match arm matches the value"


def run(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([*args], capture_output=True, text=True, encoding="utf-8", timeout=120)


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    neura = sys.argv[1]
    problems: list[str] = []
    trapped = 0
    with tempfile.TemporaryDirectory(prefix="neura-forged-match-") as scratch:
        root = Path(scratch)
        source = root / "forged.nra"
        source.write_text(SOURCE, encoding="utf-8")
        clean = root / "clean.nir"
        result = run(neura, "emit-ir", str(source), "-o", str(clean))
        if result.returncode != 0:
            print(result.stderr, file=sys.stderr)
            return 1
        proved = run(neura, "prove", str(clean))
        if proved.returncode != 0 or "PROVEN" not in proved.stdout:
            problems.append(f"the clean module's law is not proved:\n{proved.stdout}{proved.stderr}")
        data = clean.read_bytes()
        for offset, byte in enumerate(data):
            if byte != ord("0"):
                continue
            forged = root / f"forged-{offset}.nir"
            forged.write_bytes(data[:offset] + b"2" + data[offset + 1:])
            proof = run(neura, "prove", "--error-format=json", str(forged))
            if proof.returncode != 0:
                if '"code":"E1411"' in proof.stderr and '"line":6,' in proof.stderr:
                    trapped += 1
                continue
            image = root / f"forged-{offset}.nvr"
            if run(neura, "build", str(forged), "-o", str(image)).returncode != 0:
                continue
            ran = run(neura, "run", "--tier=0", str(image))
            if REASON in ran.stderr:
                problems.append(f"offset {offset}: the law is proved, yet the run traps with the match's reason")
    if trapped == 0:
        problems.append("no forged module was refused with E1411 at the match")
    for problem in problems:
        print("PROBLEM:", problem)
    print(f"{trapped} forged modules refused with E1411 at the match; {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
