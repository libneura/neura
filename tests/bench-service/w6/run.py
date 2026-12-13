#!/usr/bin/env python3
"""Single-owner continuous W6 scheduler, restricted to owned numeric loopback."""

import argparse
from array import array
import asyncio
from collections import Counter, deque
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import secrets
import signal
import socket
import sys
import time

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
from matrix import budget, capture_pair, digest, read, write  # noqa: E402
from w1 import validate  # noqa: E402
sys.path.insert(0, str(ROOT / "w10"))
from drive import (MAX_PENDING, MAX_ROW_BYTES, NS, ProtocolError, RunLimit, Spool, Traffic, Wire, inspect,
                   require_loopback_listener, small_json, wait_for_json)  # noqa: E402

PHASES = ("stable", "overload", "recovery")
MAX_RATE = 32_000
MAX_ATTEMPTS = 6_000_000
MAX_LANES = 64
MAX_OUT = 4 * 1024**3
DEADLINE = 100_000_000


def generation(pid):
    return int(Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[19])


def offers(phases, origin):
    offset = 0
    slot = 0
    for name, rate, duration, count in phases:
        for index in range(count):
            yield slot, name, index, origin + offset + index * NS // rate
            slot += 1
        offset += duration


class Lane:
    def __init__(self):
        self.socket = None
        self.wire = None
        self.busy = False

    def close(self):
        if self.socket is not None:
            self.socket.close()
        self.socket = self.wire = None

    async def request(self, port, slot, traffic):
        if self.socket is None:
            conn = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.socket = conn
            conn.setblocking(False)
            await asyncio.get_running_loop().sock_connect(conn, ("127.0.0.1", port))
            self.wire = Wire(conn, traffic)
        wire = self.wire
        wire.read = 0
        wire.first_body_ns = None
        raw = (f"GET /info?n={slot} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
               "Accept: application/json\r\n\r\n").encode("ascii")
        traffic.send(len(raw))
        await asyncio.get_running_loop().sock_sendall(self.socket, raw)
        status, fields = await wire.head()
        data = bytearray()

        async def collect(part):
            data.extend(part)
        await wire.body(fields, 1024, collect)
        if wire.buffer:
            raise ProtocolError("unexpected bytes after response")
        if fields.get(b"connection", b"").lower() == b"close":
            self.close()
        media = fields.get(b"content-type", b"").split(b";", 1)[0].decode("ascii").lower()
        outcome, identity = validate(status, media, bytes(data), f"n={slot}")
        return status, outcome, identity


def missing(slot, phase, index, due, reason):
    return dict(slot=slot, phase=phase, phase_slot=index, due_ns=due, dispatch_ns=None,
                terminal_ns=max(due, time.monotonic_ns()), status=None, outcome="incomplete",
                response_id=None, reason=reason)


async def attempt(lane, port, traffic, slot, phase, index, due):
    sent = time.monotonic_ns()
    if sent >= due + DEADLINE:
        return missing(slot, phase, index, due, "offer_expired_before_dispatch")
    status = identity = reason = None
    try:
        async with asyncio.timeout((due + DEADLINE - sent) / NS):
            status, state, identity = await lane.request(port, slot, traffic)
            outcome = {"ok": "ok", "rejected": "rejected", "http_error": "failed",
                       "incorrect": "incorrect"}[state]
    except TimeoutError:
        outcome, reason = "timeout", "absolute_arrival_deadline"
        lane.close()
    except (EOFError, OSError) as error:
        outcome, reason = "failed", type(error).__name__
        lane.close()
    except (ProtocolError, UnicodeError) as error:
        outcome, reason = "incorrect", type(error).__name__
        lane.close()
    end = time.monotonic_ns()
    if outcome == "ok" and end >= due + DEADLINE:
        outcome, reason = "late", "absolute_arrival_deadline"
    return dict(slot=slot, phase=phase, phase_slot=index, due_ns=due, dispatch_ns=sent,
                terminal_ns=end, status=status, outcome=outcome, response_id=identity, reason=reason)


async def schedule(port, phases, origin, lane_count, spool, guard=None):
    lanes = [Lane() for _ in range(lane_count)]
    pending = deque()
    traffic = Traffic()
    counts = {name: Counter() for name in PHASES}
    generation_evidence = []
    phase_seen = None

    async def emit(wait=False):
        head = pending[0]
        if isinstance(head, asyncio.Task):
            if not wait and not head.done():
                return False
            head = await head
        pending.popleft()
        counts[head["phase"]][head["outcome"]] += 1
        await spool.append(head)
        return True

    async def one(lane, slot, phase, index, due):
        try:
            return await attempt(lane, port, traffic, slot, phase, index, due)
        finally:
            lane.busy = False

    try:
        for slot, phase, index, due in offers(phases, origin):
            while pending and await emit():
                pass
            if len(pending) >= MAX_PENDING:
                await emit(True)
            wait = due - time.monotonic_ns()
            if wait > 0:
                await asyncio.sleep(wait / NS)
            if phase != phase_seen:
                phase_seen = phase
                if guard:
                    generation_evidence.append(dict(phase=phase, monotonic_ns=time.monotonic_ns(), **guard()))
            lane = lanes[slot % lane_count]
            if lane.busy or time.monotonic_ns() >= due + DEADLINE:
                pending.append(missing(slot, phase, index, due, "lane_busy" if lane.busy else "overdue"))
            else:
                lane.busy = True
                pending.append(asyncio.create_task(one(lane, slot, phase, index, due)))
        while pending:
            await emit(True)
        if guard:
            remaining = origin + sum(row[2] for row in phases) - time.monotonic_ns()
            if remaining > 0:
                await asyncio.sleep(remaining / NS)
            generation_evidence.append(dict(phase="drain", monotonic_ns=time.monotonic_ns(), **guard()))
        return dict(outcomes={name: dict(values) for name, values in counts.items()},
                    generations=generation_evidence, wire_read_bytes=traffic.received,
                    wire_write_reserved_bytes=traffic.sent)
    finally:
        tasks = [item for item in pending if isinstance(item, asyncio.Task)]
        for task in tasks:
            task.cancel()
        for lane in lanes:
            lane.close()
        if tasks:
            await asyncio.gather(*tasks, return_exceptions=True)


def frozen_phases(plan, engine):
    profile = plan["profile"]
    if profile != read(Path(__file__).with_name("profile.json")) or profile["arrival_deadline_ms"] != 100:
        raise ValueError("expected exact W6 profile")
    info = plan["engines"][engine]
    capacity = info["w1_capacity"]
    normal = math.floor(capacity * profile["normal_fraction_of_w1_capacity"])
    high = math.ceil(capacity * profile["overload_factor_of_w1_capacity"])
    rows = []
    for slot, phase, rate in zip(info["slots"], PHASES, (normal, high, normal), strict=True):
        duration = profile["phases_seconds"][phase]
        if slot["phase"] != phase or (slot["rate"], slot["seconds"], slot["engine"]) != (rate, duration, engine):
            raise ValueError("incorrect W6 rate schedule")
        if not 1 <= rate <= MAX_RATE:
            raise ValueError("W6 rate cap exceeded")
        rows.append((phase, rate, duration * NS, rate * duration))
    if sum(x[3] for x in rows) > MAX_ATTEMPTS:
        raise ValueError("W6 arrival cap exceeded")
    return rows


async def run(args):
    if not args.confirm_owned_loopback or not 1 <= args.port <= 65535:
        raise ValueError("confirm an owned numeric loopback port")
    args.output.mkdir(mode=0o700)
    mode = args.command
    controlled = mode == "run"
    spool = Spool(args.output / "arrivals.ndjson", MAX_OUT if controlled else 64 * 1024)
    if shutil.disk_usage(args.output).free < spool.limit + 1024 * 1024:
        raise RunLimit("insufficient disk budget")
    controller = None
    guard = None
    owner = asyncio.current_task()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(sig, owner.cancel)
    try:
        if controlled:
            if args.start_file.exists():
                raise ValueError("fresh start file required")
            plan = read(args.plan)
            phases = frozen_phases(plan, args.engine)
            if plan.get("w6_driver_sha256") != digest(Path(__file__)):
                raise ValueError("W6 plan does not pin this driver")
            lane_count = plan.get("connections")
            if type(lane_count) is not int or not 1 <= lane_count <= MAX_LANES:
                raise ValueError("W1 pinned connection count is missing or out of bounds")
            controller = digest(args.plan)
            require_loopback_listener(args.service_pid, args.port)
            live = capture_pair(args.service_cgroup, args.generator_cgroup, args.service_pid, os.getpid())
            baseline = plan["baseline_domain"]
            if (budget(live), live["boot_id"], live["topology"]) != (budget(baseline), baseline["boot_id"], baseline["topology"]):
                raise ValueError("live W6 resources differ from the qualified W1 baseline")
            pid_generation = generation(args.service_pid)
            def guard():
                if generation(args.service_pid) != pid_generation:
                    raise ValueError("service root generation changed")
                require_loopback_listener(args.service_pid, args.port)
                return dict(pid=args.service_pid, generation=pid_generation)
            nonce = secrets.token_hex(16)
            write(args.output / "armed.json", dict(pid=os.getpid(), nonce=nonce,
                                                  plan_sha256=controller, port=args.port,
                                                  snapshot=live, service_generation=pid_generation))
            start = await wait_for_json(args.start_file, 600)
            if (start.get("nonce"), start.get("plan_sha256"), start.get("port")) != (nonce, controller, args.port):
                raise ValueError("start record does not authorize the armed process")
            origin = start["measurement_start_ns"]
            if not NS // 4 <= origin - time.monotonic_ns() <= 30 * NS or digest(args.plan) != controller:
                raise ValueError("stale W6 authorization or plan")
        else:
            phases = [(name, rate, 8 * NS // rate, 8) for name, rate in zip(PHASES, (10, 20, 10))]
            origin = time.monotonic_ns() + NS // 5
            lane_count = 4
        await spool.begin()
        if origin <= time.monotonic_ns():
            raise ValueError("start went stale")
        scheduled = sum(x[3] for x in phases)
        end = origin + sum(x[2] for x in phases)
        write(args.output / "started.json", dict(mode=mode, engine=args.engine, origin=origin, end=end,
                                                scheduled=scheduled, phases=phases, plan_sha256=controller))
        async with asyncio.timeout(max(0, end + 2 * NS - time.monotonic_ns()) / NS):
            result = await schedule(args.port, phases, origin, lane_count, spool, guard)
            await spool.finish()
        if spool.rows != scheduled:
            raise ValueError("journal incomplete")
        write(args.output / "completed.json", result | dict(mode=mode, rows=spool.rows, raw_sha256=spool.sha256,
                                                           driver_sha256=digest(Path(__file__))))
        print(json.dumps(result["outcomes"]))
        return int(not controlled and sum(c.get("ok", 0) for c in result["outcomes"].values()) != scheduled)
    except asyncio.CancelledError:
        write(args.output / "interrupted.json", dict(partial=True, durable_rows=spool.durable_rows))
        return 130
    except (ValueError, OSError, TimeoutError, KeyError, TypeError) as error:
        spool.abort.set()
        write(args.output / "failed.json", dict(partial=True, durable_rows=spool.durable_rows,
                                                 reason=type(error).__name__))
        raise
    finally:
        spool.abort.set()
        for sig in (signal.SIGINT, signal.SIGTERM):
            loop.remove_signal_handler(sig)


def p99(values):
    if not values:
        return 0.0
    return sorted(values)[math.ceil(.99 * len(values)) - 1] / 1e6


def journal(path):
    with Path(path).open("rb") as stream:
        while line := stream.readline(MAX_ROW_BYTES + 1):
            if len(line) > MAX_ROW_BYTES or not line.endswith(b"\n"):
                raise ValueError("partial or oversized journal record")
            yield json.loads(line)


def normalize(plan, engine, disk, measured):
    started, complete = (small_json(disk / f"{name}.json") for name in ("started", "completed"))
    if (started["mode"], complete["mode"], started["engine"]) != ("run", "run", engine):
        raise ValueError("smoke output cannot qualify W6")
    if complete["driver_sha256"] != digest(Path(__file__)) or complete["driver_sha256"] != plan.get("w6_driver_sha256"):
        raise ValueError("journal driver identity differs")
    if not inspect(disk, MAX_OUT)["journal_complete"]:
        raise ValueError("partial evidence cannot qualify W6")
    phases = frozen_phases(plan, engine)
    origin = started["origin"]
    if started["phases"] != [list(row) for row in phases] or started["end"] != origin + sum(p[2] for p in phases):
        raise ValueError("raw schedule differs from frozen plan")
    evidence = complete["generations"]
    if [x["phase"] for x in evidence] != [*PHASES, "drain"] or len({
            (x["pid"], x["generation"]) for x in evidence}) != 1:
        raise ValueError("service process generation was not constant")
    controls = measured["phases"]
    if set(controls) != set(PHASES) or measured.get("service_generation") != evidence[0]["generation"]:
        raise ValueError("independent resource/queue/lifecycle evidence missing")
    phase_offsets = {}
    phase_origin = origin
    bins = []
    samples = {}
    latencies = {}
    dispatches = {}
    rejections = {}
    recovery_windows = plan["profile"]["phases_seconds"]["recovery"]
    for (name, _, duration, _), live in zip(phases, evidence[:3], strict=True):
        if not 0 <= live["monotonic_ns"] - phase_origin <= 20_000_000:
            raise ValueError("service generation was not observed at the scheduled phase start")
        # Keep raw per-phase normalized counters as exact integer distributions.
        phase_offsets[name] = phase_origin
        phase_origin += duration
        slots = plan["engines"][engine]["slots"]
        chosen = next(item for item in slots if item["phase"] == name)
        sample = dict(controls[name]) | dict(chosen)
        if not (abs(phase_offsets[name] - sample["before"]["monotonic_ns"]) <= 20_000_000
                and abs(sample["after"]["monotonic_ns"] - phase_origin) <= 20_000_000):
            raise ValueError("controlled resource captures not aligned with scheduled phase boundaries")
        sample.update(elapsed_with_drain_seconds=duration // NS, artifacts=plan["artifacts"],
                      outcomes=Counter({key: 0 for key in ("ok", "late", "incorrect", "rejected",
                                                           "timeout", "failed", "incomplete")}))
        samples[name] = sample
        latencies[name] = array("Q")
        dispatches[name] = array("Q")
        rejections[name] = array("Q")
    if not 0 <= evidence[-1]["monotonic_ns"] - phase_origin <= 1_100_000_000:
        raise ValueError("service generation was not observed after bounded drain")
    for _ in range(recovery_windows):
        bins.append((Counter(samples["recovery"]["outcomes"]), array("Q")))
    ids = set()
    for (slot, phase, index, due), row in zip(offers(phases, origin), journal(disk / "arrivals.ndjson"), strict=True):
        if (row["slot"], row["phase"], row["phase_slot"], row["due_ns"]) != (slot, phase, index, due):
            raise ValueError("raw arrival order or timestamp mismatch")
        end, dispatch = row["terminal_ns"], row["dispatch_ns"]
        if type(end) is not int or end < due or (dispatch is not None and
                (type(dispatch) is not int or not due <= dispatch <= end)):
            raise ValueError("invalid arrival accounting")
        outcome = row["outcome"]
        elapsed = end - due
        if outcome == "ok":
            identity = row.get("response_id")
            if dispatch is None or row["status"] != 200 or not identity or identity in ids:
                outcome = "incorrect"
            elif elapsed >= DEADLINE:
                outcome = "late"
            ids.add(identity)
        if outcome == "rejected":
            if dispatch is None or row["status"] not in (429, 503):
                raise ValueError("rejection was not sent by the server")
            rejections[phase].append(elapsed)
        if outcome not in samples[phase]["outcomes"]:
            raise ValueError("unknown outcome")
        if outcome in ("timeout", "incomplete"):
            elapsed = max(elapsed, DEADLINE)
        samples[phase]["outcomes"][outcome] += 1
        latencies[phase].append(elapsed)
        dispatches[phase].append(dispatch - due if dispatch is not None else elapsed)
        if phase == "recovery":
            counts, values = bins[(due - phase_offsets[phase]) // NS]
            counts[outcome] += 1
            values.append(elapsed)
    for name in PHASES:
        samples[name].update(latency_sample_count=len(latencies[name]), p99_ms=p99(latencies[name]),
                             generator_dispatch_p99_ms=p99(dispatches[name]),
                             rejection_p99_ms=p99(rejections[name]))
    samples["recovery"]["one_second_arrival_bins"] = [
        dict(second=i, outcomes=counts, latency_sample_count=len(values), p99_ms=p99(values))
        for i, (counts, values) in enumerate(bins)
    ]
    return [samples[name] for name in PHASES]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    commands = p.add_subparsers(dest="command", required=True)
    for mode in ("run", "smoke"):
        parser = commands.add_parser(mode)
        parser.add_argument("--port", required=True, type=int)
        parser.add_argument("--engine", required=True, choices=("neura", "java"))
        parser.add_argument("--confirm-owned-loopback", action="store_true", required=True)
        parser.add_argument("--output", required=True, type=Path)
        if mode == "run":
            parser.add_argument("--authorize-controlled-overload", action="store_true", required=True)
            parser.add_argument("--plan", required=True, type=Path)
            parser.add_argument("--service-pid", required=True, type=int)
            parser.add_argument("--service-cgroup", required=True)
            parser.add_argument("--generator-cgroup", required=True)
            parser.add_argument("--start-file", required=True, type=Path)
    parser = commands.add_parser("inspect")
    parser.add_argument("--directory", required=True, type=Path)
    parser = commands.add_parser("normalize")
    parser.add_argument("--plan", required=True, type=Path)
    parser.add_argument("--engine", required=True, choices=("neura", "java"))
    parser.add_argument("--directory", required=True, type=Path)
    parser.add_argument("--controls", required=True, type=Path)
    parser.add_argument("--output", required=True)
    args = p.parse_args()
    try:
        if args.command == "inspect":
            print(json.dumps(inspect(args.directory, MAX_OUT)))
            return 0
        if args.command == "normalize":
            if small_json(args.directory / "started.json")["plan_sha256"] != digest(args.plan):
                raise ValueError("wrong W6 plan digest")
            write(args.output, normalize(read(args.plan), args.engine, args.directory, read(args.controls)))
            return 0
        return asyncio.run(run(args))
    except (ValueError, OSError, TimeoutError, KeyError, TypeError) as error:
        print(f"W6 driver unavailable: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
