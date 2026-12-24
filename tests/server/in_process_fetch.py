#!/usr/bin/env python3
"""Outbound fetches of concurrent in-process requests (docs/runtime/ServerHost.md).

Each request has a budget of 16 overlapping fetches of its own, as in a
worker process: requests that run at once do not use up each other's, the
17th of one request answers Busy, and a request that ends with fetches in
flight leaves none to the next request of its slot.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import platform
import socket
import struct
import subprocess
import sys
import threading
import time

import server_host_test
from server_host_test import Host, check, metric, request

LIMIT = 16
# Every step below ends by itself; the bound only keeps a failure short.
PATIENCE = 60 if os.environ.get("NEURA_TEST_SANITIZERS") == "1" else 20


class Origin:
    """Answers `/echo?x` with x at once, `/hold...?x` with x once `count` such
    fetches have arrived since the last `expect(count)`, `/slow?x` with x once
    all but one of them have and a moment has passed, and `/stall?x` never: it
    waits for the client to close. After `expect(count, release=False)` the
    held answers also wait for `release()`. What was held for too long is
    answered `late`. `peak` has the largest number of unanswered fetches of
    each `/hold...` path."""

    def __init__(self):
        self.listener = socket.create_server(("127.0.0.1", 0), backlog=512)
        self.url = f"http://127.0.0.1:{self.listener.getsockname()[1]}"
        self.changed = threading.Condition()
        self.arrived = self.wanted = self.stalled = 0
        self.closed = False
        self.released = True
        self.open, self.peak = {}, {}
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                connection, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(connection,), daemon=True).start()

    def serve(self, connection):
        with connection:
            head = b""
            while b"\r\n\r\n" not in head:
                try:
                    piece = connection.recv(4096)
                except OSError:
                    return
                if not piece:
                    return
                head += piece
            path, _, query = head.split(b" ", 2)[1].partition(b"?")
            if path == b"/stall":
                with self.changed:
                    self.stalled += 1
                    self.changed.notify_all()
                try:
                    connection.recv(1)
                except OSError:
                    pass
                with self.changed:
                    self.stalled -= 1
                    self.changed.notify_all()
                return
            if path.startswith(b"/hold"):
                name = path.decode()
                with self.changed:
                    self.arrived += 1
                    self.open[name] = self.open.get(name, 0) + 1
                    self.peak[name] = max(self.peak.get(name, 0), self.open[name])
                    self.changed.notify_all()
                    if not self.changed.wait_for(
                            lambda: self.closed or (self.released and self.arrived >= self.wanted), PATIENCE / 2):
                        query = b"late"
                    self.open[name] -= 1
            if path == b"/slow":
                with self.changed:
                    self.changed.wait_for(lambda: self.closed or self.arrived >= self.wanted - 1, PATIENCE / 2)
                time.sleep(0.1)  # The run waits for all of its fetches by now.
            try:
                connection.sendall(b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: %d\r\n\r\n%s"
                                   % (len(query), query))
            except OSError:
                pass

    def expect(self, count, release=True):
        with self.changed:
            self.arrived, self.wanted, self.released = 0, count, release
            self.peak.clear()

    def release(self):
        with self.changed:
            self.released = True
            self.changed.notify_all()

    def wait_stalled(self, count):
        with self.changed:
            return self.changed.wait_for(lambda: self.stalled == count, PATIENCE)

    def close(self):
        with self.changed:
            self.closed = True
            self.changed.notify_all()
        self.listener.close()


def answer(host, target):
    status, _, body = request(host.port, "GET", target, timeout=PATIENCE)
    return status, body.decode(errors="replace")


def start(args, image, origin, *options, workers):
    return Host(args, image, "--allow-http-client=" + origin.url, "--config", "fetch.origin=" + origin.url,
                "--no-startup-check", "--max-workers", str(workers), "--max-client-workers", str(workers), *options)


def test_budgets(args, image, origin, *options):
    name = " ".join(options)
    host = start(args, image, origin, *options, workers=8)
    try:
        # No fetch is answered before all of them are in flight, so all 24,
        # and then all 64, overlap.
        for requests, each in ((8, 3), (4, LIMIT)):
            origin.expect(requests * each)
            with ThreadPoolExecutor(requests) as clients:
                answers = list(clients.map(lambda _: answer(host, f"/hold?{each}"), range(requests)))
            check(answers == [(200, f"own {each} busy 0 other 0")] * requests,
                  f"{name}: {requests} requests with {each} fetches each: {answers}")
        # The limit of one request stays, also while others run. The origin
        # holds its answers until each program has logged its refusal, so
        # that no fetch ends before the last one has started.
        paths = [f"/hold/{index}" for index in range(3)]
        origin.expect(3 * LIMIT, release=False)
        with ThreadPoolExecutor(3) as clients:
            pending = [clients.submit(answer, host, f"{path}?{LIMIT + 1}") for path in paths]
            until = time.monotonic() + PATIENCE / 2
            while time.monotonic() < until and not all(f'"refused {path}"' in host.stderr() for path in paths):
                time.sleep(0.02)
            origin.release()
            answers = [each.result() for each in pending]
        check(answers == [(200, f"own {LIMIT} busy 1 other 0")] * 3,
              f"{name}: requests with {LIMIT + 1} fetches each: {answers}")
        check(origin.peak == dict.fromkeys(paths, LIMIT), f"{name}: unanswered fetches of each request: {origin.peak}")
        check(answer(host, f"/echo?{LIMIT}") == (200, f"own {LIMIT} busy 0 other 0"), f"{name}: after a refusal")
    finally:
        host.stop()


def test_slot_reuse(args, image, origin, *options):
    """One slot, whose request ends at its deadline or with its client while
    it has every fetch in flight. The next request has the whole budget at
    once and only answers of its own."""
    name = " ".join(options)
    host = start(args, image, origin, "--request-timeout", "2", *options, workers=1)
    try:
        for end in ("deadline", "client", "deadline"):
            if end == "deadline":
                check(answer(host, f"/stall?{LIMIT}")[0] == 504, f"{name}: a request past its deadline")
            else:
                with socket.create_connection(("127.0.0.1", host.port), timeout=PATIENCE) as client:
                    client.sendall(f"GET /stall?{LIMIT} HTTP/1.1\r\nHost: 127.0.0.1:{host.port}\r\n\r\n".encode())
                    check(origin.wait_stalled(LIMIT), f"{name}: the fetches of the request to abandon")
                # Over HTTP/1.1 the host may see this only at the deadline.
                check(origin.wait_stalled(0), f"{name}: fetches of an abandoned request")
            origin.expect(LIMIT)
            reply = answer(host, f"/hold?{LIMIT}")
            check(reply == (200, f"own {LIMIT} busy 0 other 0"), f"{name}: the request after a {end}: {reply}")
            check(origin.wait_stalled(0), f"{name}: fetches left after a {end}: {origin.stalled}")
    finally:
        started = time.monotonic()
        host.stop()
        check(time.monotonic() - started < PATIENCE / 2, f"{name}: a slow stop")


def test_loop_waits(args, image, origin):
    """One event loop serves requests that all wait for their fetches at once,
    without a thread for each, and others meanwhile."""
    options = ("--isolation=in-process", "--scheduler=reference", "--in-process-executors", "1")
    host = start(args, image, origin, "--admin-listen", "127.0.0.1:0", *options, workers=40)
    try:
        origin.expect(32 * 3 + 1)
        with ThreadPoolExecutor(32) as clients:
            waiting = [clients.submit(answer, host, "/hold?3") for _ in range(32)]
            with origin.changed:
                check(origin.changed.wait_for(lambda: origin.arrived == 32 * 3, PATIENCE),
                      f"loop waits: {origin.arrived} fetches arrived")
            check(answer(host, "/echo?2") == (200, "own 2 busy 0 other 0"), "loop waits: a request beside those")
            admin = host.ports["admin"]
            handoffs = metric(admin, 'neura_inproc_executor_handoffs_total{cause="wait"}')
            suspensions = metric(admin, "neura_inproc_executor_suspensions_total")
            check(answer(host, "/hold?1") == (200, "own 1 busy 0 other 0"), "loop waits: the last fetch")
            answers = [one.result() for one in waiting]
        check(answers == [(200, "own 3 busy 0 other 0")] * 32, f"loop waits: {answers}")
        if platform.machine() == "x86_64":  # Elsewhere a request has no stack of its own.
            check(handoffs == 0 and suspensions >= 32,
                  f"loop waits: {handoffs} loops given away, {suspensions} waits without a thread")
    finally:
        host.stop()
    # Exchanges with a thread, as TLS needs, here to a port where nothing
    # listens: the run keeps its own thread, and each ends with its failure.
    closed = socket.socket()
    closed.bind(("127.0.0.1", 0))
    secure = f"https://127.0.0.1:{closed.getsockname()[1]}"
    host = Host(args, image, "--allow-http-client=" + secure, "--config", "fetch.origin=" + secure,
                "--no-startup-check", *options)
    try:
        with ThreadPoolExecutor(4) as clients:
            answers = list(clients.map(lambda _: answer(host, "/echo?3"), range(8)))
        check(answers == [(200, "own 0 busy 0 other 3")] * 8, f"loop waits: exchanges with threads: {answers}")
    finally:
        host.stop()
        closed.close()


def test_loop_order(args, image, origin):
    """What ends a wait on an event loop: the limit of a fetch whose origin is
    silent, long before the request's, and the answer to the last of several
    fetches while the others are held."""
    options = ("--isolation=in-process", "--scheduler=reference", "--in-process-executors", "1")
    host = start(args, image, origin, "--request-timeout", str(PATIENCE), *options, workers=2)
    try:
        started = time.monotonic()
        reply = answer(host, "/brief")
        check(reply == (200, "timed out"), f"loop order: a fetch past its limit: {reply}")
        check(time.monotonic() - started < PATIENCE / 2, "loop order: the limit of a fetch ended the wait late")
        for held in (1, 3):
            origin.expect(held + 1)
            reply = answer(host, f"/last?{held}")
            check(reply == (200, f"first {held} released 0"), f"loop order: the last of {held + 1} fetches: {reply}")
    finally:
        host.stop()


def test_refused(args, image, *options):
    """A port where nothing listens: the server cannot have acted, so the
    failure is the refusal and not an unknown outcome."""
    closed = socket.socket()
    closed.bind(("127.0.0.1", 0))
    url = f"http://127.0.0.1:{closed.getsockname()[1]}"
    host = Host(args, image, "--allow-http-client=" + url, "--config", "fetch.origin=" + url,
                "--no-startup-check", *options)
    try:
        reply = answer(host, "/brief")
        check(reply[0] == 200 and "ConnectionRefused" in reply[1], f"{' '.join(options)}: a refused connection: {reply}")
    finally:
        host.stop()
        closed.close()


def frame(kind, flags, stream, body=b""):
    return struct.pack(">I", len(body))[1:] + bytes([kind, flags]) + struct.pack(">I", stream) + body


def test_reset_stream(args, image, origin, *options):
    """The client resets the stream of a request that waits for its fetches,
    long before the request's deadline: they end soon, and their slot is free."""
    name = " ".join(options)
    host = start(args, image, origin, "--h2c", "--request-timeout", "30", *options, workers=1)
    try:
        fields = [(b":method", b"GET"), (b":scheme", b"http"), (b":authority", b"localhost"), (b":path", b"/stall?2")]
        head = b"".join(b"\0" + bytes([len(key)]) + key + bytes([len(value)]) + value for key, value in fields)
        with socket.create_connection(("127.0.0.1", host.port), timeout=PATIENCE) as client:
            client.sendall(b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" + frame(4, 0, 0) + frame(1, 5, 1, head))
            check(origin.wait_stalled(2), f"{name}: the fetches of the request to reset")
            time.sleep(0.1)  # The run waits by now.
            client.sendall(frame(4, 1, 0) + frame(3, 0, 1, struct.pack(">I", 8)))
            started = time.monotonic()
            check(origin.wait_stalled(0) and time.monotonic() - started < PATIENCE / 4,
                  f"{name}: fetches of a reset stream after {time.monotonic() - started:.1f} s")
        check(answer(host, "/echo?1") == (200, "own 1 busy 0 other 0"), f"{name}: the request after a reset stream")
    finally:
        host.stop()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--http2", action="store_true", help="the host speaks HTTP/2")
    args = parser.parse_args()
    os.makedirs(args.work, exist_ok=True)
    image = Path(args.work) / "fetch-server.nvr"
    subprocess.run([args.neura, "build", str(Path(args.source) / "tests/server/fixtures/fetch-server.nra"),
                    "-o", str(image)], check=True, timeout=300)
    origin = Origin()
    try:
        for scheduler in ("reference", "parallel"):
            for isolation in ("in-process", "process"):
                options = (f"--isolation={isolation}", f"--scheduler={scheduler}")
                print("--", *options, flush=True)
                test_budgets(args, image, origin, *options)
                test_slot_reuse(args, image, origin, *options)
        for scheduler in ("reference", "parallel"):
            options = ("--isolation=in-process", f"--scheduler={scheduler}", "--in-process-executors", "2")
            print("--", *options, flush=True)
            test_budgets(args, image, origin, *options)
            test_slot_reuse(args, image, origin, *options)
        test_loop_waits(args, image, origin)
        test_loop_order(args, image, origin)
        for options in (("--isolation=process",), ("--isolation=in-process",),
                        ("--isolation=in-process", "--in-process-executors", "1")):
            test_refused(args, image, *options)
        # The reference scheduler sees a cancel while it waits only at the deadline.
        if args.http2:
            test_reset_stream(args, image, origin, "--isolation=in-process", "--scheduler=parallel")
    finally:
        origin.close()
    if server_host_test.FAILURES:
        print(f"{len(server_host_test.FAILURES)} failure(s)")
        return 1
    print("all in-process fetch checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
