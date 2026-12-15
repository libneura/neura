#!/usr/bin/env python3
"""Exercise the bounded journal through the SDK's neura-run entry point."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def check(condition, detail):
    if not condition:
        raise RuntimeError(detail)


pattern = re.compile(
    rb"tier: gc-journal epochs (\d+), writes (\d+), recorded (\d+), "
    rb"overflows (\d+), rejected (\d+), completed logs (\d+)"
)


def run_image(runner, image, capacity, tier, cells, env):
    run_env = env.copy()
    if capacity is not None:
        run_env["NEURA_EXPERIMENT_GC_JOURNAL"] = str(capacity)
    command = [runner, "--stats", "--tier-stats", "--max-steps", "100000000",
               "--max-heap-cells", str(cells), "--tier=" + str(tier), str(image), "--", "3000"]
    return subprocess.run(command, env=run_env, capture_output=True, timeout=60)


def serial_result(result):
    lines = result.stderr.splitlines()
    return result.returncode, result.stdout, [s for s in lines if s.startswith(b"stats:") or b": trap:" in s]


def main(compiler, runner):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NEURA_TIER")
           and k not in ("NEURA_EXPERIMENT_GC_JOURNAL", "NEURA_EXPERIMENT_PREFETCH_PAGES", "NEURA_JIT")}
    env["NEURA_GPU"] = "off"
    # The program is small: collections within a few hundred cells open the
    # epochs the journal records (RunLimits::soft_heap_window).
    env["NEURA_GC_WINDOW"] = "256"
    src = Path(__file__).with_name("overwrite.nra")
    with tempfile.TemporaryDirectory() as temp:
        image = Path(temp) / "overwrite.nvr"
        subprocess.run([compiler, "build", str(src), "-o", str(image)], env=env, timeout=60, check=True)
        for tier, mode in ((0, None), (2, None), (2, "interp")):
            run_env = dict(env, NEURA_TIER3=mode) if mode else env
            baseline = run_image(runner, image, None, tier, 2500, run_env)
            check(baseline.returncode == 0 and baseline.stdout.strip() == b"journal 389376 2", baseline.stderr)
            check(pattern.search(baseline.stderr) is None, "default path opted into a journal")
            for capacity in (0, 2, 1024):
                result = run_image(runner, image, capacity, tier, 2500, run_env)
                check(serial_result(result) == serial_result(baseline), (tier, capacity, result.stderr))
                counts = pattern.search(result.stderr)
                check(counts, result.stderr)
                epochs, writes, recorded, overflows, rejected, completed = (int(k) for k in counts.groups())
                if capacity == 0:
                    check(not any((epochs, writes, recorded, overflows, rejected, completed)), counts.group(0))
                elif capacity == 2:
                    check(overflows > 0 and rejected >= overflows and completed > 0, counts.group(0))
                else:
                    check(writes == 12000 and recorded == 9000 and overflows == 0 and completed > 0, counts.group(0))
                # A platform with no native heap pool can legitimately report
                # zero in both runs. Otherwise the journal must use both paths.
                for kind in (b"allocations", b"appends"):
                    fast = re.compile(kind + rb" fast (\d+), slow (\d+)")
                    normal = fast.search(baseline.stderr)
                    if normal and int(normal.group(1)):
                        logged = fast.search(result.stderr)
                        check(logged and int(logged.group(1)), (kind, result.stderr))
            # The first limit traps at startup. The second lets the overwrite
            # loop run and collect before trapping while formatting its result.
            for cells in (1200, 1500):
                tight = run_image(runner, image, None, tier, cells, run_env)
                check(tight.returncode != 0 and b"heap limit exceeded" in tight.stderr, tight.stderr)
                for capacity in (2, 1024):
                    result = run_image(runner, image, capacity, tier, cells, run_env)
                    check(serial_result(result) == serial_result(tight), (tier, capacity, cells, result.stderr))
                    if cells == 1500 and capacity == 1024:
                        counts = pattern.search(result.stderr)
                        check(counts and int(counts.group(3)) == 9000, result.stderr)
            print(f"tier {tier} ({mode or 'default'}): output, insertions, typed writes, overflow and heap traps agree")


if __name__ == "__main__":
    main(*sys.argv[1:])
