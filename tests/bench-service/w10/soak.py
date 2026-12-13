#!/usr/bin/env python3
"""Controlled W10 24-hour plan, live gauges and offline evidence audit."""

import argparse
from collections import Counter, defaultdict
import hashlib
import json
import math
import re
from pathlib import Path
import statistics
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from matrix import capture_pair, digest, fields, get, read, write  # noqa: E402
from mixed_contract import RATE, STREAM_BLOCKS, case  # noqa: E402
from stream_contract import BLOCK_BYTES  # noqa: E402

PROFILE = Path(__file__).with_name("profile.json")
NS = 1_000_000_000
DOMAINS = ("service", "generator", "downstream")
CONTROL_KEYS = ("cpus", "quota_us", "period_us", "memory_bytes", "swap_bytes", "pids_max")
# Qualification and the live driver enforce the same evidence limits.
MAX_SOCKET_COUNT = 64
MAX_WIRE_READ = 16 * 1024**3
MAX_WIRE_SENT = 4 * 1024**3
MAX_DISK = 512 * 1024**2
MAX_ROW_BYTES = 1024
OUTCOMES = {"correct", "rejected", "timeout", "failed", "cancelled", "incomplete", "incorrect", "late"}


def read_ndjson(path):
    with Path(path).open(encoding="utf-8") as stream:
        while line := stream.readline(65_537):
            if len(line) > 65_536:
                raise ValueError("unbounded evidence record")
            yield json.loads(line)


def resource_capture(domains):
    def pair(left, right):
        return capture_pair(domains[left]["cgroup"], domains[right]["cgroup"],
                            domains[left]["pid"], domains[right]["pid"])
    common = pair("service", "generator")
    other = pair("service", "downstream")
    pair("generator", "downstream")
    # All three domain CPU sets must be physically disjoint. Pair captures
    # also check finite quota/memory, zero swap and root process membership.
    roots = {}
    for name, value in domains.items():
        stat = Path(f"/proc/{value['pid']}/stat").read_text()
        # Linux proc stat field 22, after the parenthesized command.
        roots[name] = int(stat.rsplit(")", 1)[1].split()[19])
    return dict(roots=roots, boot_id=common["boot_id"], topology=common["topology"] | other["topology"],
                service=common["service"], generator=common["generator"], downstream=other["generator"],
                inodes={name: (common if name != "downstream" else other)[
                    f"{name if name != 'downstream' else 'generator'}_inode"] for name in DOMAINS})


def read_process_budget(path):
    group = Path(path)
    # pids.current counts kernel tasks (threads included), not /proc PIDs.
    configured = get(group, "pids.max")
    if not configured.isascii() or not configured.isdecimal() or int(configured) <= 0:
        raise ValueError("W10 needs an explicit positive, finite cgroup pids.max in every domain")
    pids_max = int(configured)
    kernel_tasks = int(get(group, "pids.current"))
    if not 0 < kernel_tasks <= pids_max:
        raise ValueError("W10 cgroup task count must be observed within its limit")
    failures = fields(group, "pids.events")["max"]
    if failures < 0:
        raise ValueError("W10 lacked a valid pids.events:max counter")
    return dict(pids_max=pids_max, kernel_tasks=kernel_tasks, pids_events_max=failures)


def capture_soak_resources(domains):
    snapshot = resource_capture(domains)
    for name, domain in domains.items():
        path = Path(domain["cgroup"]).resolve(strict=True)
        inode = path.stat().st_ino
        if inode != snapshot["inodes"][name]:
            raise ValueError(f"W10 {name} domain changed before task accounting")
        snapshot[name].update(read_process_budget(path))
        if path.stat().st_ino != inode:
            raise ValueError(f"W10 {name} domain changed during task accounting")
    return snapshot


def plan(args):
    if not args.authorize_controlled_24h:
        raise ValueError("explicit authorization for a dedicated 24-hour fixture is required")
    profile = read(PROFILE)
    artifacts = {}
    for item in args.artifact:
        name, path = item.split("=", 1)
        if name in artifacts:
            raise ValueError("duplicate artifact")
        artifacts[name] = digest(path)
    if not {"neura", "java", "image", "generator", "downstream", "workload"} <= artifacts.keys():
        raise ValueError("pin both engine builds, NVR, calibrated generator, downstream, oracle")
    settings = read(args.settings)
    keys = ("launch", "hardware", "pacing", "queue", "isolation", "cold_probe", "shutdown")
    if not all(isinstance(settings.get(k), str) and settings[k].strip() for k in keys):
        raise ValueError("incomplete W10 deployment and capture settings")
    domains = {name: dict(cgroup=getattr(args, f"{name}_cgroup"), pid=getattr(args, f"{name}_pid"))
               for name in DOMAINS}
    snapshot = capture_soak_resources(domains)
    write(args.output, dict(profile=profile, profile_sha256=digest(PROFILE), artifacts=artifacts,
                            settings=settings, engine=args.engine, domains=domains, baseline=snapshot))


def capture_descriptors(path):
    group = Path(path).resolve()
    pids = {int(pid) for file in set([group / "cgroup.procs", *group.glob("**/cgroup.procs")])
            for pid in file.read_text().splitlines()}
    if not pids:
        raise ValueError("empty cgroup descriptor evidence")
    return len(pids), sum(1 for pid in pids for _ in Path(f"/proc/{pid}/fd").iterdir())


def gauge(args):
    config = read(args.plan)
    if args.queue_source != config["settings"]["queue"] or args.queue_depth < 0:
        raise ValueError("provide a measured queue gauge from the predeclared source")
    snapshot = capture_soak_resources(config["domains"])
    observed = dict(due_second=args.due_second, monotonic_ns=time.monotonic_ns(),
                    ready=args.ready, boot_id=snapshot["boot_id"], inodes=snapshot["inodes"], roots=snapshot["roots"],
                    queue_source=args.queue_source, queue_depth=args.queue_depth, domains={})
    for name, domain in config["domains"].items():
        stats = snapshot[name]
        processes, fds = capture_descriptors(domain["cgroup"])
        observed["domains"][name] = dict(processes=processes, fds=fds, memory_bytes=stats["memory_current"],
                                        memory_peak=stats["memory_peak"], cpu_usec=stats["cpu"]["usage_usec"],
                                        cpu_throttled_usec=stats["cpu"]["throttled_usec"],
                                        oom=stats["memory_events"]["oom"], oom_kill=stats["memory_events"]["oom_kill"],
                                        kernel_tasks=stats["kernel_tasks"], pids_events_max=stats["pids_events_max"],
                                        settings={k: stats[k] for k in CONTROL_KEYS})
    write(args.output, observed)


def nanoseconds(record, key):
    value = record[key]
    if type(value) is not int or value < 0:
        raise ValueError(f"{key}: expected nonnegative integer")
    return value


def percentile(values, fraction):
    return sorted(values)[math.ceil(len(values) * fraction) - 1] / 1e6 if values else None


def audit_arrivals(profile, origin, arrivals):
    rate, duration = profile["rate_per_second"], profile["duration_seconds"]
    if rate != RATE:
        raise ValueError("rate does not match the frozen W10 case sequence")
    total = rate * duration
    rows, seen = {}, 0
    info_identities = set()
    phases = defaultdict(list)
    faults = 0
    for index, event in enumerate(arrivals):
        seen += 1
        due = origin + index * NS // rate
        expected = case(index)
        if (index >= total or event["slot"] != index or event["due_ns"] != due
                or event["case"] != expected.kind):
            raise ValueError("missing, extra or reordered W10 arrival")
        outcome = event["outcome"]
        if outcome not in OUTCOMES:
            raise ValueError("unknown terminal outcome")
        end = nanoseconds(event, "terminal_ns")
        start = event.get("dispatch_ns")
        if end < due or start is not None and (type(start) is not int or not due <= start <= end):
            raise ValueError("invalid arrival timing")
        if start is None and outcome not in ("incomplete", "cancelled"):
            raise ValueError("missing dispatch timestamp")
        if outcome == "rejected" and event.get("status") not in (429, 503):
            raise ValueError("rejection must come from the service")
        elapsed = end - due
        if outcome == "correct":
            expected_bytes = STREAM_BLOCKS * BLOCK_BYTES if expected.kind.startswith("stream") else None
            if (event.get("status") != expected.status or event.get("oracle_passed") is not True
                    or (expected_bytes is not None and event.get("verified_payload_bytes") != expected_bytes)):
                outcome = "incorrect"
            elif elapsed >= profile["request_deadline_ms"] * 1_000_000:
                outcome = "late"
            if expected.kind == "info":
                identity = event.get("response_id")
                if not isinstance(identity, str) or not identity or identity in info_identities:
                    outcome = "incorrect"
                else:
                    info_identities.add(identity)
        # Missing terminal completions are charged at least the deadline.
        if outcome in ("incomplete", "timeout"):
            elapsed = max(elapsed, profile["request_deadline_ms"] * 1_000_000)
        entry = rows.setdefault(expected.kind, dict(outcomes=Counter(), delays=[], dispatch=[]))
        entry["outcomes"][outcome] += 1
        entry["delays"].append(elapsed)
        entry["dispatch"].append(start - due if start is not None else elapsed)
        phases[index // (rate * profile["report_window_seconds"])].append((elapsed, outcome))
        if expected.kind == "fanout_fault" and outcome == "correct":
            faults += 1
    if seen != total:
        raise ValueError("W10 measurement lacks complete slot coverage")
    classes = {}
    failures = []
    for key, item in rows.items():
        delays = item["delays"]
        counts = item["outcomes"]
        classes[key] = dict(offered=len(delays), outcomes=dict(counts), p99_ms=percentile(delays, .99),
                            dispatch_p99_ms=percentile(item["dispatch"], .99))
        if counts["incorrect"] or (len(delays) - counts["correct"]) / len(delays) >= profile["failure_fraction_exclusive"]:
            failures.append(f"{key} correctness or failure gate exceeded")
        if classes[key]["p99_ms"] > profile["p99_ms"] or classes[key]["dispatch_p99_ms"] > .2:
            failures.append(f"{key} latency or generator dispatch gate exceeded")
    windows = []
    for index, items in phases.items():
        good = sum(outcome == "correct" for _, outcome in items)
        p99 = percentile([elapsed for elapsed, _ in items], .99)
        failed = (len(items) - good) / len(items)
        windows.append(dict(index=index, offered=len(items), correct=good, p99_ms=p99, failure_fraction=failed))
        if p99 > profile["p99_ms"] or failed >= profile["failure_fraction_exclusive"]:
            failures.append(f"window {index} exceeds latency or failure gate")
    return classes, windows, faults, failures


def audit_gauges(plan, origin, gauges):
    profile, baseline = plan["profile"], plan["baseline"]
    duration, step = profile["duration_seconds"], profile["gauge_every_seconds"]
    metrics = {name: defaultdict(list) for name in DOMAINS}
    previous = {}
    failures = []
    expected_count = duration // step + 1
    seen = 0
    for index, row in enumerate(gauges):
        seen += 1
        second = index * step
        moment = nanoseconds(row, "monotonic_ns")
        if (index >= expected_count or row["due_second"] != second
                or abs(moment - origin - second * NS) > profile["gauge_jitter_seconds"] * NS
                or index and moment <= last_moment):
            raise ValueError("gauge missed its scheduled timestamp")
        last_moment = moment
        if (row["boot_id"] != baseline["boot_id"] or row["inodes"] != baseline["inodes"]
                or row.get("roots") != baseline["roots"]):
            failures.append(f"gauge {second}: resource domain or root generation changed")
        if (row["ready"] is not True or row.get("queue_source") != plan["settings"]["queue"]
                or nanoseconds(row, "queue_depth") > profile["max_queue_depth"]):
            failures.append(f"gauge {second}: readiness or queue limit failed")
        for name in DOMAINS:
            state = row["domains"][name]
            if state["settings"] != {key: baseline[name][key] for key in CONTROL_KEYS}:
                failures.append(f"gauge {second}: {name} controls changed")
            for key in ("memory_bytes", "memory_peak", "cpu_usec", "cpu_throttled_usec",
                        "fds", "processes", "oom", "oom_kill", "kernel_tasks", "pids_events_max"):
                current = nanoseconds(state, key)
                metrics[name][key].append(current)
                if key in ("memory_peak", "cpu_usec", "cpu_throttled_usec", "oom", "oom_kill"):
                    if index and current < previous[name][key]:
                        failures.append(f"gauge {second}: {name} {key} counter reset")
            if state["processes"] < 1 or state["memory_peak"] > baseline[name]["memory_bytes"]:
                failures.append(f"gauge {second}: {name} process or memory bound failed")
            if not 0 < state["kernel_tasks"] <= baseline[name]["pids_max"]:
                failures.append(f"gauge {second}: {name} task limit failed")
            if state["pids_events_max"] != baseline[name]["pids_events_max"]:
                failures.append(f"gauge {second}: {name} PID limit hit or counter reset")
            if state["oom"] != baseline[name]["memory_events"]["oom"] or (
                    state["oom_kill"] != baseline[name]["memory_events"]["oom_kill"]):
                failures.append(f"gauge {second}: {name} reported OOM")
            previous[name] = state
    if seen != expected_count:
        raise ValueError("W10 periodic gauges incomplete")
    horizon = profile["tail_reference_seconds"] // step
    if horizon <= 0 or expected_count <= 3 * horizon:
        raise ValueError("insufficient gauges for predeclared retention analysis")
    summary = {}
    for name, series in metrics.items():
        output = dict(memory_peak=max(series["memory_peak"]), cpu_usec=series["cpu_usec"][-1] - series["cpu_usec"][0],
                      cpu_throttled_usec=series["cpu_throttled_usec"][-1] - series["cpu_throttled_usec"][0],
                      max_fds=max(series["fds"]), max_processes=max(series["processes"]),
                      max_kernel_tasks=max(series["kernel_tasks"]))
        for field, gate in (("memory_bytes", "max_retained_memory_increase_bytes"),
                            ("fds", "max_retained_fd_increase"), ("processes", "max_retained_process_increase")):
            values = series[field]
            delta = statistics.median(values[-horizon:]) - statistics.median(values[horizon:2 * horizon])
            output[f"{field}_retained_delta"] = delta
            if delta > profile[gate]:
                failures.append(f"{name} {field} retention exceeds gate")
        summary[name] = output
    return summary, failures


def audit_lifecycle(plan, run, lifecycle):
    profile = plan["profile"]
    launch, ready, first, begin, end, drain = (
        nanoseconds(run, name) for name in
        ("cold_launch_ns", "ready_ns", "first_correct_ns", "measurement_start_ns", "measurement_end_ns", "drain_end_ns"))
    if not launch <= ready <= first <= begin < end <= drain or end - begin != profile["duration_seconds"] * NS:
        raise ValueError("invalid cold, readiness, warm or drain boundaries")
    if begin - first < profile["warmup_seconds"] * NS or run.get("ready_and_first_oracles_passed") is not True:
        raise ValueError("cold probes or predeclared warmup missing")
    if drain - end > profile["request_deadline_ms"] * 1_000_000 + 100_000_000:
        raise ValueError("unbounded terminal drain")
    if (not isinstance(run.get("generator_calibrated_rps"), (int, float))
            or not math.isfinite(run["generator_calibrated_rps"])
            or run["generator_calibrated_rps"] < profile["rate_per_second"] * profile["min_generator_headroom_ratio"]):
        raise ValueError("independent generator headroom unverified")
    summary = Counter()
    failures = []
    previous = 0
    first_start = None
    for event in lifecycle:
        ts = nanoseconds(event, "monotonic_ns")
        role, kind = event["domain"], event["event"]
        if role not in DOMAINS or ts < previous:
            raise ValueError("invalid lifecycle chronology")
        previous = ts
        if kind == "start" and first_start is None:
            first_start = ts
        if event.get("pid") != plan["domains"][role]["pid"] or kind not in ("start", "stop"):
            failures.append(f"{role}: unexpected PID, restart or lifecycle event")
        if (kind == "start" and ts > begin) or (
                kind == "stop" and (ts < drain or event.get("exit_status") != 0)):
            failures.append(f"{role}: interrupted or abnormal lifecycle")
        summary[(role, kind)] += 1
    if any(summary[(role, kind)] != 1 for role in DOMAINS for kind in ("start", "stop")):
        failures.append("lifecycle journal incomplete or repeated service generation")
    return dict(ready_ms=(ready - launch) / 1e6, first_correct_ms=(first - launch) / 1e6,
                drain_ms=(drain - end) / 1e6, observed_events=sum(summary.values()),
                first_domain_start_ns=first_start, last_domain_event_ns=previous), failures


def audit(plan, run, arrivals, gauges, lifecycle):
    profile = plan["profile"]
    base = plan["baseline"]
    if (run["engine"] != plan["engine"] or run["profile_sha256"] != plan["profile_sha256"]
            or run["artifacts"] != plan["artifacts"] or run["boot_id"] != base["boot_id"]):
        raise ValueError("run identity does not match frozen plan")
    origin = nanoseconds(run, "measurement_start_ns")
    cold, lifecycle_failures = audit_lifecycle(plan, run, lifecycle)
    classes, windows, faults, arrival_failures = audit_arrivals(profile, origin, arrivals)
    metrics, gauge_failures = audit_gauges(plan, origin, gauges)
    failures = lifecycle_failures + arrival_failures + gauge_failures
    if faults != math.ceil(profile["duration_seconds"] / 3600):
        failures.append("missing expected downstream fault responses")
    return dict(engine=plan["engine"], profile=profile["profile"], cold=cold,
                classes=classes, windows=windows, resources=metrics, verified_faults=faults,
                complete_duration_seconds=profile["duration_seconds"], failures=failures,
                qualifies=not failures and profile["duration_seconds"] == 86400,
                notice="Limited W10 HTTP-mix operational soak only, not production qualification or a benchmark ratio.")


def read_receipt(path):
    with Path(path).open("rb") as stream:
        entry = stream.read(65537)
    if len(entry) > 65536:
        raise ValueError("unbounded W10 driver receipt")
    value = json.loads(entry)
    if not isinstance(value, dict):
        raise ValueError("W10 driver receipt must be an object")
    return value


def audit_journal(plan, run, plan_hash, started, completed, arrivals, gauges, lifecycle):
    """Bind result rows to the single-owner sustained driver, not its smoke mode."""
    profile = plan["profile"]
    slots = profile["duration_seconds"] * profile["rate_per_second"]
    origin = nanoseconds(run, "measurement_start_ns")
    if any(marker.get("mode") != "sustained" or marker.get("plan_sha256") != plan_hash
           for marker in (started, completed)):
        raise ValueError("W10 requires sustained driver receipts for this exact plan")
    epoch = started.get("epoch")
    if not isinstance(epoch, str) or not re.fullmatch(r"[a-f0-9]{32}", epoch) or completed.get("epoch") != epoch:
        raise ValueError("W10 start and completion are not from the same driver epoch")
    if (nanoseconds(started, "measurement_start_ns") != origin or
            nanoseconds(started, "scheduled") != slots or nanoseconds(started, "rate") != profile["rate_per_second"] or
            not 1 <= nanoseconds(started, "port") <= 65535 or nanoseconds(completed, "rows") != slots):
        raise ValueError("W10 driver start, count or rate differs from the frozen run")
    for key in ("measurement_start_ns", "measurement_end_ns", "drain_end_ns"):
        if nanoseconds(completed, key) != nanoseconds(run, key):
            raise ValueError(f"W10 run chronology differs from durable completion: {key}")
    for key, cap in (("raw_bytes", MAX_DISK), ("wire_read_bytes", MAX_WIRE_READ),
                     ("max_wire_write_bytes_reserved", MAX_WIRE_SENT), ("max_live_sockets", MAX_SOCKET_COUNT)):
        if nanoseconds(completed, key) > cap:
            raise ValueError(f"W10 driver evidence exceeds reserved limit: {key}")

    sha = hashlib.sha256()
    counts = Counter()
    size = 0
    last_terminal = 0

    def witnessed():
        nonlocal size, last_terminal
        with Path(arrivals).open("rb") as stream:
            while line := stream.readline(MAX_ROW_BYTES + 1):
                size += len(line)
                if len(line) > MAX_ROW_BYTES or size > MAX_DISK or not line.endswith(b"\n"):
                    raise ValueError("unbounded or incomplete W10 raw journal")
                sha.update(line)
                row = json.loads(line)
                counts[row["outcome"]] += 1
                last_terminal = max(last_terminal, nanoseconds(row, "terminal_ns"))
                yield row

    report = audit(plan, run, witnessed(), gauges, lifecycle)
    if max(run["measurement_end_ns"], last_terminal) != run["drain_end_ns"]:
        raise ValueError("W10 durable drain disagrees with the raw terminal time")
    final_counts = completed.get("outcomes")
    if (sha.hexdigest() != completed.get("raw_sha256") or size != completed["raw_bytes"] or
            not isinstance(final_counts, dict) or
            any(type(n) is not int or n <= 0 for n in final_counts.values()) or
            dict(counts) != final_counts):
        raise ValueError("W10 raw journal does not match the durable driver completion")
    report["driver"] = dict(epoch=epoch, raw_sha256=sha.hexdigest(), raw_bytes=size)
    return report


def paired(neura_plan, neura_report, java_plan, java_report):
    plans = {"neura": neura_plan, "java": java_plan}
    reports = {"neura": neura_report, "java": java_report}
    for engine in plans:
        current, report = plans[engine], reports[engine]
        if current["engine"] != engine or report["engine"] != engine or not report["qualifies"]:
            raise ValueError("both completed eligible soak reports are required")
    match = ("profile_sha256", "artifacts")
    if any(neura_plan[field] != java_plan[field] for field in match):
        raise ValueError("soak profile or artifacts differ")
    for key in ("hardware", "pacing", "queue", "cold_probe", "shutdown"):
        if neura_plan["settings"][key] != java_plan["settings"][key]:
            raise ValueError(f"required paired setting differs: {key}")
    a, b = neura_plan["baseline"], java_plan["baseline"]
    for key in ("boot_id", "topology"):
        if a[key] != b[key]:
            raise ValueError(f"resource evidence differs: {key}")
    for name in DOMAINS:
        if any(a[name][key] != b[name][key] for key in CONTROL_KEYS):
            raise ValueError(f"paired {name} budgets differ")
    if neura_report["driver"]["epoch"] == java_report["driver"]["epoch"]:
        raise ValueError("paired W10 driver epochs must be independent")
    previous, following = sorted((neura_report["cold"], java_report["cold"]),
                                 key=lambda epoch: epoch["first_domain_start_ns"])
    if previous["last_domain_event_ns"] >= following["first_domain_start_ns"]:
        raise ValueError("paired W10 service lifetimes overlap")
    def roots(plan):
        return {(plan["domains"][name]["pid"], plan["baseline"]["roots"][name]) for name in DOMAINS}
    if roots(neura_plan) & roots(java_plan):
        raise ValueError("paired W10 runs reused a live process generation")
    return dict(engine_reports=reports, notice="Matched fixed-offer W10 operational soak; no throughput ratio.",
                lifecycle_policies={name: plan["settings"]["isolation"] for name, plan in plans.items()})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    p = commands.add_parser("plan")
    p.add_argument("--authorize-controlled-24h", action="store_true")
    p.add_argument("--engine", choices=("neura", "java"), required=True)
    p.add_argument("--settings", required=True)
    p.add_argument("--artifact", action="append", required=True)
    p.add_argument("--output", required=True)
    for item in DOMAINS:
        p.add_argument(f"--{item}-cgroup", required=True)
        p.add_argument(f"--{item}-pid", required=True, type=int)
    p = commands.add_parser("gauge")
    p.add_argument("--plan", required=True)
    p.add_argument("--due-second", required=True, type=int)
    p.add_argument("--queue-depth", required=True, type=int)
    p.add_argument("--queue-source", required=True)
    p.add_argument("--ready", action=argparse.BooleanOptionalAction, required=True)
    p.add_argument("--output", required=True)
    p = commands.add_parser("pair")
    for item in ("neura-plan", "neura-report", "java-plan", "java-report", "output"):
        p.add_argument(f"--{item}", required=True)
    p = commands.add_parser("audit")
    for item in ("plan", "run", "started", "completed", "arrivals", "gauges", "lifecycle", "output"):
        p.add_argument(f"--{item}", required=True)
    args = parser.parse_args()
    try:
        if args.command == "plan":
            plan(args)
        elif args.command == "gauge":
            gauge(args)
        elif args.command == "pair":
            values = {}
            for engine in ("neura", "java"):
                filename = getattr(args, f"{engine}_plan")
                report = read(getattr(args, f"{engine}_report"))
                if report["evidence_sha256"]["plan"] != digest(filename):
                    raise ValueError("paired report provenance does not match its plan")
                values[engine] = read(filename), report
            write(args.output, paired(*values["neura"], *values["java"]))
        else:
            frozen = read(args.plan)
            if frozen["profile"] != read(PROFILE) or frozen["profile_sha256"] != digest(PROFILE):
                raise ValueError("unsupported soak profile or 24-hour duration")
            plan_hash = digest(args.plan)
            report = audit_journal(frozen, read(args.run), plan_hash, read_receipt(args.started),
                                   read_receipt(args.completed), args.arrivals,
                                   read_ndjson(args.gauges), read_ndjson(args.lifecycle))
            report["evidence_sha256"] = {key: digest(getattr(args, key))
                                          for key in ("run", "started", "completed", "gauges", "lifecycle")}
            report["evidence_sha256"].update(plan=plan_hash, arrivals=report["driver"]["raw_sha256"])
            write(args.output, report)
            return int(not report["qualifies"])
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"W10 evidence unavailable: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
