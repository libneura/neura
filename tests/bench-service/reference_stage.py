#!/usr/bin/env python3
"""Linux diagnostic for the actual stock scoped request workload; never qualifies M0."""
import argparse
from collections import Counter, defaultdict
import hashlib
import json
import os
from pathlib import Path
import resource
import select
import signal
import statistics
import subprocess
import tempfile
import time

FIXTURE = Path(__file__).resolve().parents[1] / "benchmarks/concurrency/request-latency.nra"
REQUESTS = 2000
CAP = 8 * 1024 * 1024
TIMEOUT = 6


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def lookup_oracle():
    total = 0
    for index in range(REQUESTS):
        value = (index % 256) ** 2
        for _ in range(200):
            value = (value * 31 + index) % 1_000_003
        total += value
    return f"{total}\n".encode()


def measure(command, directory, cpu):
    def child_controls():
        os.sched_setaffinity(0, {cpu})
        resource.setrlimit(resource.RLIMIT_FSIZE, (CAP, CAP))

    env = {key: value for key, value in os.environ.items() if not key.startswith("NEURA_")}
    start = time.monotonic_ns()
    with tempfile.TemporaryFile(dir=directory) as out, tempfile.TemporaryFile(dir=directory) as err:
        child = subprocess.Popen(command, cwd=directory, stdout=out, stderr=err,
                                 start_new_session=True, preexec_fn=child_controls, env=env)
        waited = False
        try:
            pidfd = os.pidfd_open(child.pid)
            try:
                poll = select.poll()
                poll.register(pidfd, select.POLLIN)
                if not poll.poll(TIMEOUT * 1000):
                    raise TimeoutError(f"{command[1]} diagnostic timed out")
            finally:
                os.close(pidfd)
            _, status, use = os.wait4(child.pid, 0)
            waited = True
            child.returncode = os.waitstatus_to_exitcode(status)
            end = time.monotonic_ns()
            if child.returncode:
                err.seek(0)
                raise ValueError(f"{command[1]} exit {child.returncode}: {err.read(1024)!r}")
            out.seek(0)
            return out.read(4096), dict(wall_ms=(end - start) / 1e6, user_ms=use.ru_utime * 1000,
                                       system_ms=use.ru_stime * 1000, child_maxrss_kib=use.ru_maxrss)
        finally:
            if not waited:
                try:
                    os.killpg(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                _, status, _ = os.wait4(child.pid, 0)
                child.returncode = os.waitstatus_to_exitcode(status)


def trace_stage(events):
    counts = Counter()
    spawns, finishes = {}, {}
    sites = defaultdict(list)
    for event in events:
        kind, task = event["event"], event["task"]
        counts[kind] += 1
        if kind == "spawn":
            task = event["child"]
            if task in spawns:
                raise ValueError("duplicate traced spawn")
            spawns[task] = event["wall_ns"]
            sites[event["at"]].append(task)
        if kind == "finish" and task != 0:
            if task in finishes or task not in spawns:
                raise ValueError("duplicate finish or missing corresponding spawn")
            finishes[task] = event["wall_ns"]
    request_tasks = [tasks for tasks in sites.values() if len(tasks) == REQUESTS]
    if (len(request_tasks) != 1 or set(spawns) != set(finishes) or len(finishes) != REQUESTS + 1 or
            counts["send"] != 3 * REQUESTS or counts["receive"] != 3 * REQUESTS):
        raise ValueError("trace did not contain the complete scoped workload")
    delay = sorted(finishes[task] - spawns[task] for task in request_tasks[0])
    if delay[0] < 0:
        raise ValueError("trace clock reversed within a request")
    rank = (len(delay) * 99 + 99) // 100
    return dict(events=dict(counts), request_tasks=len(delay), request_spawn_to_finish_p99_ms=delay[rank - 1] / 1e6)


def sample(neura, cpu, runs):
    if os.uname().sysname != "Linux" or not hasattr(os, "pidfd_open") or cpu not in os.sched_getaffinity(0):
        raise ValueError("expected Linux pidfd support and a permitted diagnostic CPU")
    tools = {name: digest(path) for name, path in
             {"neura": neura, **{name: neura.with_name(name) for name in ("neurac", "neura-run")
                                if neura.with_name(name).is_file()}}.items()}
    expected = lookup_oracle()
    with tempfile.TemporaryDirectory(prefix="neura-reference-stage-") as place:
        directory = Path(place)
        image = directory / "request-latency.nvr"
        trace = directory / "events.ndjson"
        version, _ = measure([neura, "--version"], directory, cpu)
        _, build = measure([neura, "build", FIXTURE, "-o", image], directory, cpu)
        run = [neura, "run", "--runtime=off", "--parallel-workers", "1", "--max-steps", "100000000"]
        executions = []
        for _ in range(runs):
            output, accounting = measure([*run, image], directory, cpu)
            if output != expected:
                raise ValueError("untraced stock scheduler output disagrees with the independent oracle")
            executions.append(accounting)
        # Tracing changes executed work and can perturb scheduling. Record its
        # separately timed phase, never use it as an untraced CPU or tail result.
        output, tracing = measure([*run, "--trace-events", trace, "--trace-wall-time", image], directory, cpu)
        if output != expected:
            raise ValueError("traced stock scheduler output disagrees with the independent oracle")
        with trace.open(encoding="utf-8") as lines:
            events = trace_stage(json.loads(line) for line in lines)
        return dict(classification="shared-host diagnostic; no comparison or qualification",
                    mode="stock reference/direct; --parallel-workers is for Parallel.map only",
                    cpu=cpu, sdk_version=version.decode().strip(), artifacts=tools | {
                        "fixture": digest(FIXTURE), "image": digest(image), "runner": digest(Path(__file__))},
                    checksummed_result=int(expected), requests=REQUESTS, build=build,
                    execution_process=aggregate_samples(executions), instrumented_trace=tracing | events)


def aggregate_samples(executions):
    return dict(samples=executions, median={key: statistics.median(row[key] for row in executions)
                                           for key in executions[0]})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", required=True, type=Path)
    parser.add_argument("--cpu", required=True, type=int)
    parser.add_argument("--runs", choices=range(1, 6), type=int, default=3)
    args = parser.parse_args()
    try:
        print(json.dumps(sample(args.neura.resolve(), args.cpu, args.runs), indent=2))
    except (OSError, ValueError, TimeoutError, KeyError) as error:
        parser.exit(2, f"Reference diagnostic unavailable: {error}\n")


if __name__ == "__main__":
    main()
