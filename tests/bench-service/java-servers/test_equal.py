#!/usr/bin/env python3
"""Helidon and Jetty must answer as Tomcat does, request by request.

    test_equal.py --out OUT [--workloads w1,w4]    OUT as `score.py prepare` left it

Status, media type, challenge, framing and body are compared (W1's id only by its form), then what
a benchmark would not show: limits, ids, slow and vanished clients. Not a measurement."""
import argparse
import contextlib
import hashlib
import hmac
import re
import resource
import select
import socket
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "score"))
import score  # noqa: E402

FAILED = []
ROOM = 40  # maxConnections for W1, small enough to be reached


def check(name, ok, detail=""):
    if not ok:
        FAILED.append(name)
        print(f"FAIL {name} {detail}")


def connect(address):
    host, port = address.split(":")
    return socket.create_connection((host, int(port)), 10)


def answer(stream):
    """(status, headers, body) of one response."""
    line = stream.readline().decode()
    if not line:
        return ("closed", {}, b"")
    headers = {}
    while (entry := stream.readline().strip()):
        name, value = entry.decode().split(":", 1)
        headers[name.lower()] = value.strip()
    body = b""
    if headers.get("transfer-encoding") == "chunked":
        while size := int(stream.readline().split(b";")[0], 16):
            body += stream.read(size)
            stream.readline()
        stream.readline()
    else:
        body = stream.read(int(headers.get("content-length", 0)))
    return int(line.split()[1]), headers, body


def ask(address, request):
    with connect(address) as conn:
        conn.sendall(request)
        return answer(conn.makefile("rb"))


def request(method, target, body=None, headers=(), chunks=None):
    lines = [f"{method} {target} HTTP/1.1", "Host: 127.0.0.1", *headers]
    if chunks is not None:
        lines.append("Transfer-Encoding: chunked")
        body = b"".join(b"%x\r\n%s\r\n" % (len(c), c) for c in chunks) + b"0\r\n\r\n"
    elif body is not None:
        lines.append(f"Content-Length: {len(body)}")
    return ("\r\n".join(lines) + "\r\n\r\n").encode() + (body or b"")


def requests(workload, keys):
    get = lambda *targets: [request("GET", t) for t in targets]
    if workload == "w1":
        return get("/info?n=1", "/info?n=000000009", "/info?n=999999999", "/info?n=1234567890", "/info?n=", "/info", "/info?n=1&m=2",
                   "/info?n=%31", "/info?", "/info?n=1a") + [request("POST", "/info?n=1", b"x"), request("PUT", "/info?n=1", b"")]
    if workload == "w2":
        return get("/record?0", "/record?65535", "/record?65536", "/record?01", "/record", "/record?", "/record?99999",
                   "/record?1%30") + [request("POST", "/record?1", b"")]
    if workload == "w3":
        return get("/ok?7", "/ok?999999", "/ok?1000000", "/fail?7", "/slow?7", "/mixed?7", "/corrupt?7", "/other?7", "/ok?07",
                   "/ok") + [request("POST", "/ok?7", b"")]
    if workload == "w4":
        post = lambda body, target="/digest", **more: request("POST", target, body, **more)
        full = b"123456789\n" * 128
        return [post(b) for b in (b"1\n", b"0\n", b"1\n2\n3\n", full, full + b"1\n", b"", b"1", b"\n", b"01\n", b"1234567890\n", b"-1\n",
                                  b"1\r\n", b"1\n" * 128, b"1\n" * 129, b"1" * 4096, b"1" * 4097, b"1" * 9000)] + [
            post(b"1\n", "/digest?x"), post(b"1\n", "/digest?"), post(b"1\n", "/else"), request("GET", "/digest"),
            post(None, chunks=[b"1", b"2\n3", b"\n"]), post(None, chunks=[]), post(None, chunks=[b"7\n"] * 129)]
    if workload == "w7":
        post = lambda target, body=b"", **more: request("POST", target, body, **more)
        return [post(t) for t in ("/write?1", "/write?1", "/write?99999999", "/rollback?2", "/write?2", "/fault?3", "/write?3", "/fault?1",
                                  "/write?100000000", "/write?01", "/write", "/other?4")] + [
            post("/write?5", b"x"), post("/write?6", None, chunks=[b"x"]), post("/write?7", None, chunks=[]),
            request("GET", "/write?8")]
    if workload == "w8":
        def sign(user, number, key=None):
            text = f"w8-v1\nGET\n/private\n{number}\n{user}".encode()
            return f"Authorization: W8 {user}.{hmac.new(key or keys[user], text, hashlib.sha256).hexdigest()}"
        one = lambda number, *headers, target=None: request("GET", target or f"/private?{number}", headers=headers)
        good = sign("alpha", 2)
        return [one(2, good), one(3, good), one(3, sign("beta", 3)), one(2, sign("beta", 2)), one(2, sign("auditor", 2)), one(2),
                one(2, sign("alpha", 2, b"0" * 32)), one(2, good, good), one(2, good, "Authorization: x"),
                one(2, "Authorization: Basic eDp5"), one(2, good.upper()), one(2, good + "0"), one(2, good.replace(": ", ":    ")),
                one(0, target="/private"), one(0, target="/other?2"), request("POST", "/private?2", b"", headers=[good]),
                request("GET", "/private?2", b"x", headers=[good]), request("GET", "/private?2", chunks=[b"x"], headers=[good])]
    if workload == "w9":
        return get("/stream?1", "/stream?16", "/stream?2048", "/stream?2049", "/stream?0", "/stream", "/early?3", "/early?1",
                   "/ping", "/ping?", "/ping?1", "/other?1") + [request("POST", "/stream?1", b""), request("GET", "/stream?1", b"x")]
    return (get("/other", "/info?n=01", "/info?n=1234567890") + requests("w1", keys)[:4] + requests("w3", keys) + requests("w4", keys)
            + requests("w8", keys) + requests("w9", keys))


def seen(result):
    status, headers, body = result
    body = re.sub(rb'"id":"[0-9a-f]{16}-[0-9a-f]{8}"', b'"id":"ID"', body)
    media = headers.get("content-type", "").replace(" ", "").lower() if body else ""
    if status != 200:  # TomcatMixed writes errors that no load asks for through a Writer, which adds this
        media = media.removesuffix(";charset=iso-8859-1")
    return (status, media, headers.get("www-authenticate"),
            headers.get("transfer-encoding", "sized"), len(body), hashlib.sha256(body).hexdigest()[:12])


def limits(name, address, workload, slow):
    """What no comparison of single answers shows."""
    if workload in ("w1", "w10"):
        with connect(address) as conn:
            stream, ids = conn.makefile("rb"), set()
            for n in range(300):  # more than the usual limit of requests per connection
                conn.sendall(request("GET", f"/info?n={n}"))
                status, _, body = answer(stream)
                ids.add(re.search(rb'"id":"([^"]+)"', body)[1] if status == 200 else status)
            check(f"{name}: 300 ids on one connection", len(ids) == 300, len(ids))
    if workload in ("w9", "w10"):
        for _ in range(20):  # clients that leave in the middle
            with connect(address) as conn:
                conn.sendall(request("GET", "/stream?2048"))
                conn.recv(1000)
        with connect(address) as conn:  # the first block of /early must not wait for the second
            began = time.monotonic()
            conn.sendall(request("GET", "/early?2"))
            conn.recv(5000)
            check(f"{name}: first block is flushed", time.monotonic() - began < 0.2, time.monotonic() - began)
        check(f"{name}: alive after lost clients", ask(address, request("GET", "/ping"))[0] == 200)
    if workload == "w1":  # with room for 40, how many of 60 idle connections are served?
        with contextlib.ExitStack() as stack:
            held = [stack.enter_context(connect(address)) for _ in range(60)]
            for conn in held:
                conn.sendall(request("GET", "/info?n=1"))
            time.sleep(1)
            served = len(select.select(held, [], [], 0)[0])
        # The connection before these may still be counted, and an acceptor takes one more.
        print(f"  {name}: with maxConnections {ROOM}, {served} of 60 connections were served at once")
        check(f"{name}: connection limit", ROOM - 2 <= served <= ROOM + 2, served)
        time.sleep(0.5)
    if slow:
        wanted = 10 if workload == "w5" else 5
        with connect(address) as conn:
            conn.settimeout(3 * wanted)
            conn.sendall(request("GET", "/info?n=1"))
            answer(conn.makefile("rb"))
            began = time.monotonic()
            closed = conn.recv(1) == b""
            took = time.monotonic() - began
            check(f"{name}: idle limit {wanted} s", closed and wanted - 1.5 < took < wanted + 3, f"{took:.1f} s")
            print(f"  {name}: an idle connection was closed after {took:.1f} s")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", required=True)
    parser.add_argument("--java-home", default=score.os.environ.get("JAVA_HOME", ""))
    parser.add_argument("--workloads", default="w1,w2,w3,w4,w5,w7,w8,w9,w10")
    args = parser.parse_args()
    args.host = args.pg_host = "none"
    s = score.settings(args)
    resource.setrlimit(resource.RLIMIT_NOFILE, (resource.getrlimit(resource.RLIMIT_NOFILE)[1],) * 2)
    keys = dict(re.findall(r"w8\.(\w+)\s*=\s*([0-9a-f]{64})", s["keys"].read_text()))
    keys = {user: bytes.fromhex(key) for user, key in keys.items()}
    total = 0
    for workload in args.workloads.split(","):
        answers, origins = {}, score.Origins(s) if workload in ("w3", "w10") else None
        for engine, (name, mains) in score.JAVA_SERVERS.items():
            if workload not in mains:
                continue
            database = None
            if workload in ("w2", "w7"):
                database = score.Postgres(s)
                database.create()
                database.__enter__()
                if workload == "w7":
                    database.psql("w7", "TRUNCATE bench_w7.audit, bench_w7.receipts;")
            work = Path(tempfile.mkdtemp(prefix="equal-", dir=s["out"]))
            candidate = "G1-128m" if workload == "w5" else "G1-512m-p3-blocking"
            score.PLAN["sizing"]["java_tomcat"]["max_connections"] = ROOM if workload == "w1" else 8192
            command, env = score.command_for(args, s, workload, engine, candidate, work, database, origins)
            service = score.Service(command, env, work, score.PLAN["cpus"]["service"])
            try:
                address = service.address(False)
                if workload == "w5":  # its buffers are smaller than these heads
                    for size in (900, 1100, 3000, 7900):
                        lines = [f"X-{i}: {'v' * 90}" for i in range(size // 97)]
                        status = ask(address, request("GET", "/info?n=1", headers=lines))[0]
                        check(f"w5 {name}: a head of {size} bytes", status == 200, status)
                cases = requests("w1" if workload == "w5" else workload, keys)
                found = [seen(ask(address, one)) for one in cases]
                if workload == "w7":
                    row = database.psql("w7", "SELECT count(*), sum(units) FROM bench_w7.receipts; SELECT count(*), sum(units) "
                                              "FROM bench_w7.audit;", capture=True).stdout.split()
                    found.append(("rows", *row))
                    cases.append(b"rows after them")
                answers[engine] = found
                limits(f"{workload} {name}", address, workload, workload in ("w1", "w5"))
            finally:
                service.stop()
                if database:
                    database.__exit__()
                score.shutil.rmtree(work, ignore_errors=True)
        if origins:
            origins.stop()
        reference = answers.pop("java")
        for engine, found in answers.items():
            for one, theirs, ours in zip(cases, reference, found, strict=True):
                total += 1
                check(f"{workload} {engine}", theirs == ours, f"{one[:150]!r}\n     Tomcat {theirs}\n     {engine} {ours}")
        print(f"{workload}: {len(reference)} requests, statuses {sorted({str(r[0]) for r in reference})}, "
              f"compared {', '.join(answers)}", flush=True)
    print(f"{total} answers compared, {len(FAILED)} failures")
    sys.exit(bool(FAILED))


if __name__ == "__main__":
    main()
