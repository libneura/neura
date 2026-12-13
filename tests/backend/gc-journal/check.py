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
    src = Path(__file__).with_name("overwrite.nra")
    with tempfile.TemporaryDirectory() as temp:
        image = Path(temp) / "overwrite.nvr"
        subprocess.run([compiler, "build", str(src), "-o", str(image)], env=env, timeout=60, check=True)
        for tier in (0, 2):
            baseline = run_image(runner, image, None, tier, 2500, env)
            check(baseline.returncode == 0 and baseline.stdout.strip() == b"journal 389376 2", baseline.stderr)
            check(pattern.search(baseline.stderr) is None, "default path opted into a journal")
            for capacity in (0, 2, 1024):
                result = run_image(runner, image, capacity, tier, 2500, env)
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
                allocations = re.search(rb"allocations fast (\d+), slow (\d+)", result.stderr)
                if allocations:
                    check(int(allocations.group(1)) == 0, allocations.group(0))
            tight = run_image(runner, image, None, tier, 1200, env)
            check(tight.returncode != 0 and b"heap limit exceeded" in tight.stderr, tight.stderr)
            for capacity in (2, 1024):
                result = run_image(runner, image, capacity, tier, 1200, env)
                check(serial_result(result) == serial_result(tight), (tier, capacity, result.stderr))
            print(f"tier {tier}: exact output, typed-write counts, overflow and tight-heap trap parity")


if __name__ == "__main__":
    main(*sys.argv[1:])
