#!/usr/bin/env python3
"""Summarize matching bench.py runs, preserving the order of each pair.

python3 -B tests/backend/concurrent-gc/compare.py first.json second.json --output paired.json

All ratios are trial (concurrent or auto) / serial. Higher throughput is better. Lower time,
CPU and memory are better. MAD is the unscaled median absolute deviation.
Pause ratios compare histogram upper bounds. They do not estimate the exact
pause distribution or a confidence interval. Zero denominators are counted
and excluded from ratios. Separate repeat medians show reproducibility.
"""
import argparse
import json
from pathlib import Path
from statistics import median

from check import require

METRICS = ("elapsed_ns", "executions_per_second", "cpu_ns", "peak_rss_kib",
           "p50_upper_us", "p95_upper_us", "p99_upper_us", "p999_upper_us", "max_us",
           "mark_ns", "sweep_ns", "measured_gc_cpu_ns")
OUTCOME = ("stdout_sha256", "steps", "peak_cells", "host_requests")


def ratios(pairs, metric):
    observations = [(repeat, serial_first, trial[metric] / base[metric])
                    for repeat, serial_first, base, trial in pairs if base[metric] > 0]
    values = [value for _, _, value in observations]
    summary = dict(count=len(values), zero_baselines=len(pairs) - len(values))
    if not values:
        return summary

    def middle(group):
        items = list(group)
        return median(items) if items else None

    center = median(values)
    summary.update(median=center, mad=median(abs(v - center) for v in values),
                   minimum=min(values), maximum=max(values),
                   lower=sum(v < 1 for v in values), equal=values.count(1), higher=sum(v > 1 for v in values),
                   serial_first=middle(v for _, first, v in observations if first),
                   trial_first=middle(v for _, first, v in observations if not first),
                   repeat_medians=[middle(v for i, _, v in observations if i == repeat)
                                   for repeat in range(pairs[-1][0] + 1)])
    return summary


def paired(rounds, count, policy="concurrent"):
    """Validate complete, counterbalanced pairs before using timing data."""
    require(count >= 2 and count % 2 == 0, "expected an even number of pairs")
    reference = tuple(rounds[0][0][key] for key in OUTCOME)
    result = {}
    for phase in ("cold", "warm"):
        pairs = []
        for repeat, rows in enumerate(rounds):
            samples = [r for r in rows if r["phase"] == phase]
            require(len(rows) == 4 * count and len(samples) == 2 * count, "incomplete run")
            for index in range(count):
                first, second = samples[2 * index:2 * index + 2]
                base, trial = (first, second) if index % 2 == 0 else (second, first)
                require(base["pair"] == trial["pair"] == index and
                        (base["mode"], trial["mode"]) == ("serial", policy), "bad pair order")
                for row in (base, trial):
                    require(tuple(row[key] for key in OUTCOME) == reference, "guest outcome changed")
                pairs.append((repeat, first is base, base, trial))
        metrics = {}
        for key in METRICS:
            present = sum(key in row for _, _, a, b in pairs for row in (a, b))
            if present:
                require(present == len(pairs) * 2, f"incomplete metric {key} in {phase}")
                metrics[key] = ratios(pairs, key)
        result[phase] = metrics
    return result


def combine(runs):
    require(all(r.get("complete", True) and r["cases"] for r in runs), "incomplete report")
    base = runs[0]
    policy = base.get("trial", "concurrent")
    require(policy in ("auto", "concurrent"), "unknown trial")
    for run in runs[1:]:
        require(run.get("trial", "concurrent") == policy, "mixed GC policies")
        for key in ("cpus", "platform", "pairs", "binaries_sha256"):
            require(base[key] == run[key], f"mismatched {key}")
        require(base.get("tier_stats", True) == run.get("tier_stats", True), "mixed profiling settings")
        require(base.get("scheduler") == run.get("scheduler"), "mixed scheduler settings")
        require(base["cases"].keys() == run["cases"].keys(), "workload sets differ")
    results = {}
    for name in base["cases"]:
        cases = [run["cases"][name] for run in runs]
        for case in cases[1:]:
            for key in ("image_sha256", "source_sha256", "arguments", "heap_cells"):
                require(cases[0][key] == case[key], f"{name} mismatched {key}")
        results[name] = paired([case["samples"] for case in cases], base["pairs"], policy)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path, nargs="+")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    sources = [path.resolve() for path in args.runs]
    require(len(set(sources)) == len(sources) and args.output.resolve() not in sources,
            "use distinct report and output paths")
    runs = [json.loads(path.read_text()) for path in sources]
    results = combine(runs)
    policy = runs[0].get("trial", "concurrent")
    data = dict(inputs=list(map(str, sources)), ratio=f"{policy} / serial", cases=results)
    args.output.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")
    print(f"{policy.capitalize()} / serial paired median (MAD)")
    for name, phases in results.items():
        for phase, metrics in phases.items():
            fields = [f"{k} {v['median']:.3f} ({v['mad']:.3f})" for k, v in metrics.items()
                      if k in ("elapsed_ns", "p99_upper_us", "p999_upper_us", "peak_rss_kib", "cpu_ns") and v["count"]]
            print(name, phase, *fields)


if __name__ == "__main__":
    main()
