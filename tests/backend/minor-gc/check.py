#!/usr/bin/env python3
"""Minor collections reclaim what whole collections would.

Runs each program with every collection whole (NEURA_EXPERIMENT_OLD_GEN=0) and
with minor collections checked by a whole trace (NEURA_GC_VERIFY_MINOR=1), and
compares the output, the statistics and the heap-limit traps."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def check(condition, detail):
    if not condition:
        raise RuntimeError(detail)


# Heap limits and whether the run completes: ample room, a limit the churn
# meets at every collection, and two that trap while the kept list is built.
LIMITS = ((100000, True), (8000, True), (7000, False), (4000, False))

verified = re.compile(rb"neura: minor collections (\d+), each checked by a whole trace")


def run_image(runner, image, tier, cells, env):
    command = [runner, "--stats", "--gc=serial", "--max-steps", "100000000",
               "--max-heap-cells", str(cells), "--tier=" + str(tier), str(image), "--", "100000"]
    return subprocess.run(command, env=env, capture_output=True, timeout=120)


def observable(result):
    lines = result.stderr.splitlines()
    return result.returncode, result.stdout, [s for s in lines if s.startswith(b"stats:") or b": trap:" in s]


def main(compiler, runner):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NEURA_TIER")
           and k not in ("NEURA_EXPERIMENT_OLD_GEN", "NEURA_GC_VERIFY_MINOR", "NEURA_EXPERIMENT_GC_JOURNAL",
                         "NEURA_JIT")}
    env["NEURA_GPU"] = "off"
    check_program(compiler, runner, env, "churn", LIMITS, b"minor 60156684 2000 137\n")
    # A changing root that is also reachable through a stable one should
    # not force every collection to retrace the old generation.
    check_program(compiler, runner, env, "reachable", ((100000, True), (5000, False)),
                  b"933 511 replacement 9458862\n")


def check_program(compiler, runner, env, name, limits, expected):
    src = Path(__file__).with_name(name + ".nra")
    with tempfile.TemporaryDirectory() as temp:
        image = Path(temp) / (name + ".nvr")
        subprocess.run([compiler, "build", str(src), "-o", str(image)], env=env, timeout=60, check=True)
        for tier, mode in ((0, None), (2, None), (2, "interp")):
            tier_env = dict(env, NEURA_TIER3=mode) if mode else env
            whole_env = dict(tier_env, NEURA_EXPERIMENT_OLD_GEN="0", NEURA_GC_VERIFY_MINOR="1")
            minor_env = dict(tier_env, NEURA_GC_VERIFY_MINOR="1")
            for cells, completes in limits:
                whole = run_image(runner, image, tier, cells, whole_env)
                minor = run_image(runner, image, tier, cells, minor_env)
                plain = run_image(runner, image, tier, cells, tier_env)
                if completes:
                    check(whole.returncode == 0 and whole.stdout == expected, (cells, whole.stderr))
                else:
                    check(whole.returncode != 0 and b"heap limit exceeded" in whole.stderr, (cells, whole.stderr))
                check(observable(minor) == observable(whole), (tier, mode, cells, minor.stderr, whole.stderr))
                check(observable(plain) == observable(whole), (tier, mode, cells, plain.stderr, whole.stderr))
                none = verified.search(whole.stderr)
                check(none and int(none.group(1)) == 0, whole.stderr)
                some = verified.search(minor.stderr)
                check(some, minor.stderr)
                # Without minor collections the comparison shows nothing.
                if completes:
                    check(int(some.group(1)) >= 8, (tier, mode, cells, some.group(0)))
            print(f"{name} tier {tier} ({mode or 'default'}): output, statistics and heap traps agree")


if __name__ == "__main__":
    main(*sys.argv[1:])
