#!/usr/bin/env python3
"""A .nir written by `neura emit-ir` is accepted by `neura build` for every
numeric module of Std.Core, and builds the image the source builds.

A .nir input names the standard library files it holds, and the build checks
them against the installed ones (docs/lang/Tooling.md, E0706 and E0707). The
files in an artifact are what lowering reached while it lowered the program, so
a file can carry declarations that the same file read from source does not:
the dependency a file gains when lowering first reaches a primitive wrapper
from it (`$primitive`, `$concurrent`). The check must accept that and still
reject a real difference. This test generates one program per numeric type
that adds through the generic `Std.Core.Arithmetic`, which reaches each core
numeric module through its wrapper, so that every one of those modules is
written into an artifact and compared again, definition by definition, by the
linker; the image built from the artifact must equal the image built from
source, byte for byte, with and without the optimizer.

Usage: nir-core-roundtrip.py <neura>
"""

import pathlib
import subprocess
import sys
import tempfile

NEURA = str(pathlib.Path(sys.argv[1]).resolve())

# The numeric types whose companions live in stdlib/std/core, with items of
# each. Floats take decimal literals.
TYPES = {
    "int8": "[100, 20, 7]", "int16": "[1000, 20, 7]", "int32": "[100000, 20, 7]", "int64": "[100000, 20, 7]",
    "uint8": "[100, 20, 7]", "uint16": "[1000, 20, 7]", "uint32": "[100000, 20, 7]", "uint64": "[100000, 20, 7]",
    "float16": "[1.5, 2.5, 0.25]", "float32": "[1.5, 2.5, 0.25]", "float64": "[1.5, 2.5, 0.25]",
    "bfloat16": "[1.5, 2.5, 0.25]",
}

PROGRAM = """let console = import:Std.Io.Console;
let program = import:Std.Program;
let.promote _ = import:Std.Core.Arithmetic;

let sum = func<T: Additive<T>>(items: T[]) -> T {{
    let total = T.zero();
    for (let i = 0; i < items.length; i++) {{
        total = T.add(total, items[i]);
    }}
    return total;
}};

export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {{
        let items: {type}[] = {items};
        console.print_line(sum(items).to_string());
        return program.ExitCode.Ok;
    }};
);
"""

failures = []


def run(*arguments):
    return subprocess.run([NEURA, *arguments], capture_output=True, encoding="utf-8")


def check(condition, message):
    if not condition:
        failures.append(message)


with tempfile.TemporaryDirectory(prefix="neura-nir-core-") as scratch:
    work = pathlib.Path(scratch)
    for name, items in TYPES.items():
        source = work / f"sum-{name}.nra"
        source.write_text(PROGRAM.format(type=name, items=items), encoding="utf-8", newline="\n")
        module = work / f"sum-{name}.nra.nir"
        result = run("emit-ir", str(source), "-o", str(module))
        if result.returncode != 0:
            check(False, f"{name}: emit-ir failed: {result.stderr.strip()}")
            continue
        for flag in ([], ["--no-optimize"]):
            label = f"{name}{' unoptimized' if flag else ''}"
            from_source = work / f"{label.replace(' ', '-')}.source.nvr"
            from_nir = work / f"{label.replace(' ', '-')}.nir.nvr"
            built = run("build", *flag, str(source), "-o", str(from_source))
            check(built.returncode == 0, f"{label}: build from source failed: {built.stderr.strip()}")
            rebuilt = run("build", *flag, str(module), "-o", str(from_nir))
            check(rebuilt.returncode == 0, f"{label}: build from the .nir failed: {rebuilt.stderr.strip()}")
            if built.returncode == 0 and rebuilt.returncode == 0:
                check(from_source.read_bytes() == from_nir.read_bytes(),
                      f"{label}: the image built from the .nir differs from the one built from source")
        ran = run("run", str(work / f"{name}.nir.nvr")) if (work / f"{name}.nir.nvr").exists() else None
        if ran is not None:
            check(ran.returncode == 0 and ran.stdout.strip() != "", f"{name}: the image from the .nir runs: {ran.stderr.strip()}")

for failure in failures:
    print("FAIL", failure)
print(f"nir core round trip: {len(TYPES)} types, {len(failures)} failure(s)")
sys.exit(1 if failures else 0)
