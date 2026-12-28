#!/usr/bin/env python3
"""Every collection marks all that is reachable, in every collector mode.

For a build with NEURA_TEST_HEAP_TRACE=ON, which traces the whole heap before
each sweep and aborts on a reachable entry without a mark. The programs move
elements between long-lived places at small collection windows; the output
must be that of whole collections."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

# Program, its arguments with the seed at {}, and whether serial runs of it
# must have minor collections.
PROGRAMS = (("places", "6000 {} 0", False), ("places", "600 {} 1", True), ("texts", "20000 {}", False))
SEEDS = (1, 2, 3)
counts = re.compile(rb"neura: heap traces: whole (\d+), minor (\d+), concurrent (\d+); "
                    rb"unreachable entries kept (\d+)")


def check(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def main(compiler, runner):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NEURA_TIER", "NEURA_EXPERIMENT", "NEURA_GC"))
           and k != "NEURA_JIT"}
    env.update(NEURA_GPU="off", NEURA_TEST_HEAP_TRACE="1")
    with tempfile.TemporaryDirectory() as temp:
        for name, arguments, minors in PROGRAMS:
            image = Path(temp) / (name + ".nvr")
            subprocess.run([compiler, "build", str(Path(__file__).with_name(name + ".nra")), "-o", str(image)],
                           env=env, timeout=60, check=True)
            totals = {}
            for seed in SEEDS:
                expected = None
                for window in ("64", "256"):
                    for mode, tier, extra in (("serial", 2, {"NEURA_EXPERIMENT_OLD_GEN": "0"}), ("serial", 0, {}),
                                              ("serial", 2, {}), ("auto", 0, {}), ("auto", 2, {}),
                                              ("concurrent", 0, {}), ("concurrent", 2, {})):
                        result = subprocess.run([runner, "--gc=" + mode, "--tier=" + str(tier), str(image), "--",
                                                 *arguments.format(seed).split()], env=dict(env, NEURA_GC_WINDOW=window, **extra),
                                                capture_output=True, timeout=120)
                        where = (name, arguments, seed, window, mode, tier, extra, result.stderr)
                        expected = expected or result.stdout
                        check(result.returncode == 0 and result.stdout == expected, (result.stdout, *where))
                        found = counts.search(result.stderr)
                        check(found, where)
                        whole, minor, concurrent, kept = map(int, found.groups())
                        check(whole + minor + concurrent > 0 and kept == 0, where)
                        old = totals.setdefault(mode, (0, 0, 0))
                        totals[mode] = (old[0] + whole, old[1] + minor, old[2] + concurrent)
            check(not minors or totals["serial"][1] > 0, totals)
            for mode, (whole, minor, concurrent) in totals.items():
                print(f"{name} {arguments} --gc={mode}: {whole} whole, {minor} minor, {concurrent} concurrent collections")


if __name__ == "__main__":
    main(*sys.argv[1:])
