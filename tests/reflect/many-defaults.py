#!/usr/bin/env python3
"""Reflection keeps every constant default of programs of many sizes.

A missing member of a decoded record takes its component's default through
reflection. Each program here declares the same records and a different number
of parameters of unused functions, so that the defaults are written at
different places of the compiler's symbol table. Every program must build and
print the same text.

Usage: many-defaults.py <neura>
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

NEURA = Path(sys.argv[1]).resolve()
TIMEOUT = 120 * int(os.getenv("NEURA_TEST_TIMEOUT_SCALE", "1"))
RECORDS = 20
COMPONENTS = 30  # an optional integer has two words, and a record at most 64
SIZES = range(0, 3001, 500)


def source(unused: int) -> str:
    components = ", ".join(f"c{i}: int? = {i + 1}" for i in range(COMPONENTS))
    records = "".join(f"const Row{r} = record ({components});\n" for r in range(RECORDS))
    parameters = ", ".join(f"p{i}: int" for i in range(50))
    functions = "".join(f"const unused{i} = func({parameters}) -> int => p0;\n" for i in range(unused // 50))
    lines = "".join(f'        console.print_line(bridge.decode_as<Row{r}>("{{}}").to_string());\n'
                    for r in range(RECORDS))
    return ("import Std.Io.Console as console;\n"
            "import Std.Program as program;\n"
            "import Std.Reflect.Codec.JsonBridge as bridge;\n\n"
            f"{records}{functions}\n"
            "let App = module:program.Entry (\n"
            "    export let main = func(args: string[]) -> program.ExitCode {\n"
            f"{lines}"
            "        return program.ExitCode.Ok;\n"
            "    };\n"
            ");\n")


EXPECTED = "".join(f"Row{r}(" + ", ".join(f"c{i}: {i + 1}" for i in range(COMPONENTS)) + ")\n"
                   for r in range(RECORDS)).encode()


def check(directory: str, unused: int) -> str | None:
    program = Path(directory) / f"defaults{unused}.nra"
    image = program.with_suffix(".nvr")
    program.write_text(source(unused), encoding="utf-8")
    for command in ([NEURA, "build", program, "-o", image], [NEURA, "run", image]):
        result = subprocess.run(command, capture_output=True, timeout=TIMEOUT)
        if result.returncode:
            return f"{unused} unused parameters: {command[1]} gave {result.returncode}: {result.stderr[-400:]!r}"
    if result.stdout.replace(b"\r\n", b"\n") != EXPECTED:
        return f"{unused} unused parameters: other output: {result.stdout[:400]!r}"
    return None


with tempfile.TemporaryDirectory() as directory, ThreadPoolExecutor(2) as pool:
    failures = [text for text in pool.map(lambda size: check(directory, size), SIZES) if text]
for text in failures:
    print(text)
print(f"{len(SIZES) - len(failures)} of {len(SIZES)} programs passed")
sys.exit(bool(failures))
