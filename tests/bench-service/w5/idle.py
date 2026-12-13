#!/usr/bin/env python3
"""W5 loopback idle-connection epoch; never silently refill dropped sockets."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import http.client
import ipaddress
import json
import os
from pathlib import Path
import resource
import selectors
import socket
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from matrix import budget, capture_pair, fields, get, read, write  # noqa: E402
from w1 import validate  # noqa: E402

PROFILE = Path(__file__).with_name("profile.json")
FD_MARGIN = 256


def source(value):
    addr = ipaddress.IPv4Address(value)
    if not addr.is_loopback:
        raise argparse.ArgumentTypeError("only numeric IPv4 loopback source addresses")
    return str(addr)


def probe(connection, query):
    original = connection.sock
    if original is None or original.fileno() < 0:
        return "lost_socket", None
    try:
        connection.request("GET", "/info?" + query, headers={"Accept": "application/json"})
        response = connection.getresponse()
        body = response.read(1025)
        if connection.sock is not original or response.will_close:
            return "not_persistent", None
        if response.length:
            return "invalid_reply", None
        outcome, identity = validate(response.status, response.headers.get_content_type(), body, query)
        return (outcome, identity)
    except (OSError, http.client.HTTPException):
        return "probe_failed", None


def connect(args, slot):
    local = args.sources[slot % len(args.sources)]
    conn = http.client.HTTPConnection("127.0.0.1", args.port, timeout=args.timeout_ms / 1000,
                                      source_address=(local, 0))
    try:
        conn.connect()
    except OSError:
        conn.close()
        return slot, None, "connect_failed", None
    # Explicitly forbid HTTPConnection's normally automatic reconnection.
    conn.auto_open = 0
    status, identity = probe(conn, f"n={2 * slot}")
    if status != "ok":
        conn.close()
        return slot, None, status, None
    return slot, conn, "ok", identity


def fd_sample(group):
    procfiles = [group / "cgroup.procs", *group.glob("**/cgroup.procs")]
    pids = {int(line) for file in set(procfiles) for line in file.read_text().splitlines()}
    descriptors = 0
    socket_inodes = set()
    try:
        for pid in pids:
            for fd in Path(f"/proc/{pid}/fd").iterdir():
                target = os.readlink(fd)
                descriptors += 1
                if target.startswith("socket:["):
                    socket_inodes.add(target)
    except OSError as err:
        return dict(eligible=False, reason=str(err))
    return dict(eligible=True, processes=len(pids), descriptors=descriptors, sockets=len(socket_inodes))


def resources(args):
    result = capture_pair(args.service_cgroup, args.generator_cgroup, args.service_pid, os.getpid())
    for name in ("service", "generator"):
        path = Path(result[f"{name}_path"])
        result[name]["fds"] = fd_sample(path)
        result[name]["memory_stat"] = fields(path, "memory.stat")
    return result


def check_scale(args, profile):
    if args.count <= 32 and not args.qualify:
        return
    if not args.qualify or not args.service_cgroup or not args.generator_cgroup or not args.service_pid:
        raise ValueError("more than 32 sockets requires --qualify and verified cgroup/PID inputs")
    if args.count not in profile["levels"] or (args.hold_ms != profile["measure_idle_ms"] or args.timeout_ms != profile["max_probe_timeout_ms"]):
        raise ValueError("qualified runs must use a frozen connection level and idle interval")
    if args.server_fd_floor is None or args.server_fd_floor < args.count + FD_MARGIN:
        raise ValueError("declare the configured host's server descriptor floor")
    soft, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft != resource.RLIM_INFINITY and soft < args.count + FD_MARGIN:
        raise ValueError("insufficient generator RLIMIT_NOFILE offer")
    limits = Path(f"/proc/{args.service_pid}/limits").read_text().splitlines()
    service_soft = next(line for line in limits if line.startswith("Max open files")).split()[3]
    if service_soft != "unlimited" and int(service_soft) < args.server_fd_floor:
        raise ValueError("insufficient server RLIMIT_NOFILE")
    lo, hi = map(int, Path("/proc/sys/net/ipv4/ip_local_port_range").read_text().split())
    capacity = (hi - lo + 1) * len(args.sources) - FD_MARGIN
    if args.count > capacity:
        raise ValueError("insufficient source-port capacity; do not silently shrink or reconnect the pool")
    args.before = resources(args)
    if not all(args.before[name]["fds"]["eligible"] for name in ("service", "generator")):
        raise ValueError("complete service/generator descriptor accounting required")


def hold(connections, hold_ms, snapshot=None):
    dropped = {}
    # A readable idle socket is either EOF/error or unsolicited bytes;
    # neither is an idle persistent connection.
    with selectors.DefaultSelector() as events:
        for slot, conn in connections.items():
            events.register(conn.sock, selectors.EVENT_READ, slot)
        start = time.monotonic()
        stop = start + hold_ms / 1000
        sampled = None
        middle = (start + stop) / 2
        while time.monotonic() < stop:
            if snapshot is not None and sampled is None and time.monotonic() >= middle:
                sampled = snapshot()
            next_wake = middle if snapshot is not None and sampled is None else stop
            for event, _ in events.select(max(0, next_wake - time.monotonic())):
                slot = event.data
                events.unregister(event.fileobj)
                dropped[slot] = "closed_or_unsolicited"
                connections[slot].close()
        # Process signals already ready at the epoch boundary.
        for event, _ in events.select(0):
            slot = event.data
            dropped[slot] = "closed_or_unsolicited"
            connections[slot].close()
        duration = time.monotonic() - start
    return dropped, duration, sampled


def run(args, profile):
    validate_start = time.monotonic()
    sockets = {}
    opened_ids = set()
    results = [dict(slot=n, open="missing", hold="not_opened", close_probe="not_opened") for n in range(args.count)]
    held_sample = None
    try:
        with ThreadPoolExecutor(max_workers=args.workers) as pool:
            for slot, conn, outcome, identity in pool.map(lambda index: connect(args, index), range(args.count)):
                row = results[slot]
                if identity is not None and identity in opened_ids:
                    outcome = "duplicate_id"
                    conn.close()
                    conn = None
                row["open"] = outcome
                if conn is not None:
                    sockets[slot] = conn
                    opened_ids.add(identity)
            establishment = time.monotonic() - validate_start
            dropped, held, held_sample = hold(sockets, args.hold_ms,
                                              (lambda: resources(args)) if args.qualify else None)
            for slot, conn in sockets.items():
                results[slot]["hold"] = dropped.get(slot, "ok")
                results[slot]["close_probe"] = "dropped_in_hold" if slot in dropped else "missing"
            last_phase = ((slot, conn) for slot, conn in sockets.items() if slot not in dropped)
            def verify(item):
                slot, conn = item
                outcome, identity = probe(conn, f"n={2 * slot + 1}")
                return slot, outcome, identity
            for slot, outcome, identity in pool.map(verify, last_phase):
                if identity is not None and identity in opened_ids:
                    outcome = "duplicate_id"
                if identity is not None:
                    opened_ids.add(identity)
                results[slot]["close_probe"] = outcome
    finally:
        for conn in sockets.values():
            conn.close()

    phases = {phase: dict(Counter(row[phase] for row in results)) for phase in ("open", "hold", "close_probe")}
    live = sum(all(row[phase] == "ok" for phase in phases) for row in results)
    qualification = False
    peak_notes = None
    if held_sample is not None:
        before, after = args.before, resources(args)
        s_held, s_before = held_sample["service"], before["service"]
        unchanged = (budget(before) == budget(held_sample) == budget(after)
                     and before["boot_id"] == after["boot_id"] == held_sample["boot_id"]
                     and all(before[f"{who}_inode"] == after[f"{who}_inode"] == held_sample[f"{who}_inode"]
                             for who in ("service", "generator")))
        fds = ((name, sample[name]["fds"]) for sample in (before, held_sample, after)
               for name in ("service", "generator"))
        unchanged &= all(detail["eligible"] for _, detail in fds)
        holds_count = all(held_sample[who]["fds"].get("sockets", 0) >= args.count
                          for who in ("service", "generator"))
        no_oom = all(after[who]["memory_events"]["oom"] == before[who]["memory_events"]["oom"] and
                     after[who]["memory_events"]["oom_kill"] == before[who]["memory_events"]["oom_kill"]
                     for who in ("service", "generator"))
        qualification = unchanged and holds_count and no_oom and live == args.count
        peak_notes = dict(before=before, held=held_sample, after=after,
                          attributable_idle_bytes=s_held["memory_current"],
                          incremental_idle_bytes=s_held["memory_current"] - s_before["memory_current"])
    return dict(profile=profile["profile"], count=args.count, established=len(sockets), live_all_phases=live,
                sources=args.sources, generator_workers=args.workers, probe_timeout_ms=args.timeout_ms,
                server_fd_floor=args.server_fd_floor,
                establishment_seconds=establishment, hold_seconds=held, phases=phases,
                resources=peak_notes, qualifying_epoch=qualification, slots=results,
                notice="An idle epoch only; not sustainable capacity or latency parity.")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--port", required=True, type=int)
    p.add_argument("--count", default=8, type=int)
    p.add_argument("--workers", default=8, type=int)
    p.add_argument("--source", dest="sources", action="append", type=source, default=[])
    p.add_argument("--hold-ms", default=1000, type=int)
    p.add_argument("--timeout-ms", default=1000, type=int)
    p.add_argument("--qualify", action="store_true")
    p.add_argument("--service-pid", type=int)
    p.add_argument("--server-fd-floor", type=int)
    p.add_argument("--service-cgroup")
    p.add_argument("--generator-cgroup")
    p.add_argument("--output", required=True)
    args = p.parse_args()
    args.sources = list(dict.fromkeys(args.sources or ["127.0.0.1"]))
    if not (1 <= args.port <= 65535 and 1 <= args.count <= 100000
            and 1 <= args.workers <= min(args.count, 256) and 1 <= args.hold_ms <= 5000
            and 1 <= args.timeout_ms <= 1000):
        p.error("invalid numeric bounds (count ≤100000, workers ≤256, hold ≤5000ms, timeout ≤1000ms)")
    try:
        profile = read(PROFILE)
        check_scale(args, profile)
        results = run(args, profile)
        write(args.output, results)
        print(json.dumps({k: results[k] for k in ("count", "live_all_phases", "phases", "qualifying_epoch")}))
        return int(results["live_all_phases"] != args.count or (args.qualify and not results["qualifying_epoch"]))
    except (OSError, ValueError, KeyError) as error:
        print(f"W5 unavailable: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
