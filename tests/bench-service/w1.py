#!/usr/bin/env python3
"""Bounded open-loop service correctness diagnostic. Never produces a competitive score."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import http.client
import json
import math
from pathlib import Path
import re
import time

from auth_contract import auth_case, read_keys, validate_auth
from digest_contract import digest_case, validate_digest
from fanout_contract import fanout_request, validate_fanout
from record_contract import record_request, validate_record
from write_contract import validate_write, write_request

SECOND = 1_000_000_000
LOOPBACK = "127.0.0.1"


def unique_fields(pairs):
    fields = dict(pairs)
    if len(fields) != len(pairs):
        raise ValueError("duplicate response field")
    return fields


def validate(status, media_type, body, query):
    if status in (429, 503):
        return "rejected", None
    if status != 200:
        return "http_error", None
    if media_type != "application/json" or len(body) > 1024:
        return "incorrect", None
    try:
        data = json.loads(body.decode("utf-8"), object_pairs_hook=unique_fields)
    except (ValueError, RecursionError):
        return "incorrect", None
    if not isinstance(data, dict):
        return "incorrect", None
    identity = data.pop("id", None)
    if (not isinstance(identity, str) or not re.fullmatch("[0-9a-f]{16}-[0-9a-f]{8}", identity)
            or data != {"method": "GET", "query": query, "client": LOOPBACK}):
        return "incorrect", None
    return "ok", identity


def lane(args, origin, index):
    rows = []
    connection = http.client.HTTPConnection(LOOPBACK, args.port, timeout=args.deadline_ms / 1000)
    try:
        for n in range(index, args.count, args.connections):
            due = n * SECOND // args.rate
            remaining = origin + due - time.monotonic_ns()
            if remaining > 0:
                time.sleep(remaining / SECOND)
            start = time.monotonic_ns() - origin
            query = f"n={n}"
            method, payload, headers = "GET", None, {"Accept": "application/json"}
            decision = None
            if args.workload == "w8":
                target, headers["Authorization"], decision = auth_case(args.auth_keys, n)
            elif args.workload == "w7":
                method, target, payload = "POST", write_request(n), b""
            elif args.workload == "w4":
                method, target = "POST", "/digest"
                payload, expected = digest_case(n)
                headers["Content-Type"] = "text/plain"
            elif args.workload == "w3":
                target = fanout_request(n)
            elif args.workload == "w2":
                target = record_request(n)
            else:
                target = "/info?" + query
            outcome, identity, status = "backlog_expired", None, None
            if start - due < args.deadline_ms * 1_000_000:
                try:
                    connection.request(method, target, body=payload, headers=headers)
                    response = connection.getresponse()
                    status = response.status
                    body = response.read(1025)
                    if len(body) > 1024 or response.length:
                        connection.close()
                        outcome = "incorrect"
                    else:
                        media = response.headers.get_content_type()
                        if args.workload == "w8":
                            outcome, identity = validate_auth(n, status, media, body,
                                                              response.headers.get("WWW-Authenticate"), decision,
                                                              unique_fields)
                        elif args.workload == "w7":
                            outcome, identity = validate_write(n, status, media, body, unique_fields)
                        elif args.workload == "w4":
                            outcome, identity = validate_digest(n, status, media, body, unique_fields, expected)
                        elif args.workload == "w3":
                            outcome, identity = validate_fanout(n, status, media, body, unique_fields)
                        elif args.workload == "w2":
                            outcome, identity = validate_record(n, status, media, body, unique_fields)
                        else:
                            outcome, identity = validate(status, media, body, query)
                except TimeoutError:
                    outcome = "timeout"
                    connection.close()
                except (OSError, http.client.HTTPException):
                    outcome = "transport_error"
                    connection.close()
            end = time.monotonic_ns() - origin
            rows.append(dict(n=n, due_ns=due, start_ns=start, end_ns=end,
                             status=status, outcome=outcome, identity=identity, decision=decision))
    finally:
        connection.close()
    return rows


def summarize(rows, count, rate, deadline_ms):
    if len(rows) != count:
        raise ValueError("incomplete sample set")
    outcomes = Counter()
    identities = set()
    elapsed = []
    decisions = {}
    decision_delays = {}
    late = 0
    for n, row in enumerate(rows):
        due = n * SECOND // rate
        if row["n"] != n or row["due_ns"] != due or not due <= row["start_ns"] <= row["end_ns"]:
            raise ValueError("invalid arrival schedule or timestamps")
        delay = row["end_ns"] - due
        elapsed.append(delay)
        missed = delay >= deadline_ms * 1_000_000
        late += missed
        outcome = row["outcome"]
        if outcome == "ok":
            if not row["identity"] or row["identity"] in identities:
                outcome = "incorrect"
            elif missed:
                outcome = "late"
            identities.add(row["identity"])
        outcomes[outcome] += 1
        if row.get("decision") is not None:
            category = decisions.setdefault(row["decision"], dict(offered=0, correct=0, incorrect=0))
            category["offered"] += 1
            category["correct"] += outcome == "ok"
            category["incorrect"] += outcome == "incorrect"
            decision_delays.setdefault(row["decision"], []).append(delay)
    for category, observations in decision_delays.items():
        observations.sort()
        decisions[category]["p99_ms"] = observations[math.ceil(.99 * len(observations)) - 1] / 1e6
    elapsed.sort()
    duration = max(count * SECOND / rate, max(row["end_ns"] for row in rows))
    return {
        "offered": count,
        "offered_per_second": rate,
        "outcomes": dict(outcomes),
        "deadline_misses": late,
        "failure_fraction": (count - outcomes["ok"]) / count,
        "diagnostic_goodput_per_second": outcomes["ok"] * SECOND / duration,
        "max_backlog_ns": max(row["start_ns"] - row["due_ns"] for row in rows),
        "all_outcomes_latency_ns": {
            f"p{p}": elapsed[math.ceil(p * count / 100) - 1] for p in (50, 95, 99, 99.9, 100)
        },
        "competitive": False,
        **({"auth_decisions": decisions} if decisions else {}),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workload", choices=("w1", "w2", "w3", "w4", "w7", "w8"), default="w1")
    parser.add_argument("--synthetic-w8-keys", type=Path)
    parser.add_argument("--confirm-fresh-disposable-w7", action="store_true")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--count", type=int, default=8)
    parser.add_argument("--rate", type=int, default=10, help="scheduled arrivals per second")
    parser.add_argument("--connections", type=int, default=2)
    parser.add_argument("--deadline-ms", type=int, default=2000)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.workload == "w7" and not args.confirm_fresh_disposable_w7:
        parser.error("W7 writes require a fresh disposable loopback instance")
    if not (1 <= args.port <= 65535 and 1 <= args.count <= 100000 and 1 <= args.rate <= 100000
            and 1 <= args.connections <= min(args.count, 64) and 1 <= args.deadline_ms <= 60000):
        parser.error("invalid port, count (1–100000), rate (1–100000), connections (1–64, <= count) or deadline (1–60000 ms)")
    if args.workload == "w8":
        if args.synthetic_w8_keys is None:
            parser.error("W8 requires an ephemeral synthetic key file")
        try:
            args.auth_keys = read_keys(args.synthetic_w8_keys)
        except (OSError, ValueError):
            parser.error("unable to read the W8 synthetic key file")
    with ThreadPoolExecutor(max_workers=args.connections) as pool:
        origin = time.monotonic_ns() + SECOND // 10
        futures = [pool.submit(lane, args, origin, i) for i in range(args.connections)]
        rows = sorted((row for job in futures for row in job.result()), key=lambda row: row["n"])
    result = summarize(rows, args.count, args.rate, args.deadline_ms)
    with args.output.open("x", encoding="utf-8") as output:
        json.dump(dict(profile=f"{args.workload.upper()}-smoke-v1", connections=args.connections, deadline_ms=args.deadline_ms,
                       summary=result, samples=rows), output, indent=2)
    print(json.dumps(result, indent=2))
    return int(result["failure_fraction"] != 0)


if __name__ == "__main__":
    raise SystemExit(main())
