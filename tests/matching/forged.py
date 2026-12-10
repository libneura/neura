#!/usr/bin/env python3
"""A match with no `_` arm, given a value no arm matches, traps with a reason.

`pick` matches an `int8` with one literal arm for each of its 256 values, so
the compiler accepts it without `_`. The test forges the `.nir` module: it
rewrites the literal text `100` to `101` at each place it occurs, one place
at a time. Rewriting the arm `100` leaves 100 matched by no arm, and the
program, given 100, must then trap with `no match arm matches the value` at
every tier, with native code on and off, optimized and not, instead of
running an arm. A forged module that the linker refuses (a library body) or
that still prints 100 (another literal) is skipped, and at least one forged
module must trap.

Usage: forged.py <neura>
"""
from __future__ import annotations

import platform
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ARMS = "".join(f"    {i} => v as int,\n" for i in range(-128, 128))
PROGRAM = f'''import Std.Io.Console as console;
import Std.Program as program;

const pick = func(v: int8) -> int => match (v) {{
{ARMS}}};

export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {{
        let value = (args.length + 99 + 1) as int8;
        console.print_line(pick(value).to_string());
        return program.ExitCode.Ok;
    }};
);
'''
REASON = "no match arm matches the value"
MODES = [[], ["--tier=0"], ["--tier=1"], ["--tier=2"], ["--jit=off"]]
# Native code where the JIT is built.
if sys.platform == "linux" and platform.machine() in ("x86_64", "amd64"):
    MODES.append(["--jit=on"])


def run(neura: str, *arguments: str) -> subprocess.CompletedProcess:
    return subprocess.run([neura, *arguments], capture_output=True, text=True, timeout=300)


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    neura = sys.argv[1]
    problems: list[str] = []
    trapped = 0
    with tempfile.TemporaryDirectory() as scratch:
        directory = Path(scratch)
        source = directory / "forged.nra"
        source.write_text(PROGRAM, encoding="utf-8")
        module = directory / "forged.nir"
        result = run(neura, "emit-ir", str(source), "-o", str(module))
        if result.returncode != 0:
            print(f"FAIL: emit-ir: {result.stderr}")
            return 1
        data = module.read_bytes()
        # A text field is a u32 length and its bytes.
        literal = b"\x03\x00\x00\x00100"
        for offset in (match.start() for match in re.finditer(re.escape(literal), data)):
            forged = directory / f"forged-{offset}.nir"
            forged.write_bytes(data[:offset + 4] + b"101" + data[offset + 7:])
            for flags in ([], ["--no-optimize"]):
                image = directory / f"forged-{offset}{''.join(flags)}.nvr"
                result = run(neura, "build", *flags, str(forged), "-o", str(image))
                if result.returncode != 0:
                    break
                first = run(neura, "run", str(image))
                if first.returncode == 0 and first.stdout == "100\n":
                    break
                trapped += 1
                for mode in MODES:
                    result = run(neura, "run", *mode, str(image))
                    if result.returncode == 0 or REASON not in result.stderr or result.stdout:
                        problems.append(f"offset {offset} {flags} {mode}: exited {result.returncode}, "
                                        f"printed {result.stdout!r}: {result.stderr[-300:]}")
    if not trapped:
        problems.append("no forged module left 100 without an arm")
    for problem in problems:
        print(f"FAIL: {problem}")
    print(f"{trapped} forged images trapped")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
