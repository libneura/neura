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
import socket
import subprocess
import sys
import threading
import time

import server_host_test
from server_host_test import Host, check, request

LIMIT = 16
# Every step below ends by itself; the bound only keeps a failure short.
PATIENCE = 60 if os.environ.get("NEURA_TEST_SANITIZERS") == "1" else 20


class Origin:
    """Answers `/echo?x` with x at once, `/hold?x` with x once `count` such
    fetches have arrived since the last `expect(count)`, and `/stall?x`
    never: it waits for the client to close."""

    def __init__(self):
        self.listener = socket.create_server(("127.0.0.1", 0), backlog=512)
        self.url = f"http://127.0.0.1:{self.listener.getsockname()[1]}"
        self.changed = threading.Condition()
        self.arrived = self.wanted = self.stalled = 0
        self.closed = False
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
            if path == b"/hold":
                with self.changed:
                    self.arrived += 1
                    self.changed.notify_all()
                    self.changed.wait_for(lambda: self.closed or self.arrived >= self.wanted, PATIENCE / 2)
            try:
                connection.sendall(b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: %d\r\n\r\n%s"
                                   % (len(query), query))
            except OSError:
                pass

    def expect(self, count):
        with self.changed:
            self.arrived, self.wanted = 0, count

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
        # The limit of one request stays, also while others run.
        origin.expect(3 * LIMIT)
        with ThreadPoolExecutor(3) as clients:
            answers = list(clients.map(lambda _: answer(host, f"/hold?{LIMIT + 1}"), range(3)))
        check(answers == [(200, f"own {LIMIT} busy 1 other 0")] * 3,
              f"{name}: requests with {LIMIT + 1} fetches each: {answers}")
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


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--work", required=True)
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
    finally:
        origin.close()
    if server_host_test.FAILURES:
        print(f"{len(server_host_test.FAILURES)} failure(s)")
        return 1
    print("all in-process fetch checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
