#!/usr/bin/env python3
"""Measure fresh CLI executions on Linux, including startup and trace I/O.

Use one logical CPU per physical core. The harness pins each child, checks
results and logical steps, and replays the last recording of each setting.
It makes no service or production qualification claim.
"""
import argparse
import json
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import tempfile
import time


HERE = Path(__file__).resolve().parent
WORKLOADS = {
    "one-way": (HERE / "rendezvous.nra", [], 4999950000),
    "round-trip": (HERE / "rendezvous.nra", ["--", "round"], 4999950000),
    "pipeline": (HERE.parent / "concurrency/channel-pipeline.nra", [], 99997853989),
    "compute": (HERE / "spawn-compute.nra", [], 31831321),
}


def cores():
    cpus = {}
    for cpu in sorted(os.sched_getaffinity(0)):
        topology = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
        cpus.setdefault((topology / "thread_siblings_list").read_text().strip(), cpu)
    return list(cpus.values())


def measure(args, cpus, name, directory):
    source, tail, answer = WORKLOADS[name]
    image = directory / (name + ".nvr")
    subprocess.run([args.neura, "build", source, "-o", image], check=True)
    configs = [("reference", 1), ("default", min(8, len(cpus)))]
    counts = range(1, min(8, len(cpus)) + 1) if args.all_workers else [n for n in (1, 2, 4, 8) if n <= len(cpus)]
    for n in counts:
        configs.append(("parallel", n))
        if args.all_workers or n in (1, counts[-1]):
            configs.append(("record", n))
    if args.before and name != "compute":
        configs.append(("before", 1))

    def run(mode, n, replay=False):
        trace = directory / f"{name}-{n}.trace"
        command = ["taskset", "-c", ",".join(map(str, cpus[-n:])),
                   args.before if mode == "before" else args.neura, "run", "--stats",
                   "--max-steps", "1000000000", "--task-quantum", str(args.quantum)]
        if mode == "reference":
            command.append("--scheduler=reference")
        elif mode != "default":
            command.extend(["--scheduler=parallel", "--scheduler-workers", "1" if replay else str(n)])
        if mode == "record":
            command.extend(["--replay" if replay else "--record", trace])
        start = time.perf_counter_ns()
        result = subprocess.run([*command, image, *tail], capture_output=True, timeout=90)
        elapsed = (time.perf_counter_ns() - start) / 1e9
        steps = re.search(rb"stats: steps (\d+),", result.stderr)
        if result.returncode or result.stdout != f"{answer}\n".encode() or not steps:
            raise RuntimeError((name, mode, n, result.returncode, result.stdout, result.stderr))
        return elapsed, int(steps[1]), b"scheduler: auto, parallel" in result.stderr

    times = {f"{m}-{n}": [] for m, n in configs}
    steps = None
    for i in range(args.runs):
        # Rotate the first measurement and alternate direction each pass.
        k = i % len(configs)
        order = configs[k:] + configs[:k]
        for mode, n in (order if i % 2 == 0 else reversed(order)):
            duration, actual, automatic = run(mode, n)
            if steps is None:
                steps = actual
            if actual != steps:
                raise RuntimeError(f"{name} {mode}-{n} executed {actual} steps, expected {steps}")
            if mode == "default":
                selection = "parallel" if automatic else "reference"
            times[f"{mode}-{n}"].append(duration)
    for mode, n in configs:
        if mode == "record" and run(mode, n, replay=True)[1] != steps:
            raise RuntimeError(f"{name} replay step mismatch")
    med = {key: statistics.median(samples) for key, samples in times.items()}
    one = med["parallel-1"]
    return {
        "steps": steps, "default": selection, "seconds": times, "medians": med,
        "one_worker_relative_to_reference": med["reference-1"] / one,
        "speedup": {n: one / med[f"parallel-{n}"] for mode, n in configs if mode == "parallel"},
        "efficiency": {n: one / (n * med[f"parallel-{n}"]) for mode, n in configs if mode == "parallel"},
        "recording_throughput_loss": {n: 1 - med[f"parallel-{n}"] / med[f"record-{n}"]
                                      for mode, n in configs if mode == "record"},
        "trace_bytes": {n: (directory / f"{name}-{n}.trace").stat().st_size
                        for mode, n in configs if mode == "record"},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", required=True, type=Path)
    parser.add_argument("--before", type=Path, help="pre-change CLI for the same channel images")
    parser.add_argument("--runs", type=int, default=7)
    parser.add_argument("--quantum", type=int, default=1024)
    parser.add_argument("--all-workers", action="store_true",
                        help="measure and replay every worker count from one through eight available cores")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    if args.runs < 1 or args.quantum < 1:
        parser.error("runs and quantum must be positive")
    cpus = cores()
    report = {"platform": platform.platform(), "cpus": cpus, "quantum": args.quantum, "runs": args.runs}
    with tempfile.TemporaryDirectory() as tmp:
        for name in WORKLOADS:
            report[name] = measure(args, cpus, name, Path(tmp))
            print(name, json.dumps({k: v for k, v in report[name].items() if k != "seconds"}), flush=True)
    if args.json:
        args.json.write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
