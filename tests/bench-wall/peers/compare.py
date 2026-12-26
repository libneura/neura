#!/usr/bin/env python3
"""Linux, one logical CPU. Measure a frozen bench-wall subset, never a headline NPI."""

import argparse
import datetime
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys

# Keep the run order and evaluation inputs fixed across builds.
SIZES = {
    "collatz": 100000, "mandelbrot": 80, "string-building": 400000, "text-split": 15000,
    "parse-results": 500, "hash-map": 200000, "object-churn": 1000, "binary-trees": 16,
}
EXTRA_SIZES = {
    "closures": 400, "dispatch": 600, "fannkuch": 9, "matrix-multiply": 90, "nbody": 2500,
    "sha256": 500000, "sieve": 3000000, "sort": 250000, "spectral-norm": 64,
}
RUST_CASES = {"collatz", "mandelbrot", "string-building", "text-split", "parse-results"}
WARMUPS = {"neura": 2, "go": 2, "rust": 2, "csharp": 10, "java": 10}
FORKS = {"cold": 5, "warm": 3}
SAMPLES = 3
RSS_KIB = 512 * 1024
STEPS = "1000000000000"
CELLS = "67108864"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def invocation(args, name, size, language, warmups, samples):
    out = args.out
    # Do not inherit user tuning flags, preloads or Neura tier overrides.
    env = {k: os.environ[k] for k in ("PATH", "HOME", "XDG_RUNTIME_DIR", "DOTNET_ROOT") if k in os.environ}
    env["LC_ALL"] = "C"
    base = [name, str(size)]
    extra = [str(warmups), str(samples)] if warmups else []
    if language in ("neura", "previous"):
        runtime, harness = args.runtime, out / "warm-neura"
        if language == "previous":
            runtime, harness, _ = args.previous
        env.update(NEURA_GPU="off", LD_LIBRARY_PATH=str(runtime / "lib/neura"))
        image = out / "images" / (name + ".nvr")
        if warmups:
            cmd = [harness, image, str(size), *extra, STEPS, CELLS]
        else:
            cmd = [runtime / "neura-run", "--max-steps", STEPS, "--max-heap-cells", CELLS,
                   image, "--", str(size)]
    elif language == "java":
        cmd = ["java", "-XX:+UseSerialGC", "-Xmx384m", "-cp", out / "java"]
        if warmups:
            cmd.extend(["-Xbatch", "Warm", *base, *extra])
        else:
            main = "NBody" if name == "nbody" else "".join(part.capitalize() for part in name.split("-"))
            cmd.extend([main, str(size)])
    elif language == "csharp":
        if warmups:
            env["DOTNET_TieredCompilation"] = "0"  # optimizing JIT on first compilation
        cmd = [out / "csharp/bin/Peers/release/Peers", *base, *extra]
    elif language in ("go", "rust"):
        if language == "go":
            env["GOMAXPROCS"] = "1"
        cmd = [out / (language + "-peer"), *base, *extra]
    else:
        raise ValueError(language)
    return [out / "measure", *cmd], env


def measure(cmd, env, samples):
    process = subprocess.run(cmd, env=env, capture_output=True)
    output = process.stdout
    diagnostic = process.stderr.decode(errors="replace")
    timing = diagnostic.splitlines()[-1].split() if diagnostic else []
    if len(timing) != 4 or timing[0] != "process":
        raise ValueError(f"missing process metrics: {diagnostic[:500]}")
    elapsed, cpu, rss = float(timing[1]), float(timing[2]), int(timing[3])
    elapsed_ms = [float(s.split()[1]) * 1000 for s in diagnostic.splitlines() if s.startswith("sample ")]
    row = {
        "output_sha256": hashlib.sha256(output).hexdigest(),
        "wall_ms": elapsed_ms if samples else [elapsed],
        "process_ms": elapsed,
        "process_cpu_ms": cpu,
        "peak_rss_kib": rss,
    }
    if process.returncode != 0 or not output or len(elapsed_ms) != samples:
        row["error"] = f"exit {process.returncode}, stderr: {diagnostic[:500]}"
    elif rss > RSS_KIB:
        row["error"] = "process RSS exceeds eligibility ceiling"
    elif not all(math.isfinite(v) and v > 0 for v in row["wall_ms"]):
        row["error"] = "invalid elapsed time"
    return output, row


def summarize(rows):
    values = [statistics.median(row["wall_ms"]) for row in rows]
    return {
        "wall_ms": statistics.median(values),
        "fork_range_ms": [min(values), max(values)],
        "process_cpu_ms": statistics.median(row["process_cpu_ms"] for row in rows),
        "peak_rss_kib": max(row["peak_rss_kib"] for row in rows),
    }


def run_case(args, name, size, track, expected):
    warm = track == "warm"
    samples = args.samples if warm else 0
    languages = [k for k in WARMUPS if (k != "rust" or name in RUST_CASES) and (k != "go" or name in SIZES)]
    rows = {k: [] for k in languages}
    if args.previous:
        rows["previous"] = []
    passed = True
    for fork in range(args.forks[track]):
        # Rotate which implementation runs first in each independent fork.
        start = fork % len(languages)
        order = languages[start:] + languages[:start]
        if args.previous:
            # Keep paired Neura runs adjacent; alternate old/new and new/old.
            order.insert(order.index("neura") + fork % 2, "previous")
        for lang in order:
            warmups = args.warmups.get(lang, args.warmups["neura"]) if warm else 0
            cmd, env = invocation(args, name, size, lang, warmups, samples)
            try:
                out, row = measure(cmd, env, samples)
                if "error" not in row:
                    if expected is None:
                        expected = out
                    if expected != out:
                        row["error"] = "output mismatch"
                        row["actual"] = out.decode(errors="replace")[:500]
            except (OSError, ValueError, IndexError) as error:
                row = {"error": str(error)}
            if "error" in row:
                passed = False
                print(f"{name} {track} {lang}: {row['error']}", file=sys.stderr, flush=True)
            rows[lang].append(row)

    result = {"case": name, "size": size, "track": track, "eligible": passed, "forks": rows,
              "expected": expected.decode(errors="replace") if expected is not None else None}
    if passed and not args.smoke:
        summary = {lang: summarize(values) for lang, values in rows.items()}
        for values in summary.values():
            values["reference_over_neura"] = values["wall_ms"] / summary["neura"]["wall_ms"]
        result["summary"] = summary
        if args.previous:
            result["paired_speedups"] = [
                statistics.median(old["wall_ms"]) / statistics.median(new["wall_ms"])
                for old, new in zip(rows["previous"], rows["neura"], strict=True)
            ]
        display = " ".join(f"{k}={v['wall_ms']:.3f}" for k, v in summary.items())
        print(f"{name} {track} ms: {display}", flush=True)
    return result, expected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path, help="build.sh output")
    parser.add_argument("runtime", type=Path, help="build containing neura-run and lib/neura")
    parser.add_argument("report", type=Path, help="new JSONL file")
    parser.add_argument("--revision", required=True, help="source revision of the supplied runtime")
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--smoke", action="store_true", help="small odd sizes, one fork, no scores")
    parser.add_argument("--extended", action="store_true",
                        help="all 17 full sizes with Java and C#, extra warmups and samples for all peers")
    parser.add_argument("--previous", nargs=3, metavar=("RUNTIME", "WARM_EXE", "REVISION"),
                        help="interleave a second runtime on identical images")
    args = parser.parse_args()
    sizes = SIZES | EXTRA_SIZES if args.extended else SIZES
    args.warmups = dict.fromkeys(WARMUPS, 12) if args.extended else WARMUPS
    args.samples = 7 if args.extended else SAMPLES
    args.forks = {"cold": 5, "warm": 5} if args.extended else FORKS
    if args.smoke:
        sizes = {name: 5 if name == "fannkuch" else 11 for name in sizes}
        args.warmups = dict.fromkeys(WARMUPS, 1)
        args.samples = 1
        args.forks = dict.fromkeys(FORKS, 1)
    args.out = args.out.resolve()
    args.runtime = args.runtime.resolve()
    os.sched_setaffinity(0, {args.cpu})
    images = {name: digest(args.out / "images" / (name + ".nvr")) for name in sizes}
    if args.previous:
        old, warm, revision = args.previous
        args.previous = Path(old).resolve(), Path(warm).resolve(), revision
    peers = [args.out / "go-peer", args.out / "rust-peer", args.out / "measure",
             *sorted((args.out / "java").glob("*.class")),
             *sorted((args.out / "csharp/bin/Peers/release").glob("*"))]
    header = {
        "format": "bench-wall-peers-v1", "smoke": args.smoke, "extended": args.extended,
        "peers": {str(path.relative_to(args.out)): digest(path) for path in peers if path.is_file()},
        "revision": args.revision, "started": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "platform": platform.system() + " " + platform.release() + " " + platform.machine(),
        "cpu": args.cpu,
        "model": next((s.split(":")[1].strip() for s in Path("/proc/cpuinfo").read_text().splitlines()
                       if s.startswith("model name")), platform.machine()),
        "memory": Path("/proc/meminfo").read_text().splitlines()[0],
        "rss_ceiling_kib": RSS_KIB, "versions": (args.out / "versions.txt").read_text().splitlines(),
        "images": images, "runner": digest(args.runtime / "neura-run"),
        "core": digest(next((args.runtime / "lib/neura").glob("libneura-core-*.so"))),
        "warm_neura": digest(args.out / "warm-neura"),
        "warmups": args.warmups if not args.smoke else 1,
        "warm_samples": args.samples,
        "fork_counts": args.forks if not args.smoke else 1,
    }
    if args.previous:
        old, warm, revision = args.previous
        header["previous"] = {
            "revision": revision, "runner": digest(old / "neura-run"),
            "core": digest(next((old / "lib/neura").glob("libneura-core-*.so"))),
            "warm_neura": digest(warm),
        }
    ok = True
    with args.report.open("x") as report:
        print(json.dumps(header), file=report, flush=True)
        for name, size in sizes.items():
            expected = None
            for track in FORKS:
                row, expected = run_case(args, name, size, track, expected)
                print(json.dumps(row), file=report, flush=True)
                ok &= row["eligible"]
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
