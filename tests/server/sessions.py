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
from types import SimpleNamespace

from sql_host_test import Host, run_host
from sql_islands import run


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


@contextmanager
def serve(args, image, *, port=None, openssl=None, settings=(), persistent=False):
    port = port or free_port()
    address = f"127.0.0.1:{port}"
    origin = ("https://" if openssl else "http://") + address
    options = ["--worker-requests", "100", "--ready-workers", "2", "--max-workers", "4",
               "--config", "sessions.origin=" + origin, "--config-env-prefix", "SESSION_TEST_",
               "--record-dir", args.work / "records"]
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

    def send(path, status=200, cookie=None, *, headers=(), no_origin=False, method=None):
        method = method or ("POST" if path in ("login", "renew", "logout", "rollback") else "GET")
        client = (http.client.HTTPSConnection(address, context=context, timeout=30) if openssl
                  else http.client.HTTPConnection(address, timeout=30))
        try:
            client.putrequest(method, "/api/" + path)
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

    try:
        yield send
    finally:
        server.stop()
        assert "credential-from-environment" not in server.stderr()
        assert "verifier-secret" not in server.stderr()
        assert "error-credential" not in server.stderr()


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
    with serve(args, image, openssl=openssl) as send:
        send("who", 401)
        send("write", 403)
        assert send("anonymous")[1] == ""
        assert send("anonymous", headers=[("X-Auth-Token", "api-private-value"),
                                          ("X-CSRF-Token", "csrf-private-value")])[1] == ""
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
                          alice.split("=")[1].encode(), bob.split("=")[1].encode()]:
            assert forbidden not in data
    return bob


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
    with serve(args, image, settings=["sessions.ttl=1", "sessions.capacity=1"]) as send:
        expired = login(send, "a")
        time.sleep(1.1)
        send("who", 401, expired)
        send("renew", 401, expired)
        login(send, "b")  # Expired rows release their capacity.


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
        storage(args, image)
        for invalid in ("sessions.origin=http://external.example", "sessions.origin=https://bad/x",
                        "sessions.origin=http://127.0.0.1:65536", "sessions.ttl=0"):
            result = run_host(args, image, "--listen", "127.0.0.1:0", "--config", invalid, timeout=15)
            assert result.returncode and "sessions." in result.stderr, result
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
