#!/usr/bin/env python3
"""Kept origin connections, an experiment of the server host that is off by
default (docs/runtime/ServerHost.md, "Kept origin connections"). Each test is
a way in which a shared connection could be noticed or go wrong."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import http.client
import os
from pathlib import Path
import socket
import subprocess
import sys
import threading
import time

import server_host_test
from server_host_test import Host, check, metric, request

SLOW = 3 if os.environ.get("NEURA_TEST_SANITIZERS") == "1" else 1
PATIENCE = 20 * SLOW
IDLE_TIME = 4  # OriginConnections::Limits::idle_time


class Origin:
    """An HTTP/1.1 origin that keeps its connections. `seen` has, for each
    connection, the requests that came over it as (method, target, fields).
    The path of a request says how it is answered:
      /plain, /chunked  200 with the query as the body
      /slow             the same after 0.2 s
      /says-close       with `Connection: close`, but the connection stays open
      /http10           as HTTP/1.0
      /to-end           without a length, up to the end of the connection
      /no-content       204
      /login            401 with a challenge
      /refuses          401 without one
      /challenges       200 with one
      /extra            with bytes after the answer, in the same segment
      /later            with bytes after the answer, 0.1 s later
      /soon-closes      and the connection closes 0.05 s later
      /then-closes      and the connection closes without a word
      /drops            the connection closes without an answer, unless the
                        request is its first
      /drops-always     without an answer
      /cuts             half a head and the end, unless the request is its first
      /silent           never"""

    def __init__(self):
        self.listener = socket.create_server(("127.0.0.1", 0), backlog=512)
        self.port = self.listener.getsockname()[1]
        self.url = f"http://127.0.0.1:{self.port}"
        self.changed = threading.Condition()
        self.seen = []
        self.open = 0
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                connection, _ = self.listener.accept()
            except OSError:
                return
            connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            with self.changed:
                requests = []
                self.seen.append(requests)
                self.open += 1
            threading.Thread(target=self.serve, args=(connection, requests), daemon=True).start()

    def serve(self, connection, requests):
        try:
            with connection:
                while self.answer(connection, requests):
                    pass
        except OSError:
            pass
        with self.changed:
            self.open -= 1
            self.changed.notify_all()

    def answer(self, connection, requests):
        head = b""
        while b"\r\n\r\n" not in head:
            piece = connection.recv(4096)
            if not piece:
                return False
            head += piece
        head, _, body = head.partition(b"\r\n\r\n")
        first, *lines = head.decode().split("\r\n")
        method, target, _ = first.split(" ")
        fields = {name.lower(): value.strip() for name, _, value in (line.partition(":") for line in lines)}
        while len(body) < int(fields.get("content-length", 0)):
            body += connection.recv(4096)
        with self.changed:
            again = bool(requests)
            requests.append((method, target, fields))
        path, _, query = target.partition("?")
        text = query.encode()
        length = b"Content-Length: %d\r\n" % len(text)
        ends = fields.get("connection") == "close"
        if path == "/chunked":
            connection.sendall(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n%x\r\n%s\r\n0\r\n\r\n" % (len(text), text))
        elif path == "/slow":
            time.sleep(0.2)
            connection.sendall(b"HTTP/1.1 200 OK\r\n" + length + b"\r\n" + text)
        elif path == "/says-close":
            connection.sendall(b"HTTP/1.1 200 OK\r\nConnection: close\r\n" + length + b"\r\n" + text)
        elif path == "/http10":
            connection.sendall(b"HTTP/1.0 200 OK\r\nConnection: keep-alive\r\n" + length + b"\r\n" + text)
        elif path == "/to-end":
            connection.sendall(b"HTTP/1.1 200 OK\r\n\r\n" + text)
            return False
        elif path == "/no-content":
            connection.sendall(b"HTTP/1.1 204 No Content\r\n\r\n")
        elif path in ("/login", "/refuses", "/challenges"):
            status = b"200 OK" if path == "/challenges" else b"401 Unauthorized"
            challenge = b"" if path == "/refuses" else b"WWW-Authenticate: Negotiate\r\n"
            connection.sendall(b"HTTP/1.1 " + status + b"\r\n" + challenge + length + b"\r\n" + text)
        elif path == "/extra":
            other = b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nother"
            connection.sendall(b"HTTP/1.1 200 OK\r\n" + length + b"\r\n" + text + other)
        elif path == "/later":
            connection.sendall(b"HTTP/1.1 200 OK\r\n" + length + b"\r\n" + text)
            time.sleep(0.1)
            connection.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nother")
        elif path == "/soon-closes":
            connection.sendall(b"HTTP/1.1 200 OK\r\n" + length + b"\r\n" + text)
            time.sleep(0.05)
            return False
        elif path == "/then-closes":
            connection.sendall(b"HTTP/1.1 200 OK\r\n" + length + b"\r\n" + text)
            return False
        elif path == "/drops-always" or (path == "/drops" and again):
            return False
        elif path == "/cuts" and again:
            connection.sendall(b"HTTP/1.1 200 OK\r\nConte")
            return False
        elif path == "/silent":
            connection.recv(1)
            return False
        else:
            connection.sendall(b"HTTP/1.1 200 OK\r\n" + length + b"\r\n" + text)
        return not ends

    def begin(self):
        """Forgets what came so far; connections that are open stay."""
        with self.changed:
            self.seen = []

    def connections(self):
        """How many requests each new connection has carried."""
        with self.changed:
            return [len(requests) for requests in self.seen]

    def targets(self):
        with self.changed:
            return [target for requests in self.seen for _, target, _ in requests]

    def wait_open(self, count, patience=PATIENCE):
        with self.changed:
            return self.changed.wait_for(lambda: self.open == count, patience)


class Service:
    def __init__(self, args, image, origin, *options, keep=64, grants=(), isolation="in-process"):
        self.origin = origin
        origin.wait_open(0)
        origin.begin()
        kept = [f"--experimental-origin-connections={keep}"] if keep is not None else []
        self.host = Host(args, image, "--allow-http-client=" + ",".join((origin.url, *grants)), "--no-startup-check",
                         f"--isolation={isolation}", "--admin-listen", "127.0.0.1:0", *kept, *options)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.host.stop()

    def fetch(self, *fetches, path="/each"):
        """The answers to `METHOD path[ field]` fetches of one request."""
        listed = []
        for one in fetches:
            method, target, *field = one.split(" ")
            url = target if target.startswith("http") else self.origin.url + target
            listed.append(",".join((method, url, *field)))
        status, _, body = request(self.host.port, "GET", path + "?" + ";".join(listed), timeout=PATIENCE)
        return body.decode().split(";") if status == 200 else [status]

    def count(self, use):
        return metric(self.host.ports["admin"], f'neura_inproc_origin_connections_total{{use="{use}"}}')

    def idle(self):
        return metric(self.host.ports["admin"], "neura_inproc_origin_connections_idle")


def test_off(args, image, origin):
    """Without the option, and in a worker process, every fetch has its own
    connection and says that it ends."""
    for isolation in ("in-process", "process"):
        with Service(args, image, origin, keep=None, isolation=isolation) as service:
            for _ in range(3):
                check(service.fetch("GET /plain?a") == ["200 a"], f"off, {isolation}: an answer")
            check(origin.connections() == [1, 1, 1], f"off, {isolation}: {origin.connections()}")
            check(all(fields.get("connection") == "close" for requests in origin.seen for _, _, fields in requests),
                  f"off, {isolation}: a request without Connection: close")


def test_refused_with_processes(args, image):
    result = subprocess.run([args.host, "--listen", "127.0.0.1:0", "--isolation=process",
                             "--experimental-origin-connections=8", str(image)], capture_output=True, text=True, timeout=60)
    check(result.returncode != 0 and "requires --isolation=in-process" in result.stderr, f"processes: {result}")


def test_shared(args, image, origin, *options):
    """The origin sees one connection for the fetches of several requests."""
    name = "shared " + " ".join(options)
    with Service(args, image, origin, *options) as service:
        for index in range(5):
            check(service.fetch(f"GET /plain?{index}", f"GET /chunked?{index}") == [f"200 {index}"] * 2, f"{name}: answers")
        check(origin.connections() == [10], f"{name}: {origin.connections()}")
        check("connection" not in origin.seen[0][0][2], f"{name}: the fields of a request that shares")
        check((service.count("opened"), service.count("reused"), service.idle()) == (1, 9, 1), f"{name}: the metrics")
        check(origin.open == 1, f"{name}: the idle connection")
    check(origin.wait_open(0), f"{name}: a connection outlives the host")


def test_not_shared(args, image, origin):
    """What does not leave its connection to others, or does not take one."""
    with Service(args, image, origin) as service:
        answers = {"/says-close": "200 x", "/http10": "200 x", "/to-end": "200 x", "/no-content": "204 ", "/login": "401 x",
                   "/refuses": "401 x", "/challenges": "200 x",
                   "/extra": "200 x", "/then-closes": "200 x"}
        for path, expected in answers.items():
            origin.begin()
            reply = service.fetch(f"GET {path}?x")
            check(reply == [expected], f"not shared: {path}: {reply}")
            # Sooner than an idle connection would end.
            check(origin.wait_open(0, IDLE_TIME / 2), f"not shared: the connection of {path} stays")
            check(service.fetch("GET /plain?own") == ["200 own"], f"not shared: the answer after {path}")
            check(origin.connections() == [1, 1], f"not shared: {path}: {origin.connections()}")
            service.fetch("GET /says-close?end")  # Takes the idle one along.
        # Requests that say who asks, may have an effect or carry a body.
        check(service.fetch("GET /plain?first") == ["200 first"], "not shared: the first")
        for one in ("GET /plain?x authorization", "GET /plain?x cookie", "GET /plain?x x-request-id",
                    "GET /plain?x x-api-key", "POST /plain?x", "PUT /plain?x", "DELETE /plain?x", "HEAD /plain?x"):
            origin.begin()
            service.fetch(one)
            if origin.connections() != [1]:
                check(False, f"not shared: {one}: {origin.connections()}")
                continue
            check(origin.seen[0][0][2].get("connection") == "close", f"not shared: {one} says that it ends")
            check(service.idle() == 1, f"not shared: {one} left or took a connection")
        origin.begin()
        check(service.fetch("GET /plain?x accept-language") == ["200 x"], "not shared: a harmless field")
        check(origin.connections() == [], "not shared: a harmless field had its own connection")


def test_late_bytes(args, image, origin):
    """Bytes that arrive while a connection is idle are never an answer."""
    with Service(args, image, origin) as service:
        check(service.fetch("GET /later?x") == ["200 x"], "late bytes: the answer")
        time.sleep(0.5)
        check(service.fetch("GET /plain?own") == ["200 own"], "late bytes: the answer after them")
        check(origin.connections() == [1, 1], f"late bytes: {origin.connections()}")


def test_late_reports(args, image, origin):
    """An event loop can still watch a connection whose request is over. What
    it reports then, here the end of the connection, is for nobody: neither
    while the client's connection is idle nor during its next request."""
    with Service(args, image, origin, "--in-process-executors", "1") as service:
        client = http.client.HTTPConnection("127.0.0.1", service.host.port, timeout=PATIENCE)
        try:
            for index in range(60):
                for path, pause in (("/soon-closes", 0.1 * (index % 2)), ("/slow", 0)):
                    client.request("GET", "/all?" + ";".join(f"GET,{origin.url}{path}?{index}.{part}" for part in range(12)))
                    body = client.getresponse().read().decode()
                    check(body == ";".join(f"200 {index}.{part}" for part in range(12)), f"late reports: {path}: {body}")
                    time.sleep(pause)
        except OSError as problem:
            check(False, f"late reports: {problem!r}")
        finally:
            client.close()


def test_stale(args, image, origin):
    """An origin that ends a kept connection: the GET goes out once more, on a
    new one, unless a part of its answer had come."""
    with Service(args, image, origin) as service:
        check(service.fetch("GET /plain?a", "GET /drops?b") == ["200 a", "200 b"], "stale: the second try")
        check(origin.targets() == ["/plain?a", "/drops?b", "/drops?b"], f"stale: the origin saw {origin.targets()}")
        check(origin.connections() == [2, 1], f"stale: {origin.connections()}")
        check(service.count("retried") == 1, "stale: the metric")
        origin.begin()
        reply = service.fetch("GET /drops-always?c")
        check(reply == ["unknown"], f"stale: an origin that never answers: {reply}")
        check(origin.targets().count("/drops-always?c") <= 2, f"stale: more than one retry: {origin.targets()}")
        service.fetch("GET /plain?d")
        origin.begin()
        reply = service.fetch("GET /cuts?e")
        check(reply == ["unknown"], f"stale: half an answer: {reply}")
        check(origin.targets() == [], f"stale: a retry after half an answer: {origin.targets()}")


def test_time_limit(args, image, origin):
    """A fetch past its limit ends its connection, kept or new."""
    with Service(args, image, origin) as service:
        started = time.monotonic()
        reply = service.fetch("GET /plain?a", "GET /silent?b", "GET /plain?c")
        check(reply == ["200 a", "timed out", "200 c"], f"time limit: {reply}")
        check(1.4 <= time.monotonic() - started < PATIENCE / 2, "time limit: when it ended")
        check(origin.connections() == [2, 1], f"time limit: {origin.connections()}")
        check(origin.wait_open(1), "time limit: the connection past its limit stays")


def test_idle_limits(args, image, origin):
    """Limits in number and time; the latter without any further request."""
    with Service(args, image, origin, keep=2) as service:
        reply = service.fetch(*[f"GET /slow?{index}" for index in range(6)], path="/all")
        check(reply == [f"200 {index}" for index in range(6)], f"idle limits: {reply}")
        check(len(origin.connections()) == 6 and origin.wait_open(2, 2 * SLOW), f"idle limits: {origin.open} open of 6")
        started = time.monotonic()
        check(origin.wait_open(0, 3 * IDLE_TIME), "idle limits: an idle connection stays")
        check(time.monotonic() - started > IDLE_TIME / 2, "idle limits: they ended too early")
        check(service.idle() == 0, "idle limits: the metric")
        check(service.fetch("GET /plain?x") == ["200 x"], "idle limits: a fetch after them")


def test_budget(args, image, origin, *options):
    """Each request still has 16 overlapping fetches of its own, however many
    connections are idle, and a request beside it as many."""
    name = "budget " + " ".join(options)
    with Service(args, image, origin, *options) as service:
        for _ in range(2):  # The second time over kept connections.
            with ThreadPoolExecutor(2) as clients:
                for reply in clients.map(lambda _: service.fetch(*["GET /slow?x"] * 17, path="/all"), range(2)):
                    check((reply.count("200 x"), reply.count("busy")) == (16, 1), f"{name}: {reply}")
        check(service.count("reused") > 0, f"{name}: no connection was kept")


def test_origins(args, image, origin):
    """An idle connection gives no access: the origin of every fetch is
    checked, and each spelling of a host has connections of its own."""
    other = Origin()
    try:
        with Service(args, image, origin, grants=(f"http://localhost:{origin.port}",)) as service:
            check(service.fetch("GET /plain?a", f"GET {other.url}/plain?b") == ["200 a", "denied"], "origins: another port")
            check(other.connections() == [], "origins: a connection to an origin that is not allowed")
            check(service.fetch(f"GET http://localhost:{origin.port}/plain?c") == ["200 c"], "origins: another name")
            check(origin.connections() == [1, 1], f"origins: {origin.connections()}")
            hosts = [requests[0][2]["host"] for requests in origin.seen]
            check(hosts == [f"127.0.0.1:{origin.port}", f"localhost:{origin.port}"], f"origins: {hosts}")
        with Service(args, image, origin) as service:
            check(service.fetch("GET /plain?a", f"GET http://localhost:{origin.port}/plain?b") == ["200 a", "denied"],
                  "origins: a name that is not allowed for an address that is")
    finally:
        other.listener.close()


def test_many(args, image, origin, *options):
    """Overlapping requests: every fetch gets its own answer."""
    name = "many " + " ".join(options)
    with Service(args, image, origin, "--max-workers", "16", "--max-client-workers", "16", *options) as service:
        def one(index):
            wanted = [f"{index}.{part}" for part in range(4)]
            paths = ("/plain", "/chunked", "/drops", "/then-closes")
            return service.fetch(*[f"GET {path}?{value}" for path, value in zip(paths, wanted)], path="/all") == \
                [f"200 {value}" for value in wanted]
        with ThreadPoolExecutor(16) as clients:
            right = sum(clients.map(one, range(400)))
        check(right == 400, f"{name}: {right} of 400 requests with their own answers")
        check(service.count("reused") > 400, f"{name}: {service.count('reused')} fetches shared a connection")
    check(origin.wait_open(0), f"{name}: connections outlive the host")


def test_record(args, image, origin, work):
    """A recorded request has connections of its own."""
    traces = Path(work) / "traces"
    traces.mkdir(exist_ok=True)
    with Service(args, image, origin, "--record-dir", str(traces)) as service:
        for _ in range(2):
            check(service.fetch("GET /plain?a", "GET /plain?b") == ["200 a", "200 b"], "record: answers")
        check(origin.connections() == [1] * 4, f"record: {origin.connections()}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--work", required=True)
    args = parser.parse_args()
    os.makedirs(args.work, exist_ok=True)
    image = Path(args.work) / "origin-connections.nvr"
    subprocess.run([args.neura, "build", str(Path(args.source) / "tests/server/fixtures/origin-connections.nra"),
                    "-o", str(image)], check=True, timeout=300)
    origin = Origin()
    loop = ("--scheduler=reference", "--in-process-executors", "2")
    test_off(args, image, origin)
    test_refused_with_processes(args, image)
    for options in ((), loop, ("--scheduler=parallel",)):
        test_shared(args, image, origin, *options)
        test_many(args, image, origin, *options)
        test_budget(args, image, origin, *options)
    for test in (test_not_shared, test_late_bytes, test_late_reports, test_stale, test_time_limit, test_idle_limits,
                 test_origins):
        test(args, image, origin)
    test_record(args, image, origin, args.work)
    if server_host_test.FAILURES:
        print(f"{len(server_host_test.FAILURES)} failure(s)")
        return 1
    print("all origin connection checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
