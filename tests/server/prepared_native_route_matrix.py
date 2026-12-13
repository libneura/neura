#!/usr/bin/env python3
"""Verify the real prepared loopback route keeps the native provider gate out.

The opt-in route has no native-gate FD. Stale or late native packets are
therefore deliberately not injected into it. The separate native gate
fixture covers those transitions; this test checks actual admission and
normal host I/O/rollover, not a mock channel or an alternate server.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import hashlib
import http.client
import os
from pathlib import Path
import queue
import re
import select
import signal
import socket
import subprocess
import threading
import time

from prepared_app_host import worker_of as prepared_worker_pid


def command(host, image):
    pin = hashlib.sha256(image.read_bytes()).hexdigest()
    return [host, "--experimental-prepared-app", pin, "--listen", "127.0.0.1:0",
            "--max-in-flight", "3", "--request-timeout", "3", "--drain-timeout", "2", str(image)]


def reject_network_image(host, compiler, template, work):
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        probe.listen(1)
        source = work / "prepared-network-denied.nra"
        source.write_text(template.read_text().replace("@PROBE_PORT@", str(probe.getsockname()[1])))
        image = work / "prepared-network-denied.nvr"
        subprocess.run([compiler, "build", str(source), "-o", str(image)], check=True, timeout=35)

        refused = subprocess.run(command(host, image), capture_output=True, text=True, timeout=8)
        assert refused.returncode != 0 and "listening" not in refused.stdout and "ready" not in refused.stdout, (
            "exact-digest App with native network import reached listener readiness", refused.stdout, refused.stderr)
        assert not select.select([probe], [], [], 0)[0], "the rejected App ran its local network probe"


def process_identity(pid):
    try:
        fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
        return int(fields[1]), int(fields[19]), fields[0]
    except (OSError, ValueError, IndexError):
        return None


def worker_of(host_pid, previous=None):
    until = time.monotonic() + 4
    while time.monotonic() < until:
        pid = prepared_worker_pid(host_pid)
        info = process_identity(pid)
        if info and info[0] == host_pid and info[2] != "Z" and (pid, info[1]) != previous:
            return pid, info[1]
        time.sleep(0.01)
    raise RuntimeError("no live replacement for the exact prepared worker")


def check_confined(host_pid, worker_pid):
    def protections(pid):
        result = {}
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            key, _, value = line.partition(":")
            if key in {"NoNewPrivs", "Seccomp", "Seccomp_filters"}:
                result[key] = int(value)
        return result

    worker = protections(worker_pid)
    host = protections(host_pid)
    assert worker.get("NoNewPrivs") == 1 and worker.get("Seccomp") == 2, worker
    if "Seccomp_filters" in host and "Seccomp_filters" in worker:
        assert worker["Seccomp_filters"] > host["Seccomp_filters"], (host, worker)


def assert_reaped(identity, timeout=3):
    pid, start = identity
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        info = process_identity(pid)
        if info is None or info[1] != start:
            return
        time.sleep(0.01)
    raise RuntimeError(f"prepared worker {pid} was not reaped (including zombie check)")


@contextmanager
def running_host(host, image, work):
    with (work / "prepared-native-host.stderr").open("w+") as errors:
        with subprocess.Popen(command(host, image), stdout=subprocess.PIPE, stderr=errors, text=True) as proc:
            events = queue.Queue()

            def read_output():
                for line in proc.stdout:
                    events.put(line.strip())
                events.put(None)

            reader = threading.Thread(target=read_output, daemon=True)
            reader.start()
            try:
                port = None
                until = time.monotonic() + 6
                while time.monotonic() < until:
                    try:
                        line = events.get(timeout=max(0.01, until - time.monotonic()))
                    except queue.Empty as exc:
                        errors.seek(0)
                        raise RuntimeError(f"prepared host readiness deadline expired: {errors.read()}") from exc
                    if line is None:
                        errors.seek(0)
                        raise RuntimeError(f"prepared host failed startup: {errors.read()}")
                    match = re.fullmatch(r"neura-server-host: listening on http://127\.0\.0\.1:([0-9]+)", line)
                    if match:
                        port = int(match[1])
                    if port and line.endswith("prepared App ready"):
                        break
                else:
                    raise RuntimeError("prepared host readiness deadline expired")
                yield proc, port
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=4)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait(timeout=5)
                reader.join(timeout=1)


def get(conn, query):
    conn.request("GET", f"/?{query}", headers={"Connection": "keep-alive"})
    reply = conn.getresponse()
    body = reply.read()
    assert reply.status == 200 and reply.getheader("Content-Type") == "text/plain; charset=utf-8", (
        query, reply.status, reply.getheaders(), body)
    return body


def stable_host_io(host, image, work):
    with running_host(host, image, work) as (proc, port):
        old = worker_of(proc.pid)
        check_confined(proc.pid, old[0])
        a = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        b = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        try:
            first = get(a, "request-id")
            assert re.fullmatch(rb"[0-9a-f]{16}-[0-9a-f]{8}", first), first
            socket_a = a.sock
            assert socket_a is not None, "first bounded HTTP connection was not persistent"

            # Both peers get isolated App state while using the same finite
            # prepared route. Keep one connection across worker rollover.
            with ThreadPoolExecutor(max_workers=2) as pool:
                left = pool.submit(get, a, "peer-a")
                right = pool.submit(get, b, "peer-b")
                assert left.result() == b"/peer-a"
                assert right.result() == b"/peer-b"
            # The installed supervisor rotates after eight assignments.
            # More than eight accepted replies force a true process rollover.
            for i in range(9):
                assert get(a, f"epoch-{i}") == f"/epoch-{i}".encode()
                assert a.sock is socket_a, "kept-alive HTTP owner did not span worker generations"

            fresh = worker_of(proc.pid, old)
            assert fresh != old, "normal traffic did not roll the finite worker"
            check_confined(proc.pid, fresh[0])
            assert_reaped(old)
            b.close()
            latest = get(a, "request-id")
            assert re.fullmatch(rb"[0-9a-f]{16}-[0-9a-f]{8}", latest), latest
            assert latest[:16] == first[:16] and int(latest[17:], 16) > int(first[17:], 16), (first, latest)
            assert get(a, "survivor") == b"/survivor" and a.sock is socket_a
        finally:
            a.close()
            b.close()
        proc.send_signal(signal.SIGTERM)
        assert proc.wait(timeout=5) == 0, "real prepared host failed to drain"
        assert_reaped(fresh)


def run(host, compiler, image, denied_template, work):
    work.mkdir(parents=True, exist_ok=True)
    reject_network_image(host, compiler, denied_template, work)
    stable_host_io(host, image, work)
    print("prepared opt-in rejected native App imports; stock HTTP peers and worker rollover passed")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", required=True)
    parser.add_argument("--compiler-neura", required=True)
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--denied-template", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    args = parser.parse_args()
    run(args.host, args.compiler_neura, args.image, args.denied_template, args.work)


if __name__ == "__main__":
    main()
