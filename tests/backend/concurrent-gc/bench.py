#!/usr/bin/env python3
"""Linux paired benchmark. Use an idle Release build and two physical cores.

python3 tests/backend/concurrent-gc/bench.py build-gc --cpus 2,3 --pairs 12 --output results.json

Use --trial auto to compare the default adaptive policy with serial.
Both tracks use the reference scheduler. Automatic scheduling can run
tasks in parallel for just one GC policy and change the live heap.
Cold measures a new neura-run process. Warm measures a second VM execution
in one process using a loaded image and warmed tier cache. Warm RSS includes
warmup. GC phase times are owner wall time. Measured GC CPU covers owner
pause intervals and helper CPU, excluding mutator work outside pauses. Pause
percentiles are histogram upper bounds, summarized as medians across samples.
Use --no-tier-stats separately to measure throughput, launch, memory and CPU
without the tier timing hooks or GC reports. Both modes keep --stats for
outcome checks. Use compare.py to summarize repeats with identical settings.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
from statistics import median
import subprocess
import tempfile

from check import SUMMARY, TESTS, build, environment, require, sweep_stats
from compare import OUTCOME, paired

# Source relative to tests/, heap cells, guest arguments.
CASES = {
    "small": ("backend/concurrent-object-mark/unsupported", 2048, []),
    "churn": ("backend/gc-journal/overwrite", 7500, ["60000"]),
    "retained": ("backend/concurrent-gc/retained", 7500, []),
    "large": ("backend/concurrent-gc/retained", 60000, ["large"]),
    "detach": ("backend/concurrent-gc/detach", 400000, ["x"]),
    "text": ("benchmarks/strings", 1000000, ["20000"]),
    "requests": ("benchmarks/concurrency/request-latency", 1000000, []),
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def check_idle():
    # Reject observed build overlap. Short-lived processes between checks
    # are not detectable, so still use a dedicated idle machine.
    for path in Path("/proc").glob("[0-9]*/comm"):
        try:
            name = path.read_text().strip()
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            continue
        require(name not in ("ninja", "make", "cc1plus", "cc1", "clang", "clang++", "ld", "ld.lld"),
                f"build process active ({name})")


def execute(command):
    check_idle()
    child = subprocess.run(command, capture_output=True, env=environment(), timeout=60)
    check_idle()
    report = child.stderr
    require(child.returncode == 0, (command, report))
    process = re.search(rb"process: elapsed (\d+) ns, cpu (\d+) ns, peak RSS (\d+) KiB", report)
    require(process, report)
    result = dict(zip(("elapsed_ns", "cpu_ns", "peak_rss_kib"), map(int, process.groups())))
    result["stdout_sha256"] = digest(child.stdout)
    return result, report


def sample(command, phase, instrument):
    row, report = execute(command)
    if phase == "warm":
        elapsed, cpu = re.search(rb"warm: elapsed (\d+) ns, cpu (\d+) ns", report).groups()
        row.update(elapsed_ns=int(elapsed), cpu_ns=int(cpu))
    counts = re.search(rb"stats: steps (\d+), peak heap cells (\d+).*?host requests (\d+)", report)
    require(counts, report)
    row.update(zip(("steps", "peak_cells", "host_requests"), map(int, counts.groups())))
    row["executions_per_second"] = 1e9 / row["elapsed_ns"]
    if not instrument:
        require(b"tier:" not in report, report)
        return row
    pauses = re.search(rb"collection pauses (\d+), p99 <= (\d+) us, max (\d+) us", report)
    if pauses:
        row.update(zip(("collections", "p99_upper_us", "max_us"), map(int, pauses.groups())))
        bounds = re.search(rb"collection percentiles: p50 <= (\d+) us, p95 <= (\d+) us", report)
        tail = re.search(rb"p99\.9 <= (\d+) us", report)
        phases = re.search(rb"collection phases: mark (\d+) ns, sweep (\d+) ns", report)
        row.update(zip(("p50_upper_us", "p95_upper_us"), map(int, bounds.groups())))
        row.update(zip(("mark_ns", "sweep_ns"), map(int, phases.groups())))
        require(row["p50_upper_us"] <= row["p95_upper_us"] <= row["p99_upper_us"] <= row["max_us"], report)
        if tail:  # Runtimes predating the p99.9 diagnostic still report p99.
            row["p999_upper_us"] = int(tail[1])
            require(row["p99_upper_us"] <= row["p999_upper_us"] <= row["max_us"], report)
    else:
        row["collections"] = 0
    helper = SUMMARY.search(report)
    row["concurrent_report"] = bool(helper)
    if helper:
        row.update(zip(("started", "adopted", "reused", "fallback", "submitted_bytes", "released_bytes",
                        "helper_cpu_ns", "cached"), map(int, helper.groups())))
        require(row["submitted_bytes"] == row["released_bytes"], report)
        require(row["adopted"] <= row["started"] and
                row["adopted"] + row["cached"] + row["fallback"] == row["collections"], report)
        row.update(sweep_stats(report))
    owner = re.search(rb"collection owner CPU (\d+) ns", report)
    if owner or not pauses:
        row["owner_pause_cpu_ns"] = int(owner[1]) if owner else 0
        row["measured_gc_cpu_ns"] = row["owner_pause_cpu_ns"] + row.get("helper_cpu_ns", 0)
    return row


def measure(name, paths, folder, pairs, instrument, trial):
    source, cells, args = CASES[name]
    src = TESTS / (source + ".nra")
    image = folder / (name + ".nvr")
    source_hash = digest(src.read_bytes())
    build(paths["neura"], src, image)
    image_hash = digest(image.read_bytes())
    rows = []
    reference = None
    summary = {}
    for phase in ("cold", "warm"):
        for pair in range(pairs):
            modes = ("serial", trial)
            for mode in (modes if pair % 2 == 0 else reversed(modes)):
                if phase == "warm":
                    flags = [] if instrument else ["--no-tier-stats"]
                    command = [paths["neura_gc_warm"], *flags, image, mode, str(cells), *args]
                else:
                    flags = ["--tier-stats"] if instrument else []
                    command = [paths["neura-run"], "--stats", *flags, "--gc=" + mode, "--scheduler=reference",
                               "--max-heap-cells", str(cells), image, "--", *args]
                row = sample([paths["neura_gc_warm"], "--measure", *command], phase, instrument)
                if instrument:
                    expected = mode == "concurrent" or (mode == "auto" and name in ("retained", "large"))
                    require(row["concurrent_report"] == expected, (name, phase, mode, row))
                outcome = [row[k] for k in OUTCOME]
                if reference is None:
                    reference = outcome
                require(reference == outcome, (name, phase, pair, mode, reference, row))
                rows.append(dict(phase=phase, pair=pair, mode=mode, **row))
        for mode in modes:
            group = [r for r in rows if r["mode"] == mode and r["phase"] == phase]
            keys = set.intersection(*(set(r) for r in group)) - {"pair", "concurrent_report"}
            numbers = {k: median(r[k] for r in group) for k in keys if isinstance(group[0][k], (int, float))}
            summary[phase + "_" + mode] = numbers
            print(name, phase, mode, f"{numbers['elapsed_ns'] / 1e6:.3f} ms",
                  f"p99 <= {numbers.get('p99_upper_us', 'n/a')} us", flush=True)
    if instrument and name in ("retained", "large"):
        for phase in ("cold", "warm"):
            require(any(r.get("adopted", 0) >= 2 for r in rows if r["phase"] == phase and r["mode"] == trial),
                    f"{phase} retained workload did not demonstrate repeated adoption")
            if name == "large":
                require(any(r.get("reclaimed_handles", 0) for r in rows if r["phase"] == phase),
                        f"{phase} large workload did not demonstrate concurrent reclamation")
    require(source_hash == digest(src.read_bytes()) and image_hash == digest(image.read_bytes()),
            f"{name} source or image changed during measurement")
    return dict(source=source, source_sha256=source_hash, image_sha256=image_hash,
                heap_cells=cells, arguments=args, samples=rows, medians=summary,
                **{f"paired_{trial}_over_serial": paired([rows], pairs, trial)})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--cpus", required=True, help="comma-separated Linux CPU numbers")
    parser.add_argument("--trial", choices=("auto", "concurrent"), default="concurrent")
    parser.add_argument("--pairs", type=int, default=12)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--no-tier-stats", dest="instrument", action="store_false",
                        help="keep guest counters but omit profiling and GC telemetry")
    args = parser.parse_args()
    require(args.pairs >= 2 and args.pairs % 2 == 0, "use a positive even number of pairs")
    cache = (args.build / "CMakeCache.txt").read_text().splitlines()
    require("CMAKE_BUILD_TYPE:STRING=Release" in cache, "requires a Release build")
    paths = {name: args.build.resolve() / name for name in ("neura", "neura-run", "neura_gc_warm")}
    cpus = set(map(int, args.cpus.split(",")))
    os.sched_setaffinity(0, cpus)
    require(os.sched_getaffinity(0) == cpus, "requested affinity unavailable")

    def binary_hashes():
        files = [*paths.values(), *(args.build / "lib" / "neura").glob("libneura-*.so")]
        return {p.name: digest(p.read_bytes()) for p in files}

    data = dict(trial=args.trial, cpus=sorted(cpus), platform=platform.platform(), pairs=args.pairs, cases={},
                binaries_sha256=binary_hashes(), scheduler="reference", tier_stats=args.instrument, complete=False)
    with tempfile.TemporaryDirectory() as folder:
        for name in CASES:
            data["cases"][name] = measure(name, paths, Path(folder), args.pairs, args.instrument, args.trial)
            if len(data["cases"]) == len(CASES):
                require(data["binaries_sha256"] == binary_hashes(), "binaries changed during measurement")
                data["complete"] = True
            args.output.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")


if __name__ == "__main__":
    main()
