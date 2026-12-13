#!/usr/bin/env python3
"""Plan, capture and reduce a versioned sustained loopback matrix."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import sys
import time

PROFILE = Path(__file__).with_name("w1-profile.json")


def write(path, value):
    with Path(path).open("x", encoding="utf-8") as output:
        json.dump(value, output, indent=2, allow_nan=False)
        output.write("\n")


def read(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def parse_cpus(text):
    cpus = set()
    for part in text.strip().split(","):
        parts = part.split("-")
        if len(parts) > 2 or not all(p.isdecimal() for p in parts):
            raise ValueError(f"invalid CPU list: {text}")
        lo, hi = int(parts[0]), int(parts[-1])
        if lo > hi or hi > 2**16:
            raise ValueError(f"invalid CPU range: {part}")
        cpus.update(range(lo, hi + 1))
    return cpus


def group_paths(service, generator):
    # mountinfo field 5 is the mount point; cgroup2 is the filesystem type.
    mounts = []
    for line in Path("/proc/self/mountinfo").read_text().splitlines():
        before, after = line.split(" - ", 1)
        if after.split()[0] == "cgroup2":
            mounts.append(Path(before.split()[4].replace("\\040", " ")).resolve())
    groups = [Path(path).resolve(strict=True) for path in (service, generator)] if mounts else []
    if not groups or not all(any(mount in group.parents for mount in mounts) for group in groups):
        raise ValueError("two child cgroup v2 directories are required; no qualifying domain is visible")
    a, b = groups
    if a == b or a in b.parents or b in a.parents:
        raise ValueError("service and generator cgroups cannot overlap")
    return a, b


def get(path, name):
    return (path / name).read_text().strip()


def fields(path, name):
    return {key: int(value) for key, value in (line.split() for line in get(path, name).splitlines())}


def group(path):
    cpu = sorted(parse_cpus(get(path, "cpuset.cpus.effective")))
    quota, period = get(path, "cpu.max").split()
    # Require explicit controls on both cgroups, not a guessed inherited limit.
    memory = get(path, "memory.max")
    swap = get(path, "memory.swap.max")
    if memory == "max" or quota == "max" or swap != "0":
        raise ValueError(f"{path}: finite cpu.max, memory.max and zero memory.swap.max required")
    return dict(cpus=cpu, quota_us=int(quota), period_us=int(period), memory_bytes=int(memory),
                swap_bytes=int(swap), cpu=fields(path, "cpu.stat"), memory_events=fields(path, "memory.events"),
                memory_current=int(get(path, "memory.current")), memory_peak=int(get(path, "memory.peak")),
                processes=int(get(path, "pids.current")))


def topology(cpus):
    groups = {}
    for cpu in cpus:
        siblings = get(Path(f"/sys/devices/system/cpu/cpu{cpu}/topology"), "thread_siblings_list")
        groups[str(cpu)] = sorted(parse_cpus(siblings))
    return groups


def capture_pair(service_cgroup, generator_cgroup, service_pid, generator_pid):
    service_path, generator_path = group_paths(service_cgroup, generator_cgroup)
    service, generator = group(service_path), group(generator_path)
    for path, pid in ((service_path, service_pid), (generator_path, generator_pid)):
        if str(pid) not in get(path, "cgroup.procs").splitlines():
            raise ValueError(f"PID {pid} is not in {path}")
    a, b = set(service["cpus"]), set(generator["cpus"])
    siblings = topology(a | b)
    service_cores = {tuple(siblings[str(cpu)]) for cpu in a}
    generator_cores = {tuple(siblings[str(cpu)]) for cpu in b}
    if service_cores & generator_cores:
        raise ValueError("generator and service share physical cores (possibly SMT siblings)")
    # Leave the controller outside both domains. Check the benchmark processes
    # actually exist at each boundary, not just that empty cgroups were created.
    if a & b or not service["processes"] or not generator["processes"]:
        raise ValueError("overlapping affinity or an empty service/generator cgroup")
    data = dict(monotonic_ns=time.monotonic_ns(), boot_id=get(Path("/proc/sys/kernel/random"), "boot_id"),
                uname=list(platform.uname()), topology=siblings, service=service, generator=generator,
                service_path=str(service_path), generator_path=str(generator_path),
                service_inode=service_path.stat().st_ino, generator_inode=generator_path.stat().st_ino)
    return data


def capture(args):
    write(args.output, capture_pair(args.service_cgroup, args.generator_cgroup,
                                    args.service_pid, args.generator_pid))


def digest(path):
    with Path(path).open("rb") as artifact:
        return hashlib.file_digest(artifact, "sha256").hexdigest()


def plan(args):
    profile = read(args.profile)
    rates = profile["rates"]
    if profile.get("workload", "w1") not in ("w1", "w2", "w3", "w4", "w7", "w8", "w9"):
        raise ValueError("unknown workload")
    if (profile["measurement_seconds"] < 900 or profile["repetitions"] < 3
            or len(rates) < 2 or sorted(set(rates)) != rates or rates[0] <= 0):
        raise ValueError("need at least 900 seconds, three repetitions and two ascending positive loads")
    if any(type(rate) is not int for rate in rates):
        raise ValueError("offered loads must be integral arrivals per second")
    if not 0 < value(profile, "max_failure_fraction_exclusive") < 1:
        raise ValueError("invalid failure threshold")
    for key in ("p99_ms", "request_deadline_ms", "max_generator_dispatch_p99_ms"):
        value(profile, key, minimum=0.001)
    value(profile, "min_headroom_ratio", minimum=1.01)
    for key in ("warmup_seconds", "measurement_seconds", "repetitions", "connections"):
        if type(profile[key]) is not int or profile[key] <= 0:
            raise ValueError(f"invalid {key}")
    artifacts = {}
    for spec in args.artifact:
        name, path = spec.split("=", 1)
        if name in artifacts:
            raise ValueError(f"duplicate artifact name: {name}")
        artifacts[name] = digest(path)
    if not {"neura", "java", "generator"} <= artifacts.keys():
        raise ValueError("pin neura, java and generator artifacts")
    settings = read(args.settings)
    if not all(isinstance(settings.get(key), str) and settings[key].strip() for key in
               ("neura_start", "java_start", "generator_start", "jdk", "java_framework",
                "neura_revision", "hardware", "isolation", "generator_method")):
        raise ValueError("missing pinned run settings (see runbook)")
    if profile.get("workload") in ("w2", "w7"):
        if not {"postgres", "seed", "image"} <= artifacts.keys():
            raise ValueError("PostgreSQL workloads must pin the PostgreSQL build, seed and Neura image")
        if not isinstance(settings.get("postgres"), str) or not settings["postgres"].strip():
            raise ValueError("PostgreSQL workloads must pin PostgreSQL settings, resource limits and connection policy")
    if profile.get("workload") == "w3":
        if not {"downstream", "image"} <= artifacts.keys():
            raise ValueError("W3 must pin the downstream fixture and Neura image")
        if not isinstance(settings.get("downstream"), str) or not settings["downstream"].strip():
            raise ValueError("W3 must pin downstream resources, service delays and connection limits")
    if profile.get("workload") == "w4":
        if not {"workload", "image"} <= artifacts.keys():
            raise ValueError("W4 must pin the workload generator/oracle and Neura image")
        if not isinstance(settings.get("crypto"), str) or not settings["crypto"].strip():
            raise ValueError("W4 must record cryptographic providers, ISA and VM configuration")
    if profile.get("workload") == "w8":
        if not {"workload", "image"} <= artifacts.keys():
            raise ValueError("W8 must pin the policy oracle and Neura image")
        if not isinstance(settings.get("auth"), str) or not settings["auth"].strip():
            raise ValueError("W8 must pin synthetic key policy and authentication providers")
        if profile.get("expected_decisions_per_ten") != {"allowed": 8, "unauthenticated": 1, "forbidden": 1}:
            raise ValueError("wrong W8 benchmark decision mix")
    if profile.get("workload") == "w9":
        if not {"workload", "image"} <= artifacts.keys():
            raise ValueError("W9 must pin the stream oracle and Neura image")
        if not isinstance(settings.get("stream"), str) or not settings["stream"].strip():
            raise ValueError("W9 must pin reader pacing, bounds, transport and buffering settings")
    slots = []
    for r in range(profile["repetitions"]):
        for i, rate in enumerate(rates):
            engines = ("neura", "java") if (r + i) % 2 == 0 else ("java", "neura")
            slots.extend(dict(id=f"{engine}-{rate}-{r + 1}", engine=engine, rate=rate,
                              repetition=r + 1) for engine in engines)
    write(args.output, dict(profile=profile, artifacts=artifacts, settings=settings, slots=slots))


def budget(snapshot):
    return tuple(tuple(snapshot[who][key] if key != "cpus" else tuple(snapshot[who][key])
                       for key in ("cpus", "quota_us", "period_us", "memory_bytes", "swap_bytes"))
                 for who in ("service", "generator"))


def value(mapping, key, minimum=0):
    item = mapping[key]
    if type(item) not in (int, float) or not math.isfinite(item) or item < minimum:
        raise ValueError(f"invalid measurement: {key}")
    return item


def assess(manifest, slot, sample, expected_budget):
    profile = manifest["profile"]
    a, b = sample["before"], sample["after"]
    db = sample.get("database") if profile.get("workload") in ("w2", "w7") else None
    expected = slot["rate"] * profile["measurement_seconds"]
    if any(sample[key] != slot[key] for key in ("id", "engine", "rate", "repetition")):
        raise ValueError("wrong matrix slot")
    if sample["artifacts"] != manifest["artifacts"]:
        raise ValueError("artifact identity mismatch")
    deps = sample.get("downstream") if profile.get("workload") == "w3" else None
    failures = []
    if profile.get("workload") == "w3":
        if not isinstance(deps, dict) or deps.get("eligible") is not True or (
                deps.get("settings") != manifest.get("settings", {}).get("downstream")):
            failures.append("downstream resource or headroom unverified")
        else:
            value(deps, "cpu_seconds")
            value(deps, "peak_memory_bytes", minimum=1)
            if (value(deps, "max_active_per_origin", minimum=1) > profile["max_active_per_origin"]
                    or value(deps, "max_queued_per_origin") > profile["max_queued_per_origin"]):
                failures.append("downstream admission bounds exceeded")
    if profile.get("workload") in ("w2", "w7"):
        # Normalized evidence from the independent DB domain; raw host
        # counters and the resource configuration must still be reviewed.
        if not isinstance(db, dict) or db.get("eligible") is not True or (
                db.get("settings") != manifest.get("settings", {}).get("postgres")):
            failures.append("database control or headroom unverified")
        else:
            value(db, "cpu_seconds")
            value(db, "peak_memory_bytes", minimum=1)
            if value(db, "max_client_connections", minimum=1) > profile["max_pool_connections"]:
                failures.append("database connection cap exceeded")
    if (a["boot_id"], a["topology"], budget(a)) != expected_budget or (
            b["boot_id"], b["topology"], budget(b)) != expected_budget:
        failures.append("resource or topology mismatch")
    if profile.get("workload") == "w4":
        service = a["service"]
        for who in ("service", "generator"):
            cpus = a[who]["cpus"]
            physical = {tuple(a["topology"][str(cpu)]) for cpu in cpus}
            target = profile[f"{who}_physical_cores"]
            if len(cpus) != target or len(physical) != target:
                failures.append(f"W4 {who} core budget not met")
        if (service["quota_us"] != service["period_us"] * profile["service_cpu_quota_cores"]
                or service["memory_bytes"] != profile["service_memory_bytes"]):
            failures.append("W4 service CPU quota or memory budget not met")
    if any(a[key] != b[key] for key in ("service_path", "generator_path", "service_inode", "generator_inode")):
        failures.append("cgroup changed during measurement")
    seconds = profile["measurement_seconds"]
    audit = sample.get("commit_audit") if profile.get("workload") == "w7" else None
    if profile.get("workload") == "w7":
        if not isinstance(db, dict) or not all(db.get(key) is True for key in
                ("fsync", "full_page_writes", "logged_tables", "synchronous_commit")) or (
                db.get("isolation") != "read committed"):
            failures.append("W7 durability or transaction isolation unverified")
        fields_required = ("confirmed", "absent", "uncertain", "uncertain_committed", "uncertain_absent")
        if (not isinstance(audit, dict) or audit.get("eligible") is not True
                or any(type(audit.get(key)) is not int or audit[key] < 0 for key in fields_required)
                or audit.get("confirmed") != sample["outcomes"]["ok"]):
            failures.append("durable commit or rollback reconciliation missing")
        elif (audit.get("verified_arrivals") != expected
                or audit["confirmed"] + audit["absent"] + audit["uncertain"] != expected
                or audit["uncertain_committed"] + audit["uncertain_absent"] != audit["uncertain"]):
            failures.append("commit audit does not cover each scheduled arrival")
    duration = value(sample, "elapsed_with_drain_seconds", minimum=seconds)
    window = (b["monotonic_ns"] - a["monotonic_ns"]) / 1e9
    if window < duration or window > duration + 2:
        failures.append("capture window does not bracket measurement within 2 s")
    if value(sample, "actual_warmup_seconds") < profile["warmup_seconds"]:
        failures.append("warmup too short")
    if value(sample, "generator_dispatch_p99_ms") > profile["max_generator_dispatch_p99_ms"] or (
            value(sample, "generator_calibrated_rate") < slot["rate"] * profile["min_headroom_ratio"]):
        failures.append("insufficient generator headroom")
    counts = sample["outcomes"]
    if set(counts) != {"ok", "late", "incorrect", "rejected", "timeout", "failed", "incomplete"} or (
            any(type(n) is not int or n < 0 for n in counts.values()) or sum(counts.values()) != expected):
        raise ValueError("outcomes do not reconcile with every scheduled arrival")
    auth = sample.get("auth_decisions") if profile.get("workload") == "w8" else None
    if profile.get("workload") == "w8":
        mixture = profile["expected_decisions_per_ten"]
        if expected % 10:
            raise ValueError("W8 measurement must contain complete decision cycles")
        if not isinstance(auth, dict) or set(auth) != set(mixture):
            failures.append("missing required authentication decision classes")
        else:
            sums = dict(correct=0, incorrect=0)
            for cls, weight in mixture.items():
                row = auth[cls]
                offered = expected // 10 * weight
                if (row["offered"] != offered or any(type(row[k]) is not int or row[k] < 0
                        for k in ("offered", "correct", "incorrect"))
                        or row["correct"] + row["incorrect"] > offered):
                    raise ValueError("authentication class counts do not match the frozen mix")
                for key in sums:
                    sums[key] += row[key]
                if value(row, "p99_ms") > profile["p99_ms"]:
                    failures.append("authentication class p99 exceeded")
                if row["incorrect"]:
                    failures.append(f"{cls} incorrect policy response")
                elif (offered - row["correct"]) / offered >= profile["max_failure_fraction_exclusive"]:
                    failures.append("authentication class failure threshold exceeded")
            if sums != dict(correct=counts["ok"], incorrect=counts["incorrect"]):
                raise ValueError("authentication classes do not reconcile with overall outcomes")
    streams = sample.get("stream") if profile.get("workload") == "w9" else None
    if profile.get("workload") == "w9":
        if a["service"]["memory_bytes"] != profile["service_memory_bytes"]:
            failures.append("W9 service memory budget not met")
        if counts["incorrect"]:
            failures.append("wrong or incomplete stream payload")
        reader_keys = ("slow_read_between_pauses_bytes", "slow_read_pause_ms", "slow_receive_buffer_bytes")
        if (not isinstance(streams, dict) or streams.get("settings") != manifest.get("settings", {}).get("stream")
                or any(streams.get(k) is not True for k in ("cleanup_bounded", "chunked_http1",
                                                            "client_deadline_enforced", "reader_pacing_verified"))
                or any(streams.get(k) != profile[k] for k in reader_keys)):
            failures.append("W9 reader controls or bounded cleanup unverified")
        else:
            classes = profile["stream_classes"]
            rows = streams["classes"]
            if expected % 2 or set(rows) != set(classes):
                raise ValueError("expected two complete alternating W9 reader classes")
            total_good = 0
            for name, limits in classes.items():
                row = rows[name]
                offered, succeeded = row["offered"], row["completed_on_time"]
                if (type(offered) is not int or offered != expected // 2 or type(succeeded) is not int
                        or not 0 <= succeeded <= offered):
                    raise ValueError("stream class counters do not match the frozen schedule")
                if row["verified_payload_bytes"] != succeeded * profile["stream_block_bytes"] * profile["stream_blocks"]:
                    failures.append("W9 payload bytes do not reconcile")
                total_good += succeeded
                if ((offered - succeeded) / offered >= profile["max_failure_fraction_exclusive"]
                        or value(row, "first_byte_p99_ms") > limits["first_byte_p99_ms"]
                        or value(row, "completion_p99_ms") > limits["completion_p99_ms"]):
                    failures.append("stream reader class SLO exceeded")
            if total_good != counts["ok"]:
                raise ValueError("stream classes do not reconcile with successful outcomes")
    if value(sample, "latency_sample_count") != expected:
        failures.append("missing arrival latency samples")
    if value(sample, "p99_ms") > profile["p99_ms"]:
        failures.append("p99 exceeded")
    if (expected - counts["ok"]) / expected >= profile["max_failure_fraction_exclusive"]:
        failures.append("failure threshold exceeded")
    if sample["queue_growth"] is None:
        failures.append("queue stability unverified")
    elif sample["queue_growth"] is not False:
        failures.append("queue growing")
    for who in ("service", "generator"):
        for counter in ("oom", "oom_kill"):
            if b[who]["memory_events"][counter] != a[who]["memory_events"][counter]:
                failures.append(f"{who} {counter} changed")
        if any(b[who]["cpu"][key] < a[who]["cpu"][key] for key in
               ("usage_usec", "nr_throttled", "throttled_usec")):
            failures.append(f"{who} CPU accounting reset")
    used_cpu = (b["service"]["cpu"]["usage_usec"] - a["service"]["cpu"]["usage_usec"]) / 1e6
    return dict(id=slot["id"], failures=failures, goodput=counts["ok"] / duration,
                service_cpu_seconds_per_success=used_cpu / counts["ok"] if counts["ok"] else None,
                service_throttled_usec=b["service"]["cpu"]["throttled_usec"] - a["service"]["cpu"]["throttled_usec"],
                service_peak_bytes=b["service"]["memory_peak"], database=db, downstream=deps, commit_audit=audit,
                auth_decisions=auth, stream=streams)


def reduce(manifest, samples):
    slots = manifest["slots"]
    if len(samples) != len(slots):
        raise ValueError("measurement matrix is incomplete")
    first = samples[0]["before"]
    expected_budget = (first["boot_id"], first["topology"], budget(first))
    results = [assess(manifest, slot, sample, expected_budget) for slot, sample in zip(slots, samples)]
    # A failed gate is not always service saturation. Withhold the ratio for
    # invalid data or resource-control failures even at the highest load.
    capacity_failures = {"p99 exceeded", "failure threshold exceeded", "queue growing",
                         "authentication class failure threshold exceeded", "authentication class p99 exceeded",
                         "stream reader class SLO exceeded"}
    invalid = any(set(result["failures"]) - capacity_failures for result in results)
    rates = manifest["profile"]["rates"]
    qualified = {}
    for engine in ("neura", "java"):
        rows_by_rate = {rate: [result for slot, result in zip(slots, results)
                               if slot["engine"] == engine and slot["rate"] == rate] for rate in rates}
        passed = [all(not row["failures"] for row in rows_by_rate[rate]) for rate in rates]
        # Every repetition must pass. Reject unbracketed and noisy/nonmonotonic curves.
        n = sum(passed)
        if not invalid and 0 < n < len(rates) and passed == [True] * n + [False] * (len(rates) - n):
            rate = rates[n - 1]
            # Conservative minimum among repetitions at the accepted offered rate.
            qualified[engine] = min(row["goodput"] for row in rows_by_rate[rate])
    ratio = qualified["neura"] / qualified["java"] if len(qualified) == 2 else None
    name = manifest["profile"].get("workload", "w1")
    if name not in ("w1", "w2", "w3", "w4", "w7", "w8", "w9"):
        raise ValueError("unknown workload")
    return dict(results=results, bracketed_min_goodput=qualified, **{f"{name}_ratio": ratio},
                notice=f"Candidate {name.upper()} point only; inspect evidence before qualification. Not NPI or Java parity.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    command = parser.add_subparsers(dest="command", required=True)
    p = command.add_parser("plan")
    p.add_argument("--profile", type=Path, default=PROFILE)
    p.add_argument("--settings", type=Path, required=True)
    p.add_argument("--artifact", action="append", required=True)
    p.add_argument("--output", required=True)
    p = command.add_parser("capture")
    p.add_argument("--service-cgroup", required=True)
    p.add_argument("--generator-cgroup", required=True)
    p.add_argument("--service-pid", type=int, required=True)
    p.add_argument("--generator-pid", type=int, required=True)
    p.add_argument("--output", required=True)
    p = command.add_parser("reduce")
    p.add_argument("--manifest", required=True)
    p.add_argument("--samples", required=True, help="JSON array in frozen slot order")
    p.add_argument("--output", required=True)
    args = parser.parse_args()
    try:
        if args.command == "plan":
            plan(args)
        elif args.command == "capture":
            capture(args)
        else:
            write(args.output, reduce(read(args.manifest), read(args.samples)))
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"service matrix unavailable: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
