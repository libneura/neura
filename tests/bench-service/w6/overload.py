#!/usr/bin/env python3
"""Plan and evaluate matched W6 runs; only tiny diagnostic traffic can be emitted."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import math
from pathlib import Path
from types import SimpleNamespace
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from matrix import assess, budget, digest, read, reduce, value, write  # noqa: E402
from w1 import SECOND, lane, summarize  # noqa: E402

PROFILE = Path(__file__).with_name("profile.json")
PHASES = ("stable", "overload", "recovery")
OUTCOMES = {"ok", "late", "incorrect", "rejected", "timeout", "failed", "incomplete"}


def freeze(profile, baseline, baseline_samples):
    if baseline["profile"].get("workload", "w1") != "w1":
        raise ValueError("W6 needs a qualified W1 baseline")
    w1 = reduce(baseline, baseline_samples)
    capacities = w1["bracketed_min_goodput"]
    if w1["w1_ratio"] is None or set(capacities) != {"neura", "java"}:
        raise ValueError("W6 needs bracketed eligible capacity for both engines")
    snapshot = baseline_samples[0]["before"]
    elements = {}
    for engine, capacity in capacities.items():
        normal = math.floor(capacity * profile["normal_fraction_of_w1_capacity"])
        high = math.ceil(capacity * profile["overload_factor_of_w1_capacity"])
        load = (normal, high, normal)
        if not 1 <= normal < high <= profile["max_rate"]:
            raise ValueError("offered rates outside the frozen bounds")
        slots = [dict(id=f"{engine}-{phase}", engine=engine, repetition=1, phase=phase,
                      rate=rate, seconds=profile["phases_seconds"][phase]) for phase, rate in zip(PHASES, load)]
        if sum(s["seconds"] * s["rate"] for s in slots) > profile["max_attempts_per_engine"]:
            raise ValueError("planned attempts exceed the cap; freeze a new profile")
        elements[engine] = dict(w1_capacity=capacity, slots=slots)
    return dict(profile=profile, artifacts=baseline["artifacts"], baseline_domain=snapshot,
                connections=baseline["profile"].get("connections", 64),
                engines=elements, warmup_seconds=baseline["profile"]["warmup_seconds"],
                max_generator_dispatch_p99_ms=baseline["profile"]["max_generator_dispatch_p99_ms"],
                min_headroom_ratio=baseline["profile"]["min_headroom_ratio"])


def gate_recovery(sample, slot, profile):
    windows = sample.get("one_second_arrival_bins")
    if not isinstance(windows, list) or len(windows) != slot["seconds"]:
        raise ValueError("recovery requires one ordered bin for every second")
    totals = {key: 0 for key in OUTCOMES}
    healthy = 0
    for index, window in enumerate(windows):
        if window["second"] != index:
            raise ValueError("missing or reordered recovery second")
        counts = window["outcomes"]
        if set(counts) != OUTCOMES or any(type(n) is not int or n < 0 for n in counts.values()):
            raise ValueError("invalid recovery outcomes")
        if sum(counts.values()) != slot["rate"] or value(window, "latency_sample_count") != slot["rate"]:
            raise ValueError("recovery second does not account for all scheduled arrivals")
        for key, n in counts.items():
            totals[key] += n
        ok = ((slot["rate"] - counts["ok"]) / slot["rate"]
              < profile["stable_and_recovery_max_failure_fraction_exclusive"]
              and value(window, "p99_ms") <= profile["stable_and_recovery_p99_ms"])
        healthy = healthy + 1 if ok else 0
    if totals != sample["outcomes"]:
        raise ValueError("recovery bins do not reconcile with the complete phase")
    return len(windows) - healthy if healthy >= profile["recovery_consecutive_healthy_seconds"] else None


def evaluate(plan, engine, samples):
    profile = plan["profile"]
    target = plan["engines"][engine]
    slots = target["slots"]
    snapshot = plan["baseline_domain"]
    expected_budget = (snapshot["boot_id"], snapshot["topology"], budget(snapshot))
    if len(samples) != len(slots):
        raise ValueError("stable, overload and recovery evidence all required in order")
    results = []
    previous_end = None
    session_identity = None
    for slot, sample in zip(slots, samples):
        phase = slot["phase"]
        if sample.get("phase") != phase:
            raise ValueError("phase order mismatch")
        measured = sample["before"]
        identity = tuple(measured[name] for name in (
            "service_inode", "generator_inode", "service_path", "generator_path"))
        if session_identity is None:
            session_identity = identity
        if identity != session_identity:
            raise ValueError("service and generator cgroups must survive all three phases")
        if previous_end is not None:
            gap = (measured["monotonic_ns"] - previous_end) / 1e6
            if not 0 <= gap <= profile["max_phase_transition_gap_ms"]:
                raise ValueError("phase transition is not continuous")
        previous_end = sample["after"]["monotonic_ns"]
        # These counts are attributed to an arrival interval; some terminal
        # responses from one interval may be observed during the next.
        if value(sample, "elapsed_with_drain_seconds") != slot["seconds"]:
            raise ValueError("W6 denominators must be fixed offered-arrival intervals")
        overloaded = phase == "overload"
        recovering = phase == "recovery"
        gates = dict(measurement_seconds=slot["seconds"], warmup_seconds=plan["warmup_seconds"],
                     max_generator_dispatch_p99_ms=plan["max_generator_dispatch_p99_ms"],
                     min_headroom_ratio=plan["min_headroom_ratio"],
                     p99_ms=(profile["overload_max_p99_ms"] if overloaded or recovering
                             else profile["stable_and_recovery_p99_ms"]),
                     max_failure_fraction_exclusive=(2 if overloaded or recovering else
                                                     profile["stable_and_recovery_max_failure_fraction_exclusive"]))
        result = assess(dict(profile=gates, artifacts=plan["artifacts"]), slot, sample, expected_budget)
        flags = result["failures"]
        if sample.get("server_restarts") != 0:
            flags.append("service lifecycle interrupted or unobserved")
        counts = sample["outcomes"]
        count = slot["rate"] * slot["seconds"]
        result.update(phase=phase, outcomes=counts, offered=count,
                      offered_per_second=slot["rate"], p99_ms=sample["p99_ms"])
        if counts["incorrect"]:
            flags.append("incorrect response under load")
        if overloaded:
            if counts["rejected"] == 0 or value(sample, "rejection_p99_ms") > profile["overload_max_rejection_p99_ms"]:
                flags.append("no evidence of prompt explicit overload rejection")
            uncontrollable = sum(counts[key] for key in ("late", "incorrect", "timeout", "failed", "incomplete"))
            if uncontrollable / count >= profile["overload_max_uncontrolled_fraction_exclusive"]:
                flags.append("excess uncontrolled losses")
            if result["goodput"] < target["w1_capacity"] * profile["overload_min_success_fraction_of_w1_capacity"]:
                flags.append("goodput collapses under overload")
        elif phase == "recovery":
            start = gate_recovery(sample, slot, profile)
            result["first_healthy_run_at_second"] = start
            if start is None or start > profile["max_seconds_to_start_recovery"]:
                flags.append("no timely consecutive healthy recovery")
        results.append(result)
    return dict(engine=engine, results=results,
                qualifies=not any(row["failures"] for row in results),
                notice="W6 overload qualification only; not a throughput ratio or NPI.")


def smoke(port):
    phases = {}
    for phase, rate in zip(PHASES, (10, 20, 10)):
        args = SimpleNamespace(port=port, count=8, connections=2, rate=rate,
                               deadline_ms=1000, workload="w1")
        with ThreadPoolExecutor(max_workers=args.connections) as workers:
            origin = time.monotonic_ns() + SECOND // 20
            jobs = [workers.submit(lane, args, origin, lane_id) for lane_id in range(args.connections)]
            rows = sorted((row for job in jobs for row in job.result()), key=lambda row: row["n"])
        phases[phase] = dict(summary=summarize(rows, args.count, rate, args.deadline_ms), samples=rows)
    return dict(phases=phases, qualifies=False, notice="Smoke only: 24 arrivals; no overload claim.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    command = parser.add_subparsers(dest="command", required=True)
    p = command.add_parser("plan")
    p.add_argument("--w1-manifest", required=True)
    p.add_argument("--w1-samples", required=True)
    p.add_argument("--output", required=True)
    p = command.add_parser("evaluate")
    p.add_argument("--plan", required=True)
    p.add_argument("--engine", choices=("neura", "java"), required=True)
    p.add_argument("--samples", required=True)
    p.add_argument("--output", required=True)
    p = command.add_parser("smoke")
    p.add_argument("--port", type=int, metavar="1–65535", required=True)
    p.add_argument("--output", required=True)
    args = parser.parse_args()
    try:
        if args.command == "plan":
            plan = freeze(read(PROFILE), read(args.w1_manifest), read(args.w1_samples))
            plan.update(w1_manifest_sha256=digest(args.w1_manifest), w1_samples_sha256=digest(args.w1_samples),
                        w6_driver_sha256=digest(Path(__file__).with_name("run.py")))
            write(args.output, plan)
        elif args.command == "evaluate":
            report = evaluate(read(args.plan), args.engine, read(args.samples))
            write(args.output, report)
            return int(not report["qualifies"])
        else:
            if not 1 <= args.port <= 65535:
                raise ValueError("port must be in 1–65535")
            report = smoke(args.port)
            write(args.output, report)
            return int(any(row["summary"]["failure_fraction"] for row in report["phases"].values()))
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"W6 unavailable: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
