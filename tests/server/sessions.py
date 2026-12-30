#!/usr/bin/env python3
"""Generated endpoint authorization through the server and reused worker processes."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import http.client
import json
import os
from pathlib import Path
import re
import socket
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import time
from threading import Thread
from types import SimpleNamespace

from sql_host_test import Host, run_host
from sql_islands import run


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


@contextmanager
def serve(args, image, *, port=None, openssl=None, settings=(), persistent=False, options=(),
          record=True):
    port = port or free_port()
    address = f"127.0.0.1:{port}"
    origin = ("https://" if openssl else "http://") + address
    options = [*options, "--worker-requests", "100", "--ready-workers", "2", "--max-workers", "4",
               "--config", "sessions.origin=" + origin, "--config-env-prefix", "SESSION_TEST_"]
    if record:
        options.extend(["--record-dir", args.work / "records"])
    if persistent:
        options.extend(["--config", "sessions.directory=" + str(args.work / "private ü")])
    if openssl:
        cert, key = args.work / "session.pem", args.work / "key.pem"
        run(openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", cert,
            "-days", "2", "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1")
        options.extend(["--tls-listen", address, "--cert", cert, "--key", key])
        context = ssl.create_default_context(cafile=str(cert))
    else:
        options.extend(["--listen", address])
    for setting in settings:
        options.extend(["--config", setting])
    env = {**os.environ, "SESSION_TEST_auth.staff.token": "credential-from-environment"}
    server = Host(args, image, *options, listen=False, env=env)

    def send(path, status=200, cookie=None, *, headers=(), no_origin=False, method=None, host=None):
        method = method or ("POST" if path in ("login", "renew", "logout", "rollback") else "GET")
        client = (http.client.HTTPSConnection(address, context=context, timeout=30) if openssl
                  else http.client.HTTPConnection(address, timeout=30))
        try:
            client.putrequest(method, "/api/" + path, skip_host=host is not None)
            if host is not None:
                client.putheader("Host", host)
            client.putheader("Neura-Version", "1")
            if not no_origin:
                client.putheader("Origin", origin)
            if cookie:
                client.putheader("Cookie", cookie)
            for name, value in headers:
                client.putheader(name, value)
            client.endheaders()
            response = client.getresponse()
            body = response.read()
            if status is not None:
                assert response.status == status, (path, response.status, status, body, server.stderr())
            if response.status != 200:
                assert not response.getheader("Set-Cookie")
            return response, json.loads(body) if body else None
        finally:
            client.close()

    send.server = server
    send.address = address
    try:
        yield send
    finally:
        server.stop()
        assert "credential-from-environment" not in server.stderr()
        assert "verifier-secret" not in server.stderr()
        assert "error-credential" not in server.stderr()


def logged(send, marker):
    """The application log record of the request that logged `marker`."""
    deadline = time.time() + 10
    while time.time() < deadline:
        for line in send.server.stderr().splitlines():
            if marker in line:
                return json.loads(line)["message"]
        time.sleep(0.05)
    raise AssertionError((marker, send.server.stderr()))


def probe(send, number, **options):
    """Calls /probe with a unique cookie marker and returns its log message."""
    marker = f"probe{number}=x"
    cookie = options.pop("cookie", None)
    send("probe", cookie=marker if cookie is None else cookie + "; " + marker, **options)
    return logged(send, marker)


def logs(send):
    # A client cannot switch the log off: Neura-Sensitive suppresses only the
    # trace; a short cookie value and many cookies are not credentials.
    message = probe(send, 1, headers=[("Neura-Sensitive", "1")])
    assert message.startswith("probe-marker") and message.endswith("end-marker"), message
    message = probe(send, 2, cookie="a=e")
    assert "cookie=a=e; probe2=x end-marker" in message, message
    many = "; ".join(f"c{i}=v{i}" for i in range(20))
    message = probe(send, 3, cookie=many)
    assert many in message and message.endswith("end-marker"), message
    # A credential the handler logs is replaced by itself; the record stays.
    # A cookie is a credential only when the host manages it (the legacy
    # neura_session too) or the deployment lists its name in
    # log.credential_cookies: any other cookie cannot blank chosen text.
    message = probe(send, 4, cookie="app=/admin/delete-everything; listed=listed-cookie-value",
                    headers=[("Authorization", "Bearer error-credential-probe")])
    assert message == ("probe-marker authorization=Bearer [redacted] "
                       "cookie=app=/admin/delete-everything; listed=[redacted]; probe4=x end-marker"), message
    many = "; ".join(f"c{i}=long-cookie-value-{i}" for i in range(20))
    message = probe(send, 5, cookie=many + "; neura_session=legacy-session-value",
                    headers=[("Authorization", "Bearer error-credential-probe")])
    assert "error-credential" not in message and "legacy-session-value" not in message, message
    assert message.startswith("probe-marker authorization=Bearer [redacted] cookie=c0=long-cookie-value-0"), message
    assert "neura_session=[redacted]; probe5=x end-marker" in message, message
    # A flood of junk cookies cannot push the Bearer value out.
    flood = "; ".join(f"j{i}=junk-cookie-value-{i}" for i in range(300))
    message = probe(send, 6, cookie=flood, headers=[("Authorization", "Bearer error-credential-flood")])
    assert "error-credential" not in message and message.startswith("probe-marker authorization=Bearer [redacted]"), \
        message


def large_logs(args, image):
    """A 60 KB credential cookie and a log line that repeats it end quickly: each text is cut to the record
    limit before the linear search, and a credential the cut ends in the middle of is replaced too."""
    big = "".join(chr(97 + (i * 7) % 26) for i in range(60000))
    for name in ("listed", "junk"):
        with serve(args, image, settings=["log.credential_cookies=listed"],
                   options=["--max-head-bytes", "131072"]) as send:
            started = time.monotonic()
            send("probe", cookie=f"probe-large=x; {name}={big}",
                 headers=[("Authorization", "Bearer " + "a" * 3000)])
            message = logged(send, "probe-large=x")
            assert time.monotonic() - started < 5, time.monotonic() - started
            assert "a" * 16 not in message, message[:200]
            if name == "listed":
                assert big[:16] not in message and "listed=[redacted]" in message, message[:300]
            else:
                assert big[:2000] in message, message[:300]


def bodies(args, image, options):
    """Requests sent at once on one connection, whose bodies and trailers pass through the buffer their heads
    came in. The host judges the session and blanks the credentials of each by that request's own fields, also
    after its body, and the client may leave within one."""
    with serve(args, image, settings=["log.credential_cookies=listed"], options=options, record=False) as send:
        cookies = {"alice": login(send, "a"), "bob": login(send, "b")}

        def message(n, name, size):
            note = json.dumps({"note": "n" * size}).encode()
            head = (f"POST /api/note HTTP/1.1\r\nHost: {send.address}\r\nOrigin: http://{send.address}\r\n"
                    f"Neura-Version: 1\r\nContent-Type: application/json\r\n"
                    f"Cookie: {cookies[name]}; listed=error-credential-{name}-{n}; round={n}\r\n"
                    "Transfer-Encoding: chunked\r\n\r\n").encode()
            chunks = b"".join(b"%x\r\n%s\r\n" % (len(part), part)
                              for part in (note[i:i + 5000] for i in range(0, len(note), 5000)))
            other = cookies["bob" if name == "alice" else "alice"]
            return head + chunks + f"0\r\nCookie: {other}\r\nAuthorization: {'t' * 200}\r\n\r\n".encode()

        order = [(n, ("alice", "bob")[n * n // 3 % 2], (0, 40000, 7, 9000)[n % 4]) for n in range(24)]
        with socket.create_connection(send.address.split(":"), timeout=30) as client, client.makefile("rb") as replies:
            sender = Thread(target=client.sendall, args=(b"".join(message(*each) for each in order),), daemon=True)
            sender.start()
            for n, name, size in order:
                status = int(replies.readline().split()[1])
                fields = dict(line.decode().rstrip().lower().split(": ", 1) for line in iter(replies.readline, b"\r\n"))
                body = replies.read(int(fields["content-length"]))
                assert (status, body) == (200, json.dumps(f"{name} {'n' * size}").encode()), (n, name, status, body[:200], send.server.stderr())
            sender.join()
        for n in range(8):
            with socket.create_connection(send.address.split(":"), timeout=30) as leaving:
                leaving.sendall(message(100 + n, "alice", 40000)[:-(1000 + 4000 * n)])
        for n, name, _ in order:
            text = logged(send, f"round={n} end-marker")
            assert text == f"note-marker {name} authorization= cookie=listed=[redacted]; round={n} end-marker", text


def token(response):
    header = response.getheader("Set-Cookie")
    assert header and "HttpOnly" in header and "SameSite=Strict" in header and "Path=/" in header
    assert "Domain=" not in header and "Max-Age=" in header
    assert "no-store" in response.getheader("Cache-Control")
    assert response.getheader("Neura-Session") == "changed"
    return header.split(";", 1)[0]


def login(send, assertion, old=None, secure=False):
    response, ok = send("login", cookie=old, headers=[("Authorization", "Test assertion-" + assertion)])
    assert ok is True
    value = token(response)
    expected = "__Host-neura_session" if secure else "neura_session_dev"
    assert ("; Secure" in response.getheader("Set-Cookie")) == secure
    assert re.fullmatch(expected + "=[0-9a-f]{64}", value)
    assert value != old
    return value


def check(args, image, openssl):
    # The same configuration works with the optimized and unoptimized images.
    with serve(args, image, openssl=openssl, settings=["log.credential_cookies=listed, other_session"]) as send:
        send("who", 401)
        send("write", 403)
        assert send("anonymous")[1] == ""
        assert send("anonymous", headers=[("X-Auth-Token", "api-private-value"),
                                          ("X-CSRF-Token", "csrf-private-value")])[1] == ""
        assert send("anonymous", cookie="app=cookie-private-value",
                    headers=[("Proxy-Authorization", "Basic proxy-private-value")])[1] == ""
        rejected, result = send("login")
        assert result is False and not rejected.getheader("Set-Cookie")
        assert rejected.getheader("Neura-Sensitive") == "1"
        failed, _ = send("login", 500, headers=[("Authorization", "Test assertion-error")])
        assert failed.getheader("Neura-Sensitive") == "1"
        send("fail", 500, headers=[("Authorization", "Bearer error-credential")])
        assert send("who", headers=[("Authorization", "Bearer credential-from-environment")])[1] == "staff"
        send("login", 403, no_origin=True, headers=[("Authorization", "Test assertion-a")])
        alice = login(send, "a", secure=bool(openssl))
        bob = login(send, "b", secure=bool(openssl))
        assert alice != bob
        who, user = send("who", cookie=alice, no_origin=True)
        assert user == "alice" and "no-store" in who.getheader("Cache-Control")
        assert send("anonymous", cookie=alice)[1] == ""
        assert send("leaked", cookie=bob)[1] is False
        # Neither name of the host's cookie, whichever this origin uses.
        for name in ("__Host-neura_session", "neura_session_dev"):
            assert send("leaked", cookie=f"{name}={'0' * 64}")[1] is False
        # A static token authenticates in the host and never reaches the
        # application, as a Bearer header or as the legacy cookie.
        assert send("leaked", headers=[("Authorization", "Bearer credential-from-environment")])[1] is False
        assert send("leaked", cookie="neura_session=credential-from-environment")[1] is False
        assert send("leaked", headers=[("Authorization", "Bearer not-a-configured-token")])[1] is True
        assert send("leaked", cookie="neura_session=not-a-configured-token")[1] is True
        # The legacy cookie is ambient: a POST it authorizes needs the origin
        # proof of the managed cookie. A Bearer header is not ambient.
        legacy = "neura_session=credential-from-environment"
        send("touch", 403, legacy, no_origin=True, method="POST")
        send("touch", 403, legacy, no_origin=True, method="POST", headers=[("Origin", "https://bad.example")])
        send("touch", 403, legacy, method="POST", headers=[("Sec-Fetch-Site", "cross-site")])
        assert send("touch", cookie=legacy, method="POST")[1] == "staff"
        assert send("who", cookie=legacy, no_origin=True)[1] == "staff"
        assert send("touch", no_origin=True, method="POST",
                    headers=[("Authorization", "Bearer credential-from-environment")])[1] == "staff"
        logs(send)
        # A request whose trace would hold a credential is not recorded, and
        # the worker says why.
        expected = {"the request logs in, renews or logs out a session",
                    "the request or its response is marked Neura-Sensitive"}
        deadline = time.time() + 10
        while time.time() < deadline:
            reasons = {json.loads(line).get("reason") for line in send.server.stderr().splitlines()
                       if '"no trace recorded"' in line}
            if expected <= reasons:
                break
            time.sleep(0.05)
        assert expected <= reasons, reasons
        # The configured origin (sessions.origin by default) names the only
        # Host served, and the only Origin a state-changing call may carry.
        assert send("ping", method="POST")[1] is True
        for name in ("evil.example", "localhost:" + send.address.split(":")[1], "127.0.0.1"):
            send("anonymous", 421, host=name)
        send("ping", 403, method="POST", no_origin=True, headers=[("Origin", "http://evil.example")])
        send("admin", 401, alice)
        send("who", 401, alice[:-1])
        send("who", 401, alice + "; " + bob)
        send("who", 401, alice, headers=[("Cookie", bob)])
        send("who", 401, alice, headers=[("Authorization", "Bearer credential-from-environment")])
        send("logout", 403, alice, no_origin=True)
        for header in [("Origin", ""), ("Origin", "null"), ("Origin", "https://bad.example"),
                       ("Sec-Fetch-Site", "cross-site"), ("Sec-Fetch-Site", "same-site")]:
            send("logout", 403, alice, headers=[header], no_origin=header[0] == "Origin")
        send("logout", 403, alice, headers=[("Origin", "https://bad.example")])
        send("logout", 409, alice, headers=[("Neura-Version", "1")])
        send("rollback", 500, alice)
        with ThreadPoolExecutor(max_workers=4) as executor:
            users = list(executor.map(lambda c: send("who", cookie=c)[1], [alice, bob] * 8))
            assert users == ["alice", "bob"] * 8
            renewals = list(executor.map(lambda _: send("renew", None, alice), range(2)))
        assert sorted(r.status for r, _ in renewals) == [200, 401]
        rotated = token(next(r for r, _ in renewals if r.status == 200))
        assert rotated != alice and send("who", cookie=rotated)[1] == "alice"
        send("who", 401, alice)
        changed = login(send, "b", old=rotated, secure=bool(openssl))
        assert send("who", cookie=changed)[1] == "bob"
        send("who", 401, rotated)
        logged_out, ok = send("logout", cookie=changed)
        assert ok and token(logged_out).endswith("=") and "Max-Age=0" in logged_out.getheader("Set-Cookie")
        send("who", 401, changed)
        assert send("who", cookie=bob)[1] == "bob"
    for trace in (args.work / "records").glob("*.trace"):
        data = trace.read_bytes()
        for forbidden in [b"credential-from-environment", b"error-credential", b"Test assertion-",
                          b"api-private-value", b"csrf-private-value",
                          b"cookie-private-value", b"proxy-private-value",
                          alice.split("=")[1].encode(), bob.split("=")[1].encode()]:
            assert forbidden not in data
    return bob


def hosts(args, image):
    """neura dev's --local-hosts and a configured origin list."""
    port = free_port()
    address = f"127.0.0.1:{port}"

    def status(server, name, method="GET", path="/api/anonymous", origin=None):
        client = http.client.HTTPConnection(address, timeout=30)
        try:
            client.putrequest(method, path, skip_host=True)
            client.putheader("Host", name)
            client.putheader("Neura-Version", "1")
            if origin:
                client.putheader("Origin", origin)
            client.endheaders()
            response = client.getresponse()
            response.read()
            return response.status
        finally:
            client.close()

    server = Host(args, image, "--listen", address, "--local-hosts", listen=False)
    try:
        for name in (address, f"localhost:{port}", f"LOCALHOST:{port}", f"[::1]:{port}"):
            assert status(server, name) == 200, (name, server.stderr())
        for name in ("evil.example", f"evil.example:{port}", "127.0.0.1:1", "localhost", "127.0.0.1"):
            assert status(server, name) == 421, name
    finally:
        server.stop()
    origins = f"http://{address},http://localhost:{port}"
    server = Host(args, image, "--listen", address, "--config", "origin=" + origins, listen=False)
    try:
        assert status(server, f"localhost:{port}", "POST", "/api/ping", f"http://{address}") == 200
        assert status(server, address, "POST", "/api/ping", f"http://localhost:{port}") == 200
        assert status(server, address, "POST", "/api/ping", f"http://[::1]:{port}") == 403
        assert status(server, f"[::1]:{port}") == 421
    finally:
        server.stop()
    for invalid in ("origin=ftp://x", "origin=http://ok.example,", "origin=https://a/b"):
        result = run_host(args, image, "--listen", "127.0.0.1:0", "--config", invalid, timeout=15)
        assert result.returncode and "origin" in result.stderr, result
    result = run_host(args, image, "--listen", "127.0.0.1:0", "--config", "origin=https://a.example",
                      "--config", "sessions.origin=https://b.example", timeout=15)
    assert result.returncode and "sessions.origin" in result.stderr, result


def storage(args, image):
    port = free_port()
    with serve(args, image, port=port, persistent=True, settings=["sessions.capacity=1"]) as send:
        alice = login(send, "a")
        send("login", 503, headers=[("Authorization", "Test assertion-b")])
        assert send("who", cookie=alice)[1] == "alice"
    database = args.work / "private ü" / "sessions.sqlite3"
    assert alice.split("=", 1)[1].encode() not in database.read_bytes()
    with serve(args, image, persistent=True) as send:
        send("who", 401, alice)  # Another origin cannot use this cookie.
    with serve(args, image, port=port, persistent=True) as send:
        assert send("who", cookie=alice)[1] == "alice"
        # Simulate an imminent absolute expiry without depending on request latency.
        with sqlite3.connect(database) as db:
            db.execute("UPDATE sessions SET deadline=?", (int(time.time()) + 60,))
        renewed, _ = send("renew", cookie=alice)
        assert 0 < int(re.search(r"Max-Age=(\d+)", renewed.getheader("Set-Cookie"))[1]) <= 60
        alice = token(renewed)
    with serve(args, image, port=port, persistent=True) as send:
        send("logout", cookie=alice)
    with serve(args, image, port=port, persistent=True) as send:
        send("who", 401, alice)
    # One principal that never returns its cookie keeps at most
    # sessions.per_principal sessions (its oldest go) and never denies
    # another principal a login; the global capacity still holds.
    with serve(args, image, port=port, persistent=True,
               settings=["sessions.capacity=4", "sessions.per_principal=2", "sessions.per_peer=4"]) as send:
        with sqlite3.connect(database) as db:
            db.execute("DELETE FROM sessions")
        first = [login(send, "a") for _ in range(2)]
        latest = [login(send, "a") for _ in range(5)][-2:]
        with sqlite3.connect(database) as db:
            assert db.execute("SELECT count(*) FROM sessions WHERE principal='alice'").fetchone()[0] == 2
        for evicted in first:
            send("who", 401, evicted)
        for kept in latest:
            assert send("who", cookie=kept)[1] == "alice"
        bobs = [login(send, "b") for _ in range(3)]
        send("who", 401, bobs[0])
        assert send("who", cookie=bobs[-1])[1] == "bob"
        with sqlite3.connect(database) as db:
            assert db.execute("SELECT count(*) FROM sessions").fetchone()[0] == 4
        # A table full of expired sessions of other principals: the login
        # deletes them first and succeeds. (A full table of live sessions
        # refuses a login with 503 and logs nobody out: capacity=1 above.)
        with sqlite3.connect(database) as db:
            db.execute("DELETE FROM sessions")
            past = int(time.time()) - 10
            db.executemany("INSERT INTO sessions(digest,policy,principal,expires,deadline) VALUES (?, 'staff', ?, ?, ?)",
                           [(f"{i:064x}", f"user{i}", past, past + 100) for i in range(4)])
        login(send, "b")
        with sqlite3.connect(database) as db:
            assert db.execute("SELECT count(*) FROM sessions").fetchone()[0] == 1
    with serve(args, image, settings=["sessions.ttl=1", "sessions.capacity=1"]) as send:
        expired = login(send, "a")
        time.sleep(1.1)
        send("who", 401, expired)
        send("renew", 401, expired)
        login(send, "b")  # Expired rows release their capacity.
    # The socket peer shares one allowance across principals. Renewal is
    # capacity neutral, and logout releases a slot immediately.
    with serve(args, image, settings=["sessions.capacity=8"]) as send:
        alice = login(send, "a")
        bob = login(send, "b")
        send("login", 503, headers=[("Authorization", "Test assertion-b")])
        renewed, _ = send("renew", cookie=alice)
        send("logout", cookie=bob)
        login(send, "b")
        assert send("who", cookie=token(renewed))[1] == "alice"
    # Even with the peer budget raised, the final tenth is for first
    # sessions. A repeat login rotates its own oldest session instead.
    with serve(args, image, settings=["sessions.capacity=10", "sessions.per_peer=10"]) as send:
        first = login(send, "a")
        for _ in range(9):
            login(send, "a")
        send("who", 401, first)
        login(send, "b")


def main(neura, host, openssl):
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        (work / "records").mkdir()
        source = Path(__file__).parent / "fixtures" / "sessions.nra"
        args = SimpleNamespace(host=host, work=work)
        image = work / "fixture.nvr"
        for options in ([], ["--no-optimize"]):
            run(neura, "build", "--app-target=server", *options, source, "-o", image)
            check(args, image, openssl if options else None)
        if sys.platform.startswith("linux"):
            with serve(args, image, options=["--isolation=in-process"]) as send:
                send("who", 401)
                alice = login(send, "a")
                assert send("who", cookie=alice)[1] == "alice"
                send("who", 401)
            bodies(args, image, ["--isolation=in-process", "--max-workers", "1"])
        bodies(args, image, [])
        storage(args, image)
        hosts(args, image)
        large_logs(args, image)
        for invalid in ("sessions.origin=http://external.example", "sessions.origin=https://bad/x",
                        "sessions.origin=http://127.0.0.1:65536", "sessions.ttl=0", "sessions.per_principal=0",
                        "sessions.per_principal=x", "sessions.per_peer=0", "sessions.per_peer=1000001",
                        "log.credential_cookies=a;b", "log.credential_cookies=a,,b",
                        "auth.staff.token=fifteen-bytes!!"):
            result = run_host(args, image, "--listen", "127.0.0.1:0", "--config", invalid, timeout=15)
            key = "sessions." if invalid.startswith("sessions.") else invalid.split("=")[0]
            assert result.returncode and key in result.stderr, result
        # Session settings are checked before any SQL pool opens or migrates.
        early = work / "early.sqlite3"
        result = run_host(args, image, "--listen", "127.0.0.1:0", "--sql-pool", f"main=sqlite:{early}",
                          "--config", "sessions.origin=http://127.0.0.1", "--config", "sessions.ttl=0", timeout=15)
        assert result.returncode and "sessions.ttl" in result.stderr and not early.exists(), result
        if os.name != "nt":
            public = work / "public"
            public.mkdir()
            public.chmod(0o755)
            for directory in (public, work / "link"):
                if not directory.exists():
                    directory.symlink_to(work / "private ü", target_is_directory=True)
                result = run_host(args, image, "--listen", "127.0.0.1:0",
                                  "--config", "sessions.origin=http://127.0.0.1",
                                  "--config", f"sessions.directory={directory}/", timeout=15)
                assert result.returncode and "private directory" in result.stderr, result


if __name__ == "__main__":
    main(*sys.argv[1:])
