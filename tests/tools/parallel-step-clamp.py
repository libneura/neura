#!/usr/bin/env python3
"""A parallel item cannot outlast the run's step limit (gap 34 of
docs/design/MemorySafety031.md; docs/lang/Concurrency.md section 12).

A parallel item's step budget is the program's own (`Parallel.limits`). The run
clamps it to the steps the run has left when the item starts, and an item that
uses up the clamped budget ends the run with the run's own step-limit trap. Two
subjects: a source program whose item loops for ever under a budget of
768,799,245,984 steps, and the 617-byte image of the same shape that the native
image fuzz found (tests/backend/runtime-checks/parallel-item-budget-past-the-run-limit.nvra).
Each runs with `--max-steps 4000` at every tier, with the region JIT on and off,
with tier 3 machine code, its interpreter and neither (the region JIT and machine
code on Linux x86-64, where they exist), with one and with three
parallel workers, without a collector named and with --gc=auto, twice each. Every run must end with status 152 and the text
`step limit exceeded: 4000 steps` within seconds, and all of them must agree.

Usage: parallel-step-clamp.py <neura> <source-dir>
"""

import pathlib
import platform
import subprocess
import sys
import tempfile
import time

NEURA = str(pathlib.Path(sys.argv[1]).resolve())
SOURCE = pathlib.Path(sys.argv[2]).resolve()

PROGRAM = """import Std.Program as program;
import Std.Concurrent.Parallel as parallel;

const spin = func(start: int) -> int {
    let total = start;
    while (true) {
        total = total + 1;
    }
    return total;
};

let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let results = parallel.map([1], spin, parallel.limits(768799245984, 1000));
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
    import os
    environment = dict(os.environ, NEURA_GPU="off")
    environment.update(env or {})
    started = time.monotonic()
    try:
        result = subprocess.run([NEURA, *args], capture_output=True, encoding="utf-8", env=environment, timeout=30)
    except subprocess.TimeoutExpired:
        return None, time.monotonic() - started
    return result, time.monotonic() - started


with tempfile.TemporaryDirectory(prefix="neura-clamp-") as scratch:
    work = pathlib.Path(scratch)
    source = work / "clamp.nra"
    source.write_text(PROGRAM, encoding="utf-8", newline="\n")
    built, _ = run(["build", str(source), "-o", str(work / "clamp.nvr")])
    if built is None or built.returncode != 0:
        failures.append("the source program did not build: " + (built.stderr if built else "timed out"))
    assembled, _ = run(["assemble", str(SOURCE / "tests/backend/runtime-checks/parallel-item-budget-past-the-run-limit.nvra"),
                        "-o", str(work / "image.nvr")])
    if assembled is None or assembled.returncode != 0:
        failures.append("the image did not assemble: " + (assembled.stderr if assembled else "timed out"))
    slowest = 0.0
    runs = 0
    for subject in ("clamp.nvr", "image.nvr"):
        image = work / subject
        if not image.exists():
            continue
        seen = {}
        for label, flags, env in MODES:
            for workers in (1, 3):
                for repeat in range(2):
                    result, wall = run(["run", *flags, "--parallel-workers", str(workers), "--max-steps", "4000", str(image)], env)
                    runs += 1
                    where = f"{subject}, {label}, {workers} workers, run {repeat + 1}"
                    if result is None:
                        failures.append(f"{where}: still running after 30 s (the item outlasts the run's limit)")
                        print("FAIL", failures[-1])
                        sys.exit(1)
                    slowest = max(slowest, wall)
                    text = result.stderr.replace(str(image), "IMAGE")
                    seen.setdefault((result.returncode, text), []).append(where)
        if len(seen) > 1:
            failures.append(f"{subject}: the runs disagree: " + "; ".join(f"{k[0]} {k[1].strip()!r} x{len(v)}" for k, v in seen.items()))
        for (status, text), places in seen.items():
            if status != 152 or "step limit exceeded: 4000 steps" not in text or "(item" in text:
                failures.append(f"{subject}: status {status}, stderr {text.strip()!r} ({places[0]})")

for failure in failures:
    print("FAIL", failure)
print(f"parallel step clamp: {runs} runs, slowest {slowest:.2f} s, {len(failures)} failure(s)")
sys.exit(1 if failures else 0)
