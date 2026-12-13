#!/usr/bin/env python3
"""A law over a body from a forged `.nir` is not proved past an unmatched-arm trap.

`neura prove` proves the laws of a `.nir` module again from its bodies. Two
matches without `_` end in a branch that traps with `no match arm matches the
value` when no arm takes the value: `f` matches a `bool` (a general match,
whose last test is of the stored arm index), and `zero` matches the payload
enum `Nat` (a fast match, whose last arm tests its own tag, read once into a
local). The prover reaches that branch only where its own facts leave it
reachable; it does not skip the branch by its message.

The test forges the module: it rewrites each one-character text constant
`0` (a NeuraIR text field, a u32 length and its bytes) to `2`, one place at
a time. Among them are the index that `f`'s `true` arm stores, which becomes
the sentinel, and the tag `zero`'s first arm compares with, which then
matches no variant. For each forged module that the prover proves, the
image, where it builds, must not trap with the match's reason: a proved law
is total. For each of the two functions, at least one forged module must be
refused with E1411 at its match (the trap is reachable). A forged module
that runs another arm without trapping is not refused by this test: the law
still holds of it.

Usage: forged-match.py <neura>
"""
from __future__ import annotations

import concurrent.futures
import os
import re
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

    export const Nat = enum (Zero, Succ(Nat));

    .Pure
    export let zero = func(n: Nat) -> bool => match (n) {
        Nat.Zero => true,
        Nat.Succ(_) => false,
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

    export let ZeroTotal = law (
        for n: Nat;
        claim: { zero(n) == zero(n) : bool };
    );
        | proof: {
            match (n) {
                Nat.Zero => {==},
                Nat.Succ(p) => {==},
            }
        };
);

export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(M.f(true).to_string() + " " + M.f(false).to_string() + " " +
                           M.zero(M.Nat.Zero).to_string() + " " + M.zero(M.Nat.Succ(M.Nat.Zero)).to_string());
        return program.ExitCode.Ok;
    };
);
"""
REASON = "no match arm matches the value"
# The line of the trap each forgery reaches in SOURCE: the general match (its
# `match`), and the fast match's last arm, whose own tag test it is.
MATCH_LINES = {"f": 6, "zero": 16}
# NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md).
TIMEOUT = 120 * int(os.environ.get("NEURA_TEST_TIMEOUT_SCALE", "1"))


def run(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([*args], capture_output=True, text=True, encoding="utf-8", timeout=TIMEOUT)


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    neura = sys.argv[1]
    problems: list[str] = []
    refused = {name: 0 for name in MATCH_LINES}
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
        if proved.returncode != 0 or proved.stdout.count("PROVEN") != 2:
            problems.append(f"the clean module's laws are not proved:\n{proved.stdout}{proved.stderr}")
        data = clean.read_bytes()
        literal = (1).to_bytes(4, "little") + b"0"
        offsets = [match.start() for match in re.finditer(re.escape(literal), data)]

        def forge(offset: int) -> tuple[str | None, str | None]:
            """(the function whose match the forged module is refused at, a problem)."""
            forged = root / f"forged-{offset}.nir"
            forged.write_bytes(data[:offset + 4] + b"2" + data[offset + 5:])
            proof = run(neura, "prove", "--error-format=json", str(forged))
            if proof.returncode != 0:
                if '"code":"E1411"' in proof.stderr:
                    for name, line in MATCH_LINES.items():
                        if f'"line":{line},' in proof.stderr:
                            return name, None
                return None, None
            image = root / f"forged-{offset}.nvr"
            if run(neura, "build", str(forged), "-o", str(image)).returncode != 0:
                return None, None
            ran = run(neura, "run", "--tier=0", str(image))
            if REASON in ran.stderr:
                return None, f"offset {offset}: the laws are proved, yet the run traps with the match's reason"
            return None, None

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for name, problem in pool.map(forge, offsets):
                if name:
                    refused[name] += 1
                if problem:
                    problems.append(problem)
    for name, count in refused.items():
        if count == 0:
            problems.append(f"no forged module was refused with E1411 at the match of {name}")
    for problem in problems:
        print("PROBLEM:", problem)
    print(f"{len(offsets)} forged modules; refused with E1411 at the match: {refused}; {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
