#!/usr/bin/env python3
"""Generational collections keep what is reachable and trap where whole ones do.

Runs one program with every collection whole (NEURA_EXPERIMENT_OLD_GEN=0) and
with generational collections (NEURA_EXPERIMENT_GENERATIONS=1) checked by a
whole trace (NEURA_GC_VERIFY_MINOR=1), at a small collection window so that
the heap is a large one. The output and the heap-limit traps must agree, and
with generational collections the statistics must be the same at every tier."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def check(condition, detail):
    if not condition:
        raise RuntimeError(detail)


# Heap limits and whether the run completes: ample room, room for what is
# reachable but not for what generational collections leave between major
# ones, and two that trap.
LIMITS = ((200000, True), (51000, True), (50500, False), (4000, False))
EXPECTED = b"generations 30171357 1500\n"

verified = re.compile(rb"neura: generational collections (\d+), each checked by a whole trace; "
                      rb"major collections (\d+), looks through every old entry (\d+)")


def run_image(runner, image, tier, cells, env):
    command = [runner, "--stats", "--gc=serial", "--max-steps", "1000000000",
               "--max-heap-cells", str(cells), "--tier=" + str(tier), str(image), "--", "3000"]
    return subprocess.run(command, env=env, capture_output=True, timeout=300)


def outcome(result):
    return result.returncode, result.stdout, [s for s in result.stderr.splitlines() if b": trap:" in s]


def statistics(result):
    return [s for s in result.stderr.splitlines() if s.startswith(b"stats:") and b"tier" not in s]


def check_moves(compiler, runner, env, temp):
    """Old elements that move into lists which a major collection marked while
    they were empty, for a few seeds of the moves; at tier 2 also with the
    consistency checks of NEURA_TIER3_VERIFY."""
    image = Path(temp) / "moves.nvr"
    subprocess.run([compiler, "build", str(Path(__file__).with_name("moves.nra")), "-o", str(image)],
                   env=env, timeout=60, check=True)

    def run(tier, seed, extra):
        return subprocess.run([runner, "--gc=serial", "--tier=" + str(tier), str(image), "--", "12000", str(seed)],
                              env=dict(env, **extra), capture_output=True, timeout=300)

    generations = {"NEURA_EXPERIMENT_GENERATIONS": "1", "NEURA_GC_VERIFY_MINOR": "1"}
    for seed in (1, 2, 3):
        whole = run(2, seed, {"NEURA_EXPERIMENT_OLD_GEN": "0"})
        check(whole.returncode == 0 and whole.stdout.startswith(b"moves "), (seed, whole.stdout, whole.stderr))
        for tier, extra in ((0, {}), (2, {}), (2, {"NEURA_TIER3": "interp"}), (2, {"NEURA_TIER3_VERIFY": "1"})):
            moved = run(tier, seed, dict(generations, **extra))
            check(moved.returncode == 0 and moved.stdout == whole.stdout, (tier, extra, seed, moved.stdout, moved.stderr))
            counts = verified.search(moved.stderr)
            check(counts and int(counts.group(2)) >= 2, (tier, extra, seed, moved.stderr))
    print("moved elements stay: output agrees with whole collections")


def main(compiler, runner):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NEURA_TIER")
           and k not in ("NEURA_EXPERIMENT_OLD_GEN", "NEURA_EXPERIMENT_GENERATIONS", "NEURA_GC_VERIFY_MINOR",
                         "NEURA_EXPERIMENT_GC_JOURNAL", "NEURA_JIT")}
    env["NEURA_GPU"] = "off"
    env["NEURA_GC_WINDOW"] = "256"
    src = Path(__file__).with_name("graphs.nra")
    with tempfile.TemporaryDirectory() as temp:
        image = Path(temp) / "graphs.nvr"
        subprocess.run([compiler, "build", str(src), "-o", str(image)], env=env, timeout=60, check=True)
        across = {}
        for tier, mode in ((0, None), (2, None), (2, "interp")):
            tier_env = dict(env, NEURA_TIER3=mode) if mode else env
            whole_env = dict(tier_env, NEURA_EXPERIMENT_OLD_GEN="0")
            checked_env = dict(tier_env, NEURA_EXPERIMENT_GENERATIONS="1", NEURA_GC_VERIFY_MINOR="1")
            plain_env = dict(tier_env, NEURA_EXPERIMENT_GENERATIONS="1")
            for cells, completes in LIMITS:
                whole = run_image(runner, image, tier, cells, whole_env)
                checked = run_image(runner, image, tier, cells, checked_env)
                plain = run_image(runner, image, tier, cells, plain_env)
                if completes:
                    check(whole.returncode == 0 and whole.stdout == EXPECTED, (cells, whole.stdout, whole.stderr))
                else:
                    check(whole.returncode != 0 and b"heap limit exceeded" in whole.stderr, (cells, whole.stderr))
                check(outcome(checked) == outcome(whole), (tier, mode, cells, checked.stderr, whole.stderr))
                check(outcome(plain) == outcome(whole), (tier, mode, cells, plain.stderr, whole.stderr))
                check(statistics(plain) == statistics(checked), (tier, mode, cells, plain.stderr, checked.stderr))
                counts = verified.search(checked.stderr)
                check(counts, checked.stderr)
                # Without these the comparison shows nothing: collections of
                # the kind, major ones, and a record of writes that overflowed.
                if cells == LIMITS[0][0]:
                    collections, major, looks = (int(counts.group(i)) for i in (1, 2, 3))
                    check(collections >= 1000 and major >= 8 and looks >= 1, (tier, mode, counts.group(0)))
                across.setdefault(cells, []).append((tier, mode, statistics(plain)))
            print(f"tier {tier} ({mode or 'default'}): output and heap traps agree with whole collections")
        for cells, runs in across.items():
            for tier, mode, lines in runs[1:]:
                check(lines == runs[0][2], (cells, tier, mode, lines, runs[0][2]))
        print("statistics agree between tiers")
        check_moves(compiler, runner, env, temp)


if __name__ == "__main__":
    main(*sys.argv[1:])
