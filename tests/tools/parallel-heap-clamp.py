#!/usr/bin/env python3
"""A parallel item cannot hold more heap than the run has left (gap 35 of
docs/design/MemorySafety031.md; docs/lang/Concurrency.md section 12).

An item's heap budget is the program's own (`Parallel.limits`). The run clamps
it to the cells the run has left when the item starts, and an item that uses up
the clamped budget ends the run with the run's heap-limit trap. The subject is a
source program whose item builds a list of 4,000,000 elements under a budget of
100 billion cells, run with `--max-heap-cells 1000` at every tier, with the
region JIT on and off, with tier 3 machine code, its interpreter and neither
(the region JIT and machine code on Linux x86-64, where they exist),
with one and with three parallel workers, without a collector named and with
--gc=auto, twice each. Every run must end with
status 137 and the text `a parallel item passed the cells the run had left of its
1000-cell limit`, and all of them must agree. (Before the clamp the run completed
with status 0.)

Usage: parallel-heap-clamp.py <neura>
"""

import os
import pathlib
import platform
import subprocess
import sys
import tempfile
import time

NEURA = str(pathlib.Path(sys.argv[1]).resolve())

PROGRAM = """import Std.Program as program;
import Std.Concurrent.Parallel as parallel;

const build = func(count: int) -> int {
    let values: List<int> = new;
    for (let i = 0; i < count; i++) {
        values.append(i);
    }
    return values.length;
};

let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let results = parallel.map([4000000], build, parallel.limits(1000000000, 100000000000));
        return program.ExitCode.Ok;
    };
);
"""

# The region JIT and tier 3 machine code exist on Linux x86-64 only; `--jit=on` is an error elsewhere.
NATIVE = platform.system() == "Linux" and platform.machine() in ("x86_64", "AMD64")
MODES = [
    ("tier 0", ["--tier=0", "--jit=off"], {}),
    ("tier 1", ["--tier=1", "--jit=off"], {}),
    ("tier 2", ["--tier=2", "--jit=off"], {}),
    *([("tier 2, jit on", ["--tier=2", "--jit=on"], {}),
       ("tier 3 machine code", ["--jit=on"], {"NEURA_TIER3": "native", "NEURA_TIER_EAGER": "1"})] if NATIVE else []),
    ("tier 3 interpreter", ["--jit=off"], {"NEURA_TIER3": "interp", "NEURA_TIER_EAGER": "1"}),
    ("tier 3 off", ["--jit=off"], {"NEURA_TIER3": "off"}),
]
# With the serial collector, which a run has without a flag, and with the automatic choice.
MODES = [(label + suffix, flags + collector, env) for label, flags, env in MODES
         for suffix, collector in (("", []), (", --gc=auto", ["--gc=auto"]))]

failures = []


def run(args, env=None):
    environment = dict(os.environ, NEURA_GPU="off")
    environment.update(env or {})
    started = time.monotonic()
    try:
        result = subprocess.run([NEURA, *args], capture_output=True, encoding="utf-8", env=environment, timeout=60)
    except subprocess.TimeoutExpired:
        return None, time.monotonic() - started
    return result, time.monotonic() - started


slowest = 0.0
runs = 0
with tempfile.TemporaryDirectory(prefix="neura-heap-clamp-") as scratch:
    work = pathlib.Path(scratch)
    source = work / "heap.nra"
    source.write_text(PROGRAM, encoding="utf-8", newline="\n")
    built, _ = run(["build", str(source), "-o", str(work / "heap.nvr")])
    if built is None or built.returncode != 0:
        print("FAIL the source program did not build:", built.stderr if built else "timed out")
        sys.exit(1)
    image = work / "heap.nvr"
    seen = {}
    for label, flags, env in MODES:
        for workers in (1, 3):
            for repeat in range(2):
                result, wall = run(["run", *flags, "--parallel-workers", str(workers), "--max-heap-cells", "1000", str(image)], env)
                runs += 1
                where = f"{label}, {workers} workers, run {repeat + 1}"
                if result is None:
                    print("FAIL", where + ": still running after 60 s")
                    sys.exit(1)
                slowest = max(slowest, wall)
                text = result.stderr.replace(str(image), "IMAGE")
                seen.setdefault((result.returncode, text), []).append(where)
    if len(seen) > 1:
        failures.append("the runs disagree: " + "; ".join(f"{k[0]} {k[1].strip()!r} x{len(v)}" for k, v in seen.items()))
    for (status, text), places in seen.items():
        if status != 137 or "a parallel item passed the cells the run had left of its 1000-cell limit" not in text:
            failures.append(f"status {status}, stderr {text.strip()!r} ({places[0]})")

for failure in failures:
    print("FAIL", failure)
print(f"parallel heap clamp: {runs} runs, slowest {slowest:.2f} s, {len(failures)} failure(s)")
sys.exit(1 if failures else 0)
