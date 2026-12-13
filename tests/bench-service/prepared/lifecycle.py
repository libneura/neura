#!/usr/bin/env python3
"""Bounded external lifecycle evidence for the owned prepared App preview."""

import argparse
import errno
import http.client
import json
import os
from pathlib import Path
import re
import selectors
import signal
import socket
import subprocess
import tempfile
import time

from check import flags, ready, sha, validate

from lifecycle_contract import MAX_PROBES, PROFILE, UNSUPPORTED, acceptable, key


def proc_identity(pid):
    try:
        rest = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
        return dict(pid=pid, state=rest[0], parent=int(rest[1]), session=int(rest[3]), started_ticks=int(rest[19]))
    except (FileNotFoundError, ProcessLookupError):
        return None


def observed_children(pid, executable):
    parent = Path(f"/proc/{pid}/task")
    seen = set()
    members = list(parent.glob("*/children"))
    if not members:
        ps = subprocess.run(["ps", "--ppid", str(pid), "-o", "pid="], capture_output=True, text=True,
                            timeout=.5, check=False)
        if ps.returncode not in (0, 1):
            raise OSError("direct child process observation unavailable")
        seen.update(int(item) for item in ps.stdout.split())
    for member in members:
        try:
            seen.update(int(item) for item in member.read_text().split())
        except (FileNotFoundError, ProcessLookupError):
            continue
    identity = lambda stat: (stat.st_dev, stat.st_ino)
    wanted = identity(executable.stat())
    result = []
    for child in sorted(seen):
        state = proc_identity(child)
        if state is None or state["parent"] != pid:
            continue
        try:
            if identity(Path(f"/proc/{child}/exe").stat()) != wanted:
                continue
            state["executable_identity"] = "matches_host"
        except PermissionError:
            # The prepared child is deliberately nondumpable. Observe its
            # direct parent and monotonic generation without weakening that.
            state["executable_identity"] = "protected_unreadable"
        except (FileNotFoundError, ProcessLookupError):
            continue
        result.append(state)
    return result


def gone(worker):
    current = proc_identity(worker["pid"])
    # A zombie still has the same generation and is not yet reaped.
    return current is None or key(current) != key(worker)


def waits_until(predicate, timeout):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        if predicate():
            return True
        time.sleep(.01)
    return bool(predicate())


def probe(conn, ordinal, ids):
    query = f"n={ordinal}"
    conn.request("GET", "/info?" + query, headers={"Accept": "application/json"})
    reply = conn.getresponse()
    body = reply.read(513)
    status, identity = validate(reply.status, reply.headers.get_content_type(), body, query)
    if identity is not None:
        if identity in ids:
            status = "duplicate_request_id"
        ids.add(identity)  # Validation only; never retain IDs in the report.
    return dict(ordinal=ordinal, http_status=reply.status, wire_contract=status)


def listener_closed(port):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as client:
        client.settimeout(.05)
        return client.connect_ex(("127.0.0.1", port)) == errno.ECONNREFUSED


def read_idle_close(raw, timeout):
    if raw is None:
        return False
    with selectors.DefaultSelector() as event:
        event.register(raw, selectors.EVENT_READ)
        if not event.select(timeout):
            return False
        try:
            return raw.recv(1, socket.MSG_DONTWAIT) == b""
        except (ConnectionResetError, BrokenPipeError):
            return True


def collect(binary, image, commit=None):
    report = dict(profile=PROFILE, target_commit=commit, host_sha256=sha(binary), image_sha256=sha(image),
                  mode="experimental-prepared-app", destination="owned-ipv4-loopback",
                  telemetry_not_supported=list(UNSUPPORTED), production_qualified=False, probes=[], workers=[])
    begin = time.monotonic_ns()
    observed = {}
    conn = None
    with tempfile.TemporaryFile() as diagnostic:
        process = subprocess.Popen(flags("prepared", binary, image), stdout=subprocess.PIPE, stderr=diagnostic,
                                   start_new_session=True)

        def capture():
            for row in observed_children(process.pid, binary):
                entry = observed.setdefault(key(row), dict(pid=row["pid"], started_ticks=row["started_ticks"],
                                                           executable_identity=row["executable_identity"],
                                                           first_observed_ns=time.monotonic_ns() - begin))
                entry["last_observed_ns"] = time.monotonic_ns() - begin
            for worker in observed.values():
                if "reaped_observed_ns" not in worker and gone(worker):
                    worker["reaped_observed_ns"] = time.monotonic_ns() - begin
            return len(observed)

        try:
            startup = ready(process, "prepared", begin)
            report["startup_state"] = startup["state"]
            if startup["state"] != "ready":
                return report
            port = startup["port"]
            report["ready_ns"] = startup["ready_ns"]
            report["host_pid"] = process.pid
            report["host_generation"] = (proc_identity(process.pid) or {}).get("started_ticks")
            capture()
            ids = set()
            for ordinal in range(MAX_PROBES):
                if conn is None:
                    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=.5)
                try:
                    result = probe(conn, ordinal, ids)
                except (OSError, http.client.HTTPException) as error:
                    result = dict(ordinal=ordinal, http_status=None, wire_contract="transport_error",
                                  diagnostic_kind=type(error).__name__)
                    conn.close()
                    conn = None
                result["completed_ns"] = time.monotonic_ns() - begin
                report["probes"].append(result)
                if result["wire_contract"] == "ok":
                    report.setdefault("first_valid_response_ns", result["completed_ns"])
                capture()
                if (len(observed) >= 2 and any("reaped_observed_ns" in w for w in observed.values())
                        and result["wire_contract"] == "ok" and conn.sock is not None):
                    break

            report["pre_shutdown_workers_observed"] = len(observed)
            report["pre_shutdown_rotations_visible"] = sum("reaped_observed_ns" in w for w in observed.values())
            report["shutdown_signal_ns"] = time.monotonic_ns() - begin
            process.send_signal(signal.SIGTERM)
            report["idle_connection_closed"] = read_idle_close(conn.sock if conn else None, 2)
            try:
                report["host_exit_status"] = process.wait(timeout=3)
                report["host_exit_observed_ns"] = time.monotonic_ns() - begin
            except subprocess.TimeoutExpired:
                report["host_exit_status"] = None
            report["listener_withdrawn_after_signal"] = listener_closed(port)
            session = subprocess.run(["ps", "-s", str(process.pid), "-o", "pid="], capture_output=True,
                                     text=True, timeout=.5, check=False)
            report["isolated_session_empty_after_exit"] = session.returncode == 1 and not session.stdout.strip()
            report["all_observed_workers_reaped"] = waits_until(
                lambda: all(gone(worker) for worker in observed.values()), 1)
            capture()
            report["workers"] = list(observed.values())
        finally:
            if conn:
                conn.close()
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait(timeout=2)
            process.stdout.close()
            report["unchanged_artifacts"] = (report["host_sha256"] == sha(binary) and
                                               report["image_sha256"] == sha(image))
            report["request_counts"] = {
                "issued": len(report["probes"]),
                "valid": sum(row["wire_contract"] == "ok" for row in report["probes"]),
                "explicit_overload_responses": sum(row["http_status"] == 503 for row in report["probes"]),
                "failed_other": sum(row["wire_contract"] != "ok" and row["http_status"] != 503
                                    for row in report["probes"]),
            }
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", type=Path, required=True)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--commit", help="claim only when independently bound to this exact build")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--confirm-owned-loopback", action="store_true", required=True)
    args = parser.parse_args()
    if args.commit is not None and not re.fullmatch("[a-f0-9]{40}", args.commit):
        parser.error("commit must be a full exact Git SHA")
    if args.output.exists():
        parser.error("a fresh report path is required")
    report = collect(args.host.resolve(), args.image.resolve(), args.commit)
    report["observed_lifecycle_checks_pass"] = acceptable(report)
    fd = os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as output:
        json.dump(report, output, indent=2)
        output.write("\n")
    print(json.dumps(dict(observed_lifecycle_checks_pass=report["observed_lifecycle_checks_pass"],
                          requests=report.get("request_counts"), production_qualified=False)))
    return int(not report["observed_lifecycle_checks_pass"])


if __name__ == "__main__":
    raise SystemExit(main())
