#!/usr/bin/env python3
"""End-to-end tests of Std.Data.Sql under neura-server-host (docs/runtime/Sql.md).

SQLite (always): the CRUD example examples/server/parts-sql.nra served by the
host and driven with curl when it is available, the request leases
(rollback and return of a connection a request leaves open, a statement
interrupted at the request deadline), secrets kept from workers,
migrations (E1044, manual and on_start, `migrate`, a changed checksum),
record and replay without a database, and a missing pool failing the
startup check.

PostgreSQL (--postgres): the same CRUD example and probes against servers 16,
17 and 18 in Docker with host networking on 127.0.0.1, the PostgreSQL test
file under `neura test`, cancellation of a running statement, and the
connection string rules; with --lease-tests also sql_postgres_lease_tests.cpp.
--postgres-bin runs them on servers installed on this machine instead of
Docker. Exits 77 (skipped) when Docker or the PostgreSQL build is missing.
"""

import argparse
import http.client
import json
import os
import platform
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

import curl_request

FAILURES = []
SKIP = 77
# Windows (docs/design/Windows030.md, W34): the host runs in a process group
# of its own, and Ctrl+Break drains it as SIGTERM does elsewhere (terminate()
# would end it with TerminateProcess, without its drain).
WINDOWS = os.name == "nt"
NEW_GROUP = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP} if WINDOWS else {}

# PostgreSQL compiles an expensive statement (/copy?long) with LLVM before its
# first row, and takes no cancel request meanwhile. Reading that library from
# a cold disk can take longer than the probe's deadline.
PG_NO_JIT = "jit=off"
PG_IMAGES = {
    "16.16": "postgres@sha256:81e77a4833487b8132fe4b00bedd39dc3f74b8641e387f19312a48f7de218c2e",
    "17.12": "postgres@sha256:a77aa70e641402a21411b92b721c58d10f23b50ae5fdd2333efd22d166e1e5f7",
    "18.7": "postgres@sha256:b6972e1115a4ff8eba5d7f7d19184926d1e16d7d1136ae1e1a7ebf286da0f015",
}
PG_PASSWORD = "neura-sql-test-secret"
# The probe's request deadline (S-8): short, so /slow ends in a 504 soon, but
# long enough for /big?1100000 to build its 1.1 MB parameter, which takes
# seconds without the JIT on a slow runner (a 504 on x86_64 macOS, release
# trial 16). NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md).
TIMEOUT_SCALE = int(os.environ.get("NEURA_TEST_TIMEOUT_SCALE", "1"))
PROBE_DEADLINE = 2 * TIMEOUT_SCALE
# A request waits well past the deadline, so /slow's 504 arrives inside it
# (under the sanitizers, scale 6, /big?1100000 needed more than 10 s).
CALL_TIMEOUT = PROBE_DEADLINE + 30


def check(condition, message):
    if not condition:
        FAILURES.append(message)
        print("FAIL:", message, flush=True)


# Options every host is started with, before a test's own, for the suites that
# use this Host (server_host_test.py has --host-options).
HOST_OPTIONS = os.environ.get("NEURA_TEST_HOST_OPTIONS", "").split()


class Host:
    def __init__(self, args, image, *options, expect_ready=True, env=None, listen=True):
        descriptor, path = tempfile.mkstemp(prefix="sql-host-", suffix=".err", dir=args.work)
        self.err_path = Path(path)
        self.err = os.fdopen(descriptor, "w")
        command = [args.host, *HOST_OPTIONS]
        if listen:
            command += ["--listen", "127.0.0.1:0"]
        command += [*options, str(image)]
        self.process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=self.err, text=True, env=env,
                                        **NEW_GROUP)
        self.port = None
        self.ready = False
        deadline = time.time() + 60
        while time.time() < deadline:
            line = self.process.stdout.readline()
            if not line:
                break
            if "listening on" in line:
                self.port = int(line.strip().rsplit(":", 1)[1])
            if line.strip().endswith("ready"):
                self.ready = True
                break
        if expect_ready and not self.ready:
            self.stop()
            raise RuntimeError("the host did not become ready:\n" + self.stderr())

    def stderr(self):
        if not self.err.closed:
            self.err.flush()
        return self.err_path.read_text(encoding="utf-8")

    def stop(self):
        if self.process.poll() is None:
            if WINDOWS:
                self.process.send_signal(signal.CTRL_BREAK_EVENT)
            else:
                self.process.terminate()
            try:
                self.process.wait(20)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        if not self.err.closed:
            self.err.close()
        return self.process.returncode


def run_host(args, image, *options, env=None, timeout=120):
    """Runs the host to completion (a refused start or `migrate`)."""
    return subprocess.run([args.host, *options, str(image)], capture_output=True, text=True, env=env,
                          timeout=timeout)


def call(args, port, method, path, body=None, timeout=CALL_TIMEOUT):
    """One request: with curl when the build found it, otherwise with http.client."""
    if args.curl:
        # The request is a configuration file (curl_request.py says why).
        result = curl_request.run(args.curl, args.work, f"http://127.0.0.1:{port}{path}", method=method, body=body,
                                  write_out="\n%{http_code}", timeout=timeout)
        text, _, code = result.stdout.rpartition(b"\n")
        return int(code or b"0"), text
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    connection.request(method, path, body=body)
    response = connection.getresponse()
    data = response.read()
    connection.close()
    return response.status, data


def build(args, source, name):
    image = Path(args.work) / name
    result = subprocess.run([args.neura, "build", str(Path(args.source) / source), "-o", str(image)],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError(f"cannot build {source}:\n{result.stdout}{result.stderr}")
    return image


# ---------------------------------------------------------------------------
# Shared journeys


def crud_journey(args, port, label):
    status, body = call(args, port, "POST", "/parts", b'{"code":"bolt","quantity":5}')
    check(status == 201 and json.loads(body)["code"] == "bolt", f"{label} create: {status} {body!r}")
    first = json.loads(body)["id"] if status == 201 else 0
    status, body = call(args, port, "POST", "/parts", b'{"code":"nut","quantity":7,"note":"m6"}')
    check(status == 201, f"{label} second create: {status} {body!r}")
    second = json.loads(body)["id"] if status == 201 else 0
    status, body = call(args, port, "POST", "/parts", b'{"code":"bolt","quantity":1}')
    check(status == 409, f"{label} duplicate code: {status} {body!r}")
    status, body = call(args, port, "GET", "/parts")
    listed = json.loads(body) if status == 200 else []
    check(status == 200 and [p["code"] for p in listed] == ["bolt", "nut"], f"{label} list: {status} {body!r}")
    status, body = call(args, port, "GET", f"/parts/{second}")
    check(status == 200 and json.loads(body)["note"] == "m6", f"{label} read: {status} {body!r}")
    status, body = call(args, port, "PUT", f"/parts/{first}", b'{"quantity":9,"note":"steel"}')
    check(status == 200 and json.loads(body)["quantity"] == 9 and json.loads(body)["note"] == "steel",
          f"{label} update: {status} {body!r}")
    status, body = call(args, port, "PUT", "/parts/999999", b'{"quantity":1}')
    check(status == 404, f"{label} update of a missing part: {status} {body!r}")
    status, body = call(args, port, "POST", "/parts", b"not json")
    check(status == 400, f"{label} malformed body: {status} {body!r}")
    status, body = call(args, port, "DELETE", f"/parts/{second}")
    check(status == 204, f"{label} delete: {status} {body!r}")
    status, body = call(args, port, "GET", f"/parts/{second}")
    check(status == 404, f"{label} read after delete: {status} {body!r}")
    status, body = call(args, port, "DELETE", f"/parts/{second}")
    check(status == 404, f"{label} second delete: {status} {body!r}")


def concurrent_journey(args, port, label):
    """40 creates, 10 updates of one part and 10 lists at once, from 20 threads: the
    workers' leases share the host's pool on the host's threads."""
    status, body = call(args, port, "POST", "/parts", b'{"code":"shared","quantity":0}')
    check(status == 201, f"{label} shared part: {status} {body!r}")
    shared = json.loads(body)["id"] if status == 201 else 0
    before = len(json.loads(call(args, port, "GET", "/parts")[1]))
    jobs = [("POST", "/parts", f'{{"code":"c{i}","quantity":{i}}}'.encode(), 201) for i in range(40)]
    jobs += [("PUT", f"/parts/{shared}", f'{{"quantity":{i}}}'.encode(), 200) for i in range(10)]
    jobs += [("GET", "/parts", None, 200) for _ in range(10)]
    results = []
    lock = threading.Lock()

    def worker(batch):
        for method, path, body, expected in batch:
            try:
                status, _ = http_call(port, method, path, body)
            except OSError as error:
                status = repr(error)
            with lock:
                results.append((method, path, status, expected))

    threads = [threading.Thread(target=worker, args=(jobs[i::20],)) for i in range(20)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(120)
    wrong = [r for r in results if r[2] != r[3]]
    check(len(results) == len(jobs) and not wrong, f"{label} concurrent requests: {len(results)} done, wrong {wrong[:5]}")
    status, body = call(args, port, "GET", "/parts")
    after = len(json.loads(body)) if status == 200 else -1
    check(after == before + 40, f"{label} rows after the concurrent creates: {before} then {after}")


def http_call(port, method, path, body=None, timeout=60):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    connection.request(method, path, body=body)
    response = connection.getresponse()
    response.read()
    connection.close()
    return response.status, None


def probe_journey(args, port, label, host=None):
    status, body = call(args, port, "POST", "/setup")
    check(status == 200, f"{label} setup: {status} {body!r}")
    status, body = call(args, port, "POST", "/insert?a")
    check(status == 200 and body == b"1", f"{label} insert: {status} {body!r}")
    status, body = call(args, port, "POST", "/insert?a")
    check(status == 409 and body.startswith(b"sql.constraint_violation"), f"{label} duplicate: {status} {body!r}")
    check(b"'a'" not in body and b"=(a)" not in body, f"{label} the detail carries no row data: {body!r}")
    # One connection in the pool: a request that leaves its transaction open
    # must not keep it, and its insert must be rolled back.
    for attempt in range(3):
        status, body = call(args, port, "POST", "/leak")
        check(status == 200, f"{label} leak {attempt}: {status} {body!r}")
    status, body = call(args, port, "GET", "/count")
    check(status == 200 and body == b"1", f"{label} the leaked inserts were rolled back: {status} {body!r}")
    started = time.time()
    status, body = call(args, port, "GET", "/slow")
    elapsed = time.time() - started
    check(status == 504 and elapsed < PROBE_DEADLINE + 8,
          f"{label} a statement past the deadline: {status} {elapsed:.1f}s {body!r}"
          + ("" if status == 504 or host is None else f"\nhost log:\n{host.stderr()}"))
    status, body = call(args, port, "GET", "/count")
    check(status == 200 and body == b"1", f"{label} the connection is usable after the interrupt: {status} {body!r}")
    status, body = call(args, port, "GET", "/config?sql.main.url")
    check(status == 200 and body == b"none", f"{label} sql settings are not configuration: {status} {body!r}")
    status, body = call(args, port, "GET", "/config?sql.main.password")
    check(status == 200 and body == b"none", f"{label} passwords are not configuration: {status} {body!r}")
    status, body = call(args, port, "GET", "/many")
    pages = int(body.split(b" in ")[1]) if status == 200 and b" in " in body else 0
    check(status == 200 and body.startswith(b"1000 in ") and pages >= 2,
          f"{label} a cursor's pages fit the channel and lose no row: {status} {body!r}")
    status, body = call(args, port, "GET", "/big?1000")
    check(status == 200 and body == b"1000", f"{label} a 1,000-byte parameter: {status} {body!r}")
    status, body = call(args, port, "GET", "/big?1100000")
    check(status == 200 and body == b"sql.too_large", f"{label} a parameter beyond the channel's frame: {status} {body!r}")
    if host is not None and "sqlite" in label:
        # A value the channel could not carry is not built in the host.
        status, body = call(args, port, "GET", "/blob?1000000")
        check(status == 200 and body == b"1000000", f"{label} a 1,000,000-byte value: {status} {body!r}")
        for size in ("1000001", "999999999"):
            status, body = call(args, port, "GET", f"/blob?{size}")
            check(status == 200 and body == b"sql.too_large", f"{label} a {size}-byte value: {status} {body!r}")
    if host is not None and "sqlite" not in label:
        # libpq receives a whole row; one above the bound on one value is
        # refused and its connection closed, and the pool's one connection
        # is opened again for the next request.
        status, body = call(args, port, "GET", "/repeat?1000")
        check(status == 200 and body == b"1000", f"{label} a 1,000-byte text: {status} {body!r}")
        status, body = call(args, port, "GET", "/repeat?2000000")
        check(status == 200 and body == b"sql.too_large", f"{label} a 2,000,000-byte row: {status} {body!r}")
        status, body = call(args, port, "GET", "/count")
        check(status == 200 and body == b"1", f"{label} the pool works after the row: {status} {body!r}")
    status, body = call(args, port, "GET", "/pool?main")
    check(status == 200, f"{label} pool lookup: {status} {body!r}")
    status, body = call(args, port, "GET", "/pool?other")
    check(status == 404 and b"NotFound" in body, f"{label} missing pool: {status} {body!r}")


# ---------------------------------------------------------------------------
# SQLite


def test_sqlite_crud(args):
    image = build(args, "examples/server/parts-sql.nra", "parts-sql.nvr")
    database = Path(args.work) / "parts.db"
    for path in Path(args.work).glob("parts.db*"):
        path.unlink()
    migrations = Path(args.source) / "examples/server/parts-migrations/sqlite"
    host = Host(args, image, "--sql-pool", f"main=sqlite:{database}", "--config", f"sql.main.migrations={migrations}",
                "--config", "sql.main.migrate=on_start")
    try:
        crud_journey(args, host.port, "sqlite")
        concurrent_journey(args, host.port, "sqlite")
    finally:
        host.stop()
    check("applied 0001_create_parts.sql" in host.stderr(), f"migrations applied at start: {host.stderr()}")
    # A second start finds nothing pending, even in manual mode.
    host = Host(args, image, "--sql-pool", f"main=sqlite:{database}", "--config", f"sql.main.migrations={migrations}")
    try:
        status, body = call(args, host.port, "GET", "/parts")
        check(status == 200 and len(json.loads(body)) == 42, f"data survives a restart: {status} {len(body)}")
    finally:
        host.stop()


def test_sqlite_probes(args):
    image = build(args, "tests/server/fixtures/sql-probe.nra", "sql-probe.nvr")
    database = Path(args.work) / "probe.db"
    for path in Path(args.work).glob("probe.db*"):
        path.unlink()
    env = {**os.environ, "SQLPROBE_sql.main.url": "leak", "SQLPROBE_sql.main.password": "leak"}
    host = Host(args, image, "--request-timeout", str(PROBE_DEADLINE), "--sql-pool", f"main=sqlite:{database}",
                "--config", "sql.main.max_connections=1", "--config", "sql.main.acquire_timeout=1",
                "--config", "sql.memory_bytes=33554432", "--config-env-prefix", "SQLPROBE_", env=env)
    try:
        probe_journey(args, host.port, "sqlite", host)
        started = time.time()
        status, body = call(args, host.port, "GET", "/two")
        elapsed = time.time() - started
        check(status == 200 and body == b"sql.timed_out" and 0.8 < elapsed < 10,
              f"an acquire on an exhausted pool times out after S-10: {status} {body!r} {elapsed:.1f}s")
    finally:
        host.stop()
    if sys.platform.startswith("linux"):
        host = Host(args, image, "--isolation=in-process", "--sql-pool", f"main=sqlite:{database}",
                    "--config", "sql.main.max_connections=1")
        try:
            for path, expected in (("/count", b"1"), ("/blob?1000000", b"1000000"),
                                   ("/blob?1000001", b"sql.too_large"), ("/count", b"1")):
                status, body = call(args, host.port, "GET", path)
                check(status == 200 and body == expected, f"in-process {path}: {status} {body!r}")
        finally:
            host.stop()
    host = Host(args, image, "--sql-pool", f"main=sqlite:{database}", "--config", "sql.main.max_connections=1",
                "--config", "sql.main.max_waiting=0")
    try:
        status, body = call(args, host.port, "GET", "/two")
        check(status == 200 and body == b"sql.pool_exhausted", f"no acquire may wait: {status} {body!r}")
    finally:
        host.stop()


def write_migrations(directory, files):
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir(parents=True)
    for name, text in files.items():
        (directory / name).write_text(text)


def test_migrations(args):
    image = build(args, "tests/server/fixtures/sql-probe.nra", "sql-probe.nvr")
    directory = Path(args.work) / "migrations"
    database = Path(args.work) / "migrate.db"
    for path in Path(args.work).glob("migrate.db*"):
        path.unlink()
    pool = ["--sql-pool", f"main=sqlite:{database}", "--config", f"sql.main.migrations={directory}"]

    write_migrations(directory, {"0001_a.sql": "CREATE TABLE a (x INTEGER);", "0003_c.sql": "CREATE TABLE c (x INTEGER);"})
    result = run_host(args, image, "migrate", *pool)
    check(result.returncode == 1 and "E1044" in result.stderr and "0002 is missing before 0003_c.sql" in result.stderr,
          f"a gap is E1044: {result.returncode} {result.stderr}")
    write_migrations(directory, {"0001_a.sql": "CREATE TABLE a (x INTEGER);", "0001_b.sql": "CREATE TABLE b (x INTEGER);"})
    result = run_host(args, image, "migrate", *pool)
    check(result.returncode == 1 and "E1044" in result.stderr and "repeat the number 0001" in result.stderr,
          f"a repeated number is E1044: {result.stderr}")
    write_migrations(directory, {"0001_a.sql": "  \n"})
    result = run_host(args, image, "migrate", *pool)
    check(result.returncode == 1 and "E1044" in result.stderr and "0001_a.sql is empty" in result.stderr,
          f"an empty file is E1044: {result.stderr}")
    write_migrations(directory, {"0001_a.sql": "CREATE TABLE a (x INTEGER);", "1_bad.sql": "SELECT 1;"})
    result = run_host(args, image, "migrate", *pool)
    check(result.returncode == 1 and "E1044" in result.stderr and "1_bad.sql does not match" in result.stderr,
          f"a misnamed file is E1044: {result.stderr}")

    write_migrations(directory, {
        "0001_probe.sql": "CREATE TABLE probe (v TEXT NOT NULL UNIQUE);",
        "0002_seed.sql": "INSERT INTO probe (v) VALUES ('seed'); INSERT INTO probe (v) VALUES ('second');",
    })
    host = Host(args, image, "--listen", "127.0.0.1:0", *pool, expect_ready=False, listen=False)
    code = host.process.wait(60)
    host.stop()
    check(code == 1 and "pending migrations (0001_probe.sql, 0002_seed.sql)" in host.stderr(),
          f"manual mode refuses to start with pending migrations: {code} {host.stderr()}")
    result = run_host(args, image, "migrate", *pool)
    check(result.returncode == 0 and "applied 0002_seed.sql" in result.stderr,
          f"migrate applies and exits: {result.returncode} {result.stderr}")
    result = run_host(args, image, "migrate", *pool)
    check(result.returncode == 0 and "applied" not in result.stderr, f"a second migrate applies nothing: {result.stderr}")
    host = Host(args, image, *pool)
    try:
        status, body = call(args, host.port, "GET", "/count")
        check(status == 200 and body == b"2", f"the migrated data: {status} {body!r}")
    finally:
        host.stop()

    renamed = (directory / "0002_seed.sql").rename(directory / "0002_other.sql")
    result = run_host(args, image, "migrate", *pool)
    check(result.returncode == 1 and "0002_seed.sql was renamed to 0002_other.sql" in result.stderr,
          f"an applied migration cannot be renamed: {result.stderr}")
    renamed.rename(directory / "0002_seed.sql")
    (directory / "0002_seed.sql").write_text("INSERT INTO probe (v) VALUES ('changed');")
    result = run_host(args, image, "--listen", "127.0.0.1:0", *pool)
    check(result.returncode == 1 and "0002_seed.sql was changed afterwards" in result.stderr,
          f"an edited applied migration refuses the start: {result.returncode} {result.stderr}")

    # A failing migration is rolled back and not recorded.
    (directory / "0002_seed.sql").write_text(
        "INSERT INTO probe (v) VALUES ('seed'); INSERT INTO probe (v) VALUES ('second');")
    # A script must not be able to commit data ahead of its migration record.
    (directory / "0003_broken.sql").write_text("INSERT INTO probe (v) VALUES ('partial'); END TRANSACTION;")
    result = run_host(args, image, "migrate", *pool)
    check(result.returncode == 1 and "cannot control its own transaction" in result.stderr,
          f"explicit transaction control in a migration: {result.stderr}")
    (directory / "0003_broken.sql").write_text("INSERT INTO probe (v) VALUES ('third'); INSERT INTO nowhere VALUES (1);")
    result = run_host(args, image, "migrate", *pool)
    check(result.returncode == 1 and "migration 0003_broken.sql failed" in result.stderr,
          f"a failing migration: {result.returncode} {result.stderr}")
    (directory / "0003_broken.sql").unlink()
    host = Host(args, image, *pool)
    try:
        status, body = call(args, host.port, "GET", "/count")
        check(status == 200 and body == b"2", f"the failed migration left nothing: {status} {body!r}")
    finally:
        host.stop()


REFUSED_COMMIT = b"refused Transaction(main, active); committed Transaction(main, ended)"


def test_batches(args):
    image = build(args, "tests/server/fixtures/sql-probe.nra", "sql-probe.nvr")
    database = Path(args.work) / "batch.db"
    for path in Path(args.work).glob("batch.db*"):
        path.unlink()
    host = Host(args, image, "--sql-pool", f"main=sqlite:{database}")
    try:
        call(args, host.port, "POST", "/setup")
        status, body = call(args, host.port, "POST", "/batch?a")
        check(status == 200 and body == b"[1, 1]", f"a batch: {status} {body!r}")
        status, body = call(args, host.port, "POST", "/insert?b-2")
        status, body = call(args, host.port, "POST", "/batch?b")
        check(status == 200 and body.startswith(b"1 ") and b"probe" in body, f"its second statement fails: {status} {body!r}")
        status, body = call(args, host.port, "GET", "/count")
        check(body == b"3", f"a failed batch stored nothing: {status} {body!r}")
        # The library asks the host whether the transaction is still open.
        status, body = call(args, host.port, "POST", "/refused-commit?c")
        check(status == 200 and body == REFUSED_COMMIT, f"a commit beside a cursor: {status} {body!r}")
        status, body = call(args, host.port, "GET", "/count")
        check(body == b"4", f"the second commit stored the row: {status} {body!r}")
        # Above the channel's 1 MiB: the transaction ends all the same, and
        # what follows on the connection is not part of it.
        status, body = call(args, host.port, "POST", "/batch-big?1100000")
        # In process there is no channel, and the statement's own bound answers.
        channel = "--isolation=in-process" not in HOST_OPTIONS
        expected = b"-1 " if channel else b"0 "
        check(status == 200 and body.startswith(expected + b"TooLarge: ") and body.endswith(b" 1"),
              f"a batch above 1 MiB: {status} {body!r}")
        check((b"the pool's bound on one value" in body) != channel, f"which bound it is above: {body!r}")
        status, body = call(args, host.port, "GET", "/count")
        check(body == b"5", f"only the statement after it was stored: {status} {body!r}")
    finally:
        host.stop()


def test_record_replay(args):
    image = build(args, "tests/server/fixtures/sql-probe.nra", "sql-probe.nvr")
    database = Path(args.work) / "replay.db"
    for path in Path(args.work).glob("replay.db*"):
        path.unlink()
    traces = Path(args.work) / "sql-traces"
    shutil.rmtree(traces, ignore_errors=True)
    traces.mkdir()
    host = Host(args, image, "--record-dir", str(traces), "--no-startup-check", "--ready-workers", "0",
                "--sql-pool", f"main=sqlite:{database}")
    try:
        call(args, host.port, "POST", "/setup")
        status, body = call(args, host.port, "POST", "/insert?replayed")
        check(status == 200, f"recorded insert: {status} {body!r}")
        status, batched = call(args, host.port, "POST", "/batch?replayed-batch")
        check(status == 200 and batched == b"[1, 1]", f"recorded batch: {status} {batched!r}")
        status, body = call(args, host.port, "POST", "/refused-commit?replayed-commit")
        check(status == 200 and body == REFUSED_COMMIT, f"recorded commit beside a cursor: {status} {body!r}")
    finally:
        host.stop()
    recorded = sorted(traces.glob("*.trace"), key=lambda path: path.stat().st_mtime)
    check(len(recorded) == 4, f"one trace per request: {recorded}")
    for path in Path(args.work).glob("replay.db*"):
        path.unlink()
    for trace in recorded[-3:]:
        result = subprocess.run([args.neura, "run", "--replay", str(trace), str(image)],
                                capture_output=True, text=True, timeout=60)
        check(result.returncode == 0, f"replay without a host or a database: {result.returncode} {result.stderr}")
        check(not any(Path(args.work).glob("replay.db*")), "the replay opened no database")


def test_without_pools(args):
    image = build(args, "tests/server/fixtures/sql-probe.nra", "sql-probe.nvr")
    result = run_host(args, image, "--listen", "127.0.0.1:0", "--sql-pool", "other=sqlite::memory:")
    check(result.returncode == 1 and "startup check failed" in result.stderr,
          f"a missing pool fails the startup check: {result.returncode} {result.stderr}")
    result = subprocess.run([args.neura, "run", str(image)], capture_output=True, text=True, timeout=60)
    check(result.returncode == 1 and "CapabilityDenied" in result.stderr,
          f"neura run without pools: {result.returncode} {result.stderr}")
    result = run_host(args, image, "--listen", "127.0.0.1:0", "--sql-pool", "main=mysql://x",
                      "--config", "sql.main.colour=blue")
    check(result.returncode == 1 and "unknown SQL setting sql.main.colour" in result.stderr
          and "url is sqlite:<path> or a postgresql:// URI" in result.stderr,
          f"every configuration problem is listed: {result.stderr}")
    # A Windows build without the provider refuses a PostgreSQL pool. No
    # Windows build has the provider yet: cmake/windows/ has no
    # neura_windows_postgres hook, so NEURA_ENABLE_POSTGRES cannot be set.
    if os.name == "nt" and not args.postgres_build:
        result = run_host(args, image, "--listen", "127.0.0.1:0", "--sql-pool",
                          "main=postgresql://127.0.0.1:5432/probe")
        check(result.returncode == 1 and "this build has no PostgreSQL adapter (a Windows limit of 0.3.1)" in result.stderr,
              f"PostgreSQL is refused: {result.stderr}")


# ---------------------------------------------------------------------------
# PostgreSQL


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def make_certificates(openssl, directory, ca_name="neura-sql-test-ca"):
    """A CA and a server certificate for localhost and 127.0.0.1, signed by it."""
    directory.mkdir(parents=True, exist_ok=True)
    run = lambda *command: subprocess.run([openssl, *command], cwd=directory, capture_output=True, check=True)
    run("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", "ca.key", "-out", "ca.crt", "-days", "2",
        "-subj", f"/CN={ca_name}")
    run("req", "-newkey", "rsa:2048", "-nodes", "-keyout", "server.key", "-out", "server.csr",
        "-subj", "/CN=localhost")
    (directory / "server.ext").write_text("subjectAltName=DNS:localhost,IP:127.0.0.1\n")
    run("x509", "-req", "-in", "server.csr", "-CA", "ca.crt", "-CAkey", "ca.key", "-CAcreateserial",
        "-out", "server.crt", "-days", "2", "-extfile", "server.ext")
    for name in ("ca.crt", "server.crt", "server.key"):
        os.chmod(directory / name, 0o644)


class LocalPostgres:
    """A throwaway cluster of the server programs in one directory."""

    def __init__(self, version, programs, certificates=None):
        self.port = free_port()
        self.programs = Path(programs)
        # Not below --work: the server runs as another user when this is root.
        self.directory = Path(tempfile.mkdtemp(prefix="neura-sql-pg-"))
        self.as_server = []
        if hasattr(os, "geteuid") and os.geteuid() == 0:
            shutil.chown(self.directory, "postgres", "postgres")
            self.as_server = ["runuser", "-u", "postgres", "--"]
        password = self.directory / "password"
        password.write_text(PG_PASSWORD)
        os.chmod(password, 0o644)
        data = self.directory / "data"
        self.run("initdb", "-D", data, "-U", "postgres", "--pwfile", password, "--auth=scram-sha-256",
                 "--no-instructions")
        options = f"-p {self.port} -c listen_addresses=127.0.0.1 -k {self.directory} -c {PG_NO_JIT}"
        if certificates:
            for name in ("server.crt", "server.key"):
                shutil.copyfile(certificates / name, data / name)
                if self.as_server:
                    shutil.chown(data / name, "postgres", "postgres")
                os.chmod(data / name, 0o600)
            options += " -c ssl=on"
        self.run("pg_ctl", "-D", data, "-w", "-l", self.directory / "log", "-o", options, "start")

    def run(self, program, *arguments):
        # pg_ctl leaves the server running with its standard streams.
        result = subprocess.run([*self.as_server, str(self.programs / program), *map(str, arguments)],
                                cwd="/", stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=120)
        if result.returncode != 0:
            raise RuntimeError(f"{program} failed in {self.directory}: {result.returncode}")

    def url(self, database="postgres"):
        return f"postgresql://postgres@127.0.0.1:{self.port}/{database}?sslmode=disable"

    def psql(self, sql, database="postgres"):
        return subprocess.run([str(self.programs / "psql"), "-X", "-h", "127.0.0.1", "-p", str(self.port), "-U",
                               "postgres", "-d", database, "-At", "-c", sql], capture_output=True, text=True,
                              timeout=60, env={**os.environ, "PGPASSWORD": PG_PASSWORD})

    def stop(self):
        self.run("pg_ctl", "-D", self.directory / "data", "-m", "immediate", "-w", "stop")
        shutil.rmtree(self.directory)


class Postgres:
    def __init__(self, version, image, certificates=None):
        self.port = free_port()
        self.name = f"neura-sql-test-{version.replace('.', '-')}-{os.getpid()}"
        subprocess.run(["docker", "rm", "-f", self.name], capture_output=True)
        command = ["docker", "run", "-d", "--rm", "--name", self.name, "--network", "host",
                   "-e", f"POSTGRES_PASSWORD={PG_PASSWORD}"]
        server = ["-c", "listen_addresses=127.0.0.1", "-c", f"port={self.port}", "-c", PG_NO_JIT]
        if certificates:
            # The server's key must belong to the postgres user.
            command += ["-v", f"{certificates}:/certs:ro", "--entrypoint", "sh", image, "-c",
                        "cp /certs/server.crt /certs/server.key /tmp/ && chown postgres /tmp/server.key && "
                        "chmod 600 /tmp/server.key && exec docker-entrypoint.sh postgres " + " ".join(server) +
                        " -c ssl=on -c ssl_cert_file=/tmp/server.crt -c ssl_key_file=/tmp/server.key"]
        else:
            command += [image, *server]
        result = subprocess.run(command, capture_output=True, text=True, timeout=120)
        if result.returncode != 0:
            raise RuntimeError(f"cannot start PostgreSQL {version}: {result.stderr}")
        deadline = time.time() + 60
        while time.time() < deadline:
            # The entry point restarts the server once after initdb; a query
            # over TCP succeeds only on the final server.
            if self.psql("SELECT 1").stdout.strip() == "1":
                return
            time.sleep(0.5)
        self.stop()
        raise RuntimeError(f"PostgreSQL {version} did not become ready")

    def url(self, database="postgres"):
        return f"postgresql://postgres@127.0.0.1:{self.port}/{database}?sslmode=disable"

    def psql(self, sql, database="postgres"):
        return subprocess.run(["docker", "exec", "-e", f"PGPASSWORD={PG_PASSWORD}", self.name, "psql", "-h",
                               "127.0.0.1", "-p", str(self.port), "-U", "postgres", "-d", database, "-At", "-c", sql],
                              capture_output=True, text=True, timeout=60)

    def stop(self):
        subprocess.run(["docker", "rm", "-f", self.name], capture_output=True, timeout=60)


def postgres_migrations_and_uploads(args, server, env, upload, worker):
    server.psql("CREATE DATABASE uploads")
    pool = ["--sql-pool", f"main={server.url('uploads')}"]
    options = [*pool, "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD"]
    directory = Path(args.work) / "upload-migrations"
    write_migrations(directory, {
        "0001_test.sql": "CREATE TABLE test (v text DEFAULT $q$; END TRANSACTION; $q$);",
        "0002_invalid.sql": "INSERT INTO test DEFAULT VALUES; /*outer /*inner*/ */ -- comment\n cOmMiT;",
    })
    result = run_host(args, upload, "migrate", *options, "--config", f"sql.main.migrations={directory}", env=env)
    check(result.returncode == 1 and "cannot control its own transaction" in result.stderr,
          f"PostgreSQL migration controls its transaction: {result.stderr}")
    check(server.psql("SELECT count(*) FROM test", "uploads").stdout.strip() == "0",
          "a PostgreSQL migration committed before its record")
    # Keep the valid first migration. Append the actual upload schema.
    (directory / "0002_invalid.sql").unlink()
    migrations = Path(args.source) / "examples/server/jobs-storage/migrations"
    for version, path in enumerate(sorted(migrations.glob("*.sql")), 2):
        shutil.copyfile(path, directory / f"{version:04d}_{path.name[5:]}")
    host = Host(args, upload, *options, "--config", "sql.main.migrate=on_start",
                "--config", f"sql.main.migrations={directory}", env=env)
    try:
        data = (bytes(range(256)) * 391)[:100000]
        check(call(args, host.port, "PUT", "/file?oversize", data + b"!")[0] == 413, "upload limit")
        check(call(args, host.port, "GET", "/file?oversize")[0] == 404, "failed upload persisted")
        check(call(args, host.port, "PUT", "/file?binary", data) == (201, b"100000"), "upload failed")
        check(call(args, host.port, "GET", "/file?binary") == (200, data), "binary download changed")
        result = subprocess.run([args.neura, "run", *pool, "--sql-pool", "main.password_env=NEURA_SQL_TEST_PASSWORD",
                                 worker], capture_output=True, text=True, timeout=300, env=env)
        check(result.returncode == 0 and result.stdout.strip() == "processed 1", f"upload receipt: {result}")
        receipts = server.psql("SELECT job_id, uploaded_bytes FROM upload_receipts", "uploads")
        check(receipts.stdout.strip() == "binary|100000", f"unexpected receipts: {receipts.stdout}")
    finally:
        host.stop()


def copy_journey(args, server, env, probe, label):
    """COPY from or to the client fails at once and holds neither its request, the pool's place nor the host."""
    refused = b"COPY ... FROM STDIN and COPY ... TO STDOUT are not supported"
    options = ["--request-timeout", str(PROBE_DEADLINE), "--sql-pool", f"main={server.url('copies')}",
               "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD", "--config", "sql.main.max_connections=1",
               "--config", "sql.main.acquire_timeout=1", "--config", "probe.db=postgresql"]
    server.psql("CREATE DATABASE copies")
    limit = PROBE_DEADLINE + 10

    def ask(host, method, path):
        try:
            return call(args, host.port, method, path, timeout=limit)
        except OSError as error:
            return 0, repr(error).encode()

    for isolation in ("process", "in-process") if sys.platform.startswith("linux") else ("process",):
        # One host per case, so that a statement that does not end fails its
        # own checks only.
        for way in ("out", "in", "long", "transaction-out", "transaction-in"):
            what = f"{label} {isolation}: /copy?{way}"
            server.psql("DROP TABLE IF EXISTS probe", "copies")
            host = Host(args, probe, f"--isolation={isolation}", *options, env=env)
            try:
                check(ask(host, "POST", "/setup")[0] == 200, f"{what}: setup")
                check(ask(host, "POST", "/insert?before")[0] == 200, f"{what}: insert")
                started = time.monotonic()
                status, body = ask(host, "POST", f"/copy?{way}")
                elapsed = time.monotonic() - started
                lines = body.split(b"\n")
                in_transaction = way.startswith("transaction")
                check(status == 200 and refused in lines[1 if in_transaction else 0], f"{what}: {status} {body[:300]!r}")
                check(elapsed < PROBE_DEADLINE, f"{what} ended before its deadline: {elapsed:.1f} s")
                if in_transaction:
                    check(len(lines) == 4 and lines[0] == b"1" and lines[2] != b"1" and lines[3] != b"committed",
                          f"{what}: the transaction failed: {body[:600]!r}")
                # The only connection of the pool works again, or a new one does.
                check(ask(host, "GET", "/count") == (200, b"1"), f"{what}: the next request")
                check(ask(host, "POST", "/insert?after")[0] == 200, f"{what}: the next write")
                running = server.psql("SELECT count(*) FROM pg_stat_activity WHERE datname = 'copies' AND "
                                      "state <> 'idle' AND query LIKE 'COPY%'")
                check(running.stdout.strip() == "0", f"{what}: the server ended the COPY: {running.stdout!r}")
                started = time.monotonic()
                code = host.stop()
                check(code == 0 and time.monotonic() - started < 15, f"{what}: SIGTERM stopped the host: {code}")
            finally:
                host.stop()
        # A COPY FROM that the server fails by itself after it began it:
        # no later request may get an answer that is not its own. The fault is
        # a race, so it is repeated.
        server.psql("CREATE OR REPLACE VIEW probe_view AS SELECT 'x'::text AS v; "
                    "CREATE TABLE IF NOT EXISTS probe_trigger (v text); "
                    "CREATE OR REPLACE FUNCTION refuse() RETURNS trigger LANGUAGE plpgsql AS "
                    "$$ BEGIN RAISE EXCEPTION 'refused'; END $$; "
                    "CREATE OR REPLACE TRIGGER refuse BEFORE INSERT ON probe_trigger EXECUTE FUNCTION refuse()", "copies")
        host = Host(args, probe, f"--isolation={isolation}", *options, env=env)
        try:
            for way in ("view", "trigger"):
                what = f"{label} {isolation}: /copy?{way}"
                wrong = []
                for number in range(1, 101):
                    status, body = ask(host, "POST", f"/copy?{way}")
                    check(status == 200 and refused in body, f"{what}, round {number}: {status} {body[:300]!r}")
                    if status != 200 or refused not in body:
                        break
                    for reader, size in (("GET", number), ("POST", 1000 + number)):
                        answer = ask(host, reader, f"/repeat?{size}")
                        if answer != (200, str(size).encode()):
                            wrong.append((number, reader, *answer))
                check(not wrong, f"{what}: {len(wrong)} later requests got a wrong answer: {wrong[:3]}")
        finally:
            host.stop()
        # SIGTERM while a COPY whose server sends nothing yet is running.
        host = Host(args, probe, f"--isolation={isolation}", *options, env=env)
        try:
            waiting = threading.Thread(target=ask, args=(host, "POST", "/copy?wait"))
            waiting.start()
            for _ in range(200):
                if server.psql("SELECT count(*) FROM pg_stat_activity WHERE query LIKE 'COPY (SELECT pg_sleep%'"
                               ).stdout.strip() == "1":
                    break
                time.sleep(0.05)
            started = time.monotonic()
            code = host.stop()
            check(code == 0 and time.monotonic() - started < PROBE_DEADLINE + 10,
                  f"{label} {isolation}: SIGTERM during a COPY stopped the host: {code}")
            waiting.join()
        finally:
            host.stop()

    # In a migration nothing of its file is kept, and the corrected file applies.
    server.psql("CREATE DATABASE copy_migrations")
    directory = Path(args.work) / "copy-migrations"
    migrate = ["migrate", "--sql-pool", f"main={server.url('copy_migrations')}", "--config",
               "sql.main.password_env=NEURA_SQL_TEST_PASSWORD", "--config", f"sql.main.migrations={directory}"]
    for statement in ("COPY kept FROM STDIN", "COPY kept_view FROM STDIN", "COPY kept TO STDOUT"):
        first = "CREATE TABLE IF NOT EXISTS kept (v text); CREATE OR REPLACE VIEW kept_view AS SELECT 'x'::text AS v;"
        write_migrations(directory, {"0001_kept.sql": first,
                                     "0002_copy.sql": f"INSERT INTO kept VALUES ('a'); {statement}; INSERT INTO kept VALUES ('b');"})
        try:
            result = run_host(args, probe, *migrate, env=env, timeout=15 * TIMEOUT_SCALE)
            check(result.returncode == 1 and refused.decode() in result.stderr,
                  f"{label}: a migration with {statement}: {result.returncode} {result.stderr}")
        except subprocess.TimeoutExpired:
            check(False, f"{label}: a migration with {statement} did not end")
        state = server.psql("SELECT (SELECT count(*) FROM kept) || '|' || (SELECT max(version) FROM neura_migrations)",
                            "copy_migrations").stdout.strip()
        check(state == "0|1", f"{label}: after a migration with {statement}: {state!r}")
    write_migrations(directory, {"0001_kept.sql": first, "0002_copy.sql": "INSERT INTO kept VALUES ('a');"})
    result = run_host(args, probe, *migrate, env=env)
    check(result.returncode == 0, f"{label}: the corrected migration: {result.stderr}")


class CancelProxy:
    """Forwards PostgreSQL connections; a cancel request is forwarded, held without an answer, not accepted, or
    confirmed at once and handed to the server `late` seconds after that, as some poolers do."""

    CANCEL_REQUEST = 80877102

    def __init__(self, server_port):
        self.server_port = server_port
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(16)
        self.port = self.listener.getsockname()[1]
        self.silent = False
        self.late = 0
        self.delivered = 0
        self.accepting = threading.Event()
        self.accepting.set()
        self.idle = threading.Event()
        self.stopping = False
        self.held = []
        self.thread = threading.Thread(target=self.accept, daemon=True)
        self.thread.start()

    def accept(self):
        self.listener.settimeout(0.05)
        while not self.stopping:
            if not self.accepting.is_set():
                self.idle.set()
                self.accepting.wait(0.05)
                continue
            try:
                client, _ = self.listener.accept()
            except (TimeoutError, socket.timeout):
                continue
            client.settimeout(None)
            threading.Thread(target=self.serve, args=(client,), daemon=True).start()

    def serve(self, client):
        head = b""
        while len(head) < 8:
            piece = client.recv(8 - len(head))
            if not piece:
                client.close()
                return
            head += piece
        if self.silent and int.from_bytes(head[4:], "big") == self.CANCEL_REQUEST:
            self.held.append(client)
            return
        if self.late and int.from_bytes(head[4:], "big") == self.CANCEL_REQUEST:
            head += client.recv(int.from_bytes(head[:4], "big") - 8, socket.MSG_WAITALL)
            client.close()
            time.sleep(self.late)
            with socket.create_connection(("127.0.0.1", self.server_port)) as server:
                server.sendall(head)
                server.recv(1)  # The server closes it once it has acted on the request.
            self.delivered += 1
            return
        server = socket.create_connection(("127.0.0.1", self.server_port))
        server.sendall(head)
        threading.Thread(target=self.forward, args=(client, server), daemon=True).start()
        self.forward(server, client)

    @staticmethod
    def forward(source, target):
        try:
            while piece := source.recv(65536):
                target.sendall(piece)
        except OSError:
            pass
        for end in (source, target):
            try:
                end.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def stop_accepting(self):
        """Leaves the listener's queue full, so that a connect does not complete."""
        self.idle.clear()
        self.accepting.clear()
        self.idle.wait(5)
        self.listener.listen(0)
        for _ in range(8):
            filler = socket.socket()
            filler.setblocking(False)
            filler.connect_ex(("127.0.0.1", self.port))
            self.held.append(filler)

    def accept_again(self):
        self.release()
        self.listener.listen(16)
        self.accepting.set()

    def release(self):
        while self.held:
            self.held.pop().close()

    def close(self):
        self.stopping = True
        self.accepting.set()
        self.thread.join()
        self.listener.close()
        self.release()


def cancel_journey(args, server, env, probe, label):
    """A cancel request that nobody answers holds neither the request, the pool's place nor the host's shutdown."""
    server.psql("CREATE DATABASE cancels")
    # The deadline, the cancel request's second, and what a slow runner needs.
    answered = PROBE_DEADLINE + 1 + 2 * TIMEOUT_SCALE
    limit = 15 * TIMEOUT_SCALE
    # A full queue drops a connect on Linux; other systems may refuse it.
    unaccepted = [("queue", ""), ("queue", "&connect_timeout=2")] if sys.platform.startswith("linux") else []
    for isolation in ("process", "in-process") if sys.platform.startswith("linux") else ("process",):
        for case, parameters in [("answered", ""), ("silent", ""), ("silent", "&connect_timeout=2"), *unaccepted]:
            what = f"{label} {isolation}: cancel request {case}{parameters}"
            proxy = CancelProxy(server.port)
            host = Host(args, probe, f"--isolation={isolation}", "--request-timeout", str(PROBE_DEADLINE), "--sql-pool",
                        f"main={server.url('cancels').replace(f':{server.port}/', f':{proxy.port}/')}{parameters}",
                        "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD", "--config", "sql.main.max_connections=1",
                        "--config", "sql.main.acquire_timeout=1", "--config", "probe.db=postgresql", env=env)

            def ask(method, path):
                started = time.monotonic()
                try:
                    status, _ = call(args, host.port, method, path, timeout=limit)
                except OSError:
                    status = 0
                return status, time.monotonic() - started

            def slow():
                """A request past its deadline, with the case's fault from before that deadline on."""
                result = []
                thread = threading.Thread(target=lambda: result.append(ask("POST", "/slow")))
                thread.start()
                time.sleep(PROBE_DEADLINE / 2)
                if case == "silent":
                    proxy.silent = True
                if case == "queue":
                    proxy.stop_accepting()
                return thread, result

            try:
                check(ask("POST", "/setup")[0] == 200, f"{what}: setup")
                thread, result = slow()
                thread.join()
                status, elapsed = result[0]
                check(status == 504 and elapsed < answered, f"{what}: answered {status} after {elapsed:.1f} s")
                if case == "queue":
                    proxy.accept_again()
                status, elapsed = ask("GET", "/count")
                check(status == 200, f"{what}: the pool's place: {status} after {elapsed:.1f} s")
                # SIGTERM while the next such request is at its deadline.
                thread, result = slow()
                time.sleep(PROBE_DEADLINE / 2)
                started = time.monotonic()
                code = host.stop()
                elapsed = time.monotonic() - started
                check(code == 0 and elapsed < answered, f"{what}: SIGTERM: exit {code} after {elapsed:.1f} s")
                thread.join()
            finally:
                host.stop()
                proxy.close()
                server.psql("SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE datname = 'cancels'")
        late_cancel(args, server, env, probe, f"{label} {isolation}")


def late_cancel(args, server, env, probe, label):
    """A cancel request that reaches the server late does not end a statement of the next request."""
    proxy = CancelProxy(server.port)
    proxy.late = 1
    host = Host(args, probe, f"--isolation={label.rpartition(' ')[2]}", "--request-timeout", str(PROBE_DEADLINE),
                "--sql-pool", f"main={server.url('cancels').replace(f':{server.port}/', f':{proxy.port}/')}",
                "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD", "--config", "sql.main.max_connections=1",
                "--config", "probe.db=postgresql", env=env)
    try:
        check(call(args, host.port, "POST", "/setup")[0] == 200, f"{label}: late cancel: setup")
        # An INSERT takes as many seconds as its value says.
        made = server.psql("CREATE OR REPLACE FUNCTION nap() RETURNS trigger LANGUAGE plpgsql AS "
                           "$$ BEGIN PERFORM pg_sleep(NEW.v::float8); RETURN NEW; END $$; "
                           "CREATE OR REPLACE TRIGGER nap BEFORE INSERT ON probe FOR EACH ROW EXECUTE FUNCTION nap(); "
                           "DELETE FROM probe", "cancels")
        check(made.returncode == 0, f"{label}: late cancel: {made.stderr}")
        # The first statement ends by itself shortly after its deadline. Its
        # cancel request arrives while the second one, in time, is running.
        status, body = call(args, host.port, "POST", f"/insert?{PROBE_DEADLINE + 0.3}")
        check(status == 504, f"{label}: late cancel: the first request: {status} {body!r}")
        status, body = call(args, host.port, "POST", "/insert?1.2")
        check(status == 200, f"{label}: a late cancel request ended the next request's statement: {status} {body!r}")
        for _ in range(100):
            if proxy.delivered:
                break
            time.sleep(0.05)
        check(proxy.delivered == 1, f"{label}: late cancel: {proxy.delivered} cancel requests delivered")
    finally:
        host.stop()
        proxy.close()


# Session state that a function leaves on its connection; the statement that
# calls it does not show it.
LEASE_FUNCTIONS = """
CREATE FUNCTION lease_mark() RETURNS text LANGUAGE plpgsql AS $$ BEGIN
  PERFORM set_config('lease.mark', 'x', false), set_config('default_transaction_read_only', 'on', false);
  EXECUTE 'PREPARE kept AS SELECT 1'; EXECUTE 'LISTEN kept'; PERFORM pg_advisory_lock(4711);
  IF current_setting('transaction_read_only') = 'off' THEN CREATE TEMP TABLE kept_table (v int); END IF;
  PERFORM set_config('role', 'lease_role', false); RETURN 'marked'; END $$;
CREATE FUNCTION lease_state() RETURNS text LANGUAGE sql AS $$ SELECT concat_ws('|', pg_backend_pid(),
  current_setting('role'), coalesce(current_setting('lease.mark', true), ''),
  current_setting('default_transaction_read_only'), (SELECT count(*) FROM pg_prepared_statements),
  (SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND pid = pg_backend_pid()),
  (SELECT count(*) FROM pg_listening_channels()),
  (SELECT count(*) FROM pg_class WHERE relpersistence = 't' AND relnamespace = pg_my_temp_schema())) $$;
"""


def lease_journey(args, server, env, probe, label):
    """No request finds another's session state, whatever way its lease ended."""
    server.psql("CREATE ROLE lease_role")
    created = server.psql(LEASE_FUNCTIONS, "probe")
    check(created.returncode == 0, f"{label}: the lease functions: {created.stderr}")
    options = ["--sql-pool", f"main={server.url('probe')}", "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD",
               "--config", "sql.main.max_connections=1", "--config", "probe.db=postgresql"]
    for isolation in ("process", "in-process") if sys.platform.startswith("linux") else ("process",):
        host = Host(args, probe, f"--isolation={isolation}", *options, env=env)
        try:
            backends = set()
            for method in ("GET", "POST"):
                for way in ("one", "page", "commit", "leave"):
                    what = f"{label} {isolation}: {method} /mark?{way}"
                    status, body = call(args, host.port, method, f"/mark?{way}")
                    check((status, body) == (200, b"marked"), f"{what}: {status} {body!r}")
                    for reader in ("GET", "POST"):
                        status, body = call(args, host.port, reader, "/state")
                        backend, _, state = body.partition(b"|")
                        backends.add(backend)
                        check(status == 200 and state == b"none||off|0|0|0|0",
                              f"{what} reached the next request ({reader}): {status} {body!r}")
            check(len(backends) == 1, f"{label} {isolation}: one connection served every request: {backends}")
        finally:
            host.stop()
    traces = Path(args.work) / "postgres-traces"
    shutil.rmtree(traces, ignore_errors=True)
    traces.mkdir()
    host = Host(args, probe, "--record-dir", str(traces), "--no-startup-check", "--ready-workers", "0", *options, env=env)
    try:
        for way in ("one", "commit"):
            check(call(args, host.port, "GET", f"/mark?{way}") == (200, b"marked"), f"{label}: recording {way}")
    finally:
        host.stop()
    recorded = sorted(traces.glob("*.trace"))
    check(len(recorded) == 2, f"{label}: one trace per request: {recorded}")
    # The library announced the end of both leases (sql_acquire_for_statement
    # and sql_acquire_for_transaction as unsigned slot bits).
    texts = [trace.read_text(encoding="utf-8") for trace in recorded]
    check(all(any(str(2**63 + value) in text for text in texts) for value in (1, 2)), f"{label}: the leases' ends: {texts}")
    for trace in recorded:
        result = subprocess.run([args.neura, "run", "--replay", str(trace), str(probe)], capture_output=True, text=True,
                                timeout=60)
        check(result.returncode == 0, f"{label}: replay of a lease with an announced end: {result.stderr}")


def waiting_journey(args, server, env, probe, label):
    """Requests of event loops that wait for PostgreSQL or for the pool: many on few threads, each with its own answer."""
    label = f"{label} in-process executors"
    server.psql("CREATE DATABASE waits")
    admin = free_port()
    host = Host(args, probe, "--isolation=in-process", "--in-process-executors", "1", "--max-workers", "32",
                "--max-client-workers", "32", "--request-timeout", str(PROBE_DEADLINE), "--admin-listen", f"127.0.0.1:{admin}",
                "--sql-pool", f"main={server.url('waits')}", "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD",
                "--config", "sql.main.max_connections=3", "--config", "probe.db=postgresql", env=env)

    def metric(name):
        text = call(args, admin, "GET", "/metrics")[1].decode()
        return next(int(line.rpartition(" ")[2]) for line in text.splitlines() if line.startswith(name + " "))

    def together(count, work):
        problems = []

        def one(index):
            try:
                work(index)
            except Exception as error:  # noqa: BLE001 - reported as a failure
                problems.append(f"{index}: {error!r}")
        threads = [threading.Thread(target=one, args=(index,)) for index in range(count)]
        for thread in threads:
            thread.start()
        return threads, problems

    def expect(method, path, status, body=None):
        got = call(args, host.port, method, path)
        if got[0] != status or (body is not None and got[1] != body):
            raise RuntimeError(f"{method} {path}: {got}")

    try:
        check(call(args, host.port, "POST", "/setup")[0] == 200, f"{label}: setup")
        # Short statements of 16 clients on three connections. An insert that
        # is refused names its own value.
        def client(index):
            for step in range(12):
                value = f"{index}-{step}"
                expect("POST", f"/insert?{value}", 200)
                status, text = call(args, host.port, "POST", f"/insert?{value}")
                if status != 409:
                    raise RuntimeError(f"a duplicate: {status} {text!r}")
                expect("GET", f"/config?{value}", 200, b"none")
                expect("GET", f"/repeat?{index * 1000 + step + 1}", 200, str(index * 1000 + step + 1).encode())
        threads, problems = together(16, client)
        for thread in threads:
            thread.join()
        check(not problems, f"{label}: short statements: {problems[:3]}")
        check(call(args, host.port, "GET", "/count") == (200, b"192"), f"{label}: the inserts")
        # Three statements that do not end take the pool, and twelve requests
        # wait for a connection. The loop goes on. The three end at S-8, and
        # the others then too or, begun a little later, with new connections.
        def endless(index):
            started = time.monotonic()
            if index < 3:
                expect("GET" if index % 2 else "POST", "/slow", 504)
            else:
                got = call(args, host.port, "GET", "/count")
                if got != (200, b"192") and got[0] != 504:
                    raise RuntimeError(f"a request that waited for a connection: {got}")
            elapsed = time.monotonic() - started
            if elapsed > PROBE_DEADLINE + 1 + 2 * TIMEOUT_SCALE:
                raise RuntimeError(f"answered after {elapsed:.1f} s")
        threads, problems = together(3, endless)
        time.sleep(PROBE_DEADLINE / 4)
        more, more_problems = together(12, lambda index: endless(index + 3))
        time.sleep(PROBE_DEADLINE / 4)
        held = metric("neura_inproc_executor_threads")
        started = time.monotonic()
        for index in range(10):
            check(call(args, host.port, "GET", f"/config?{index}") == (200, b"none"), f"{label}: beside waiting requests")
        elapsed = time.monotonic() - started
        check(elapsed < PROBE_DEADLINE / 4 * TIMEOUT_SCALE, f"{label}: ten requests beside waiting ones took {elapsed:.2f} s")
        for thread in threads + more:
            thread.join()
        check(not problems and not more_problems, f"{label}: endless statements: {(problems + more_problems)[:3]}")
        if platform.machine() in ("x86_64", "AMD64"):
            check(held <= 6, f"{label}: 15 waiting requests held {held} threads")
            check(metric("neura_inproc_executor_suspensions_total") >= 192, f"{label}: requests kept their threads")
        check(call(args, host.port, "GET", "/count") == (200, b"192"), f"{label}: after the endless statements")
        # The server ends the connections under running statements.
        threads, problems = together(3, lambda index: call(args, host.port, "GET", "/slow"))
        time.sleep(PROBE_DEADLINE / 4)
        server.psql("SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE datname = 'waits'")
        for thread in threads:
            thread.join()
        check(not problems, f"{label}: lost connections: {problems[:3]}")
        for _ in range(4):
            check(call(args, host.port, "GET", "/count") == (200, b"192"), f"{label}: after lost connections")
        # The end of the host waits for a request that waits.
        threads, problems = together(4, lambda index: expect("GET", "/slow", 504))
        time.sleep(PROBE_DEADLINE / 4)
        check(host.stop() == 0, f"{label}: SIGTERM beside waiting requests: exit {host.process.returncode}")
        for thread in threads:
            thread.join()
        check(not problems, f"{label}: requests at the host's end: {problems[:3]}")
    finally:
        host.stop()


def lease_tests(args, server, env, label):
    if not args.lease_tests:
        return
    server.psql("CREATE DATABASE leases")
    result = subprocess.run([args.lease_tests, server.url("leases")], capture_output=True, text=True, env=env,
                            timeout=300 * TIMEOUT_SCALE)
    check(result.returncode == 0, f"{label} leases:\n{result.stdout}{result.stderr}")


def test_postgres(args):
    env = {**os.environ, "NEURA_SQL_TEST_PASSWORD": PG_PASSWORD}
    parts = build(args, "examples/server/parts-sql.nra", "parts-sql.nvr")
    probe = build(args, "tests/server/fixtures/sql-probe.nra", "sql-probe.nvr")
    upload = build(args, "examples/server/jobs-storage/server/main.nra", "upload.nvr")
    worker = build(args, "examples/server/jobs-storage/worker.nra", "worker.nvr")
    migrations = Path(args.source) / "examples/server/parts-migrations/postgresql"
    tests = Path(args.source) / "tests/server/fixtures/sql-postgres-tests.nra"
    # The exact same checked queries and migrations as the SQLite island
    # test. Compile against PostgreSQL's schema rules, before starting a DB.
    checked = Path(args.work) / "checked-parts"
    shutil.copytree(Path(args.source) / "examples/server/checked-parts", checked, dirs_exist_ok=True)
    manifest = checked / "neura.toml"
    manifest.write_text(manifest.read_text().replace('"sqlite"', '"postgresql"'))
    source = checked / "console.nra"
    shutil.copyfile(Path(args.source) / "tests/server/fixtures/sql-islands.nra", source)
    islands = build(args, source, "checked-parts.nvr")
    servers = [(version, Postgres, image) for version, image in PG_IMAGES.items()]
    if args.postgres_bin:
        servers = [(subprocess.run([Path(programs) / "postgres", "--version"], capture_output=True,
                                   text=True).stdout.split()[2], LocalPostgres, programs)
                   for programs in args.postgres_bin]
    for version, start_server, image in servers:
        label = f"postgresql {version}"
        print("--", label, flush=True)
        server = start_server(version, image)
        try:
            server.psql("CREATE DATABASE parts")
            server.psql("CREATE DATABASE probe")
            server.psql("CREATE DATABASE unit")
            server.psql("CREATE DATABASE checked")
            result = subprocess.run([args.neura, "run", "--sql-pool", f"main={server.url('checked')}",
                                     "--sql-pool", "main.password_env=NEURA_SQL_TEST_PASSWORD",
                                     "--sql-pool", f"main.migrations={checked / 'server/migrations'}", str(islands)],
                                    capture_output=True, text=True, env=env, timeout=300)
            check(result.returncode == 0 and result.stdout.splitlines() ==
                  ["1 true true 9223372036854775807", "1 12 true", "1 2 true true"],
                  f"{label} checked SQL islands:\n{result.stdout}{result.stderr}")
            result = subprocess.run([args.neura, "test", "--sql-pool", f"main={server.url('unit')}",
                                     "--sql-pool", "main.password_env=NEURA_SQL_TEST_PASSWORD", str(tests)],
                                    capture_output=True, text=True, env=env, timeout=300)
            check(result.returncode == 0, f"{label} neura test:\n{result.stdout}{result.stderr}")
            postgres_migrations_and_uploads(args, server, env, upload, worker)
            copy_journey(args, server, env, probe, label)
            cancel_journey(args, server, env, probe, label)
            lease_tests(args, server, env, label)
            lease_journey(args, server, env, probe, label)
            if sys.platform.startswith("linux"):
                waiting_journey(args, server, env, probe, label)

            host = Host(args, parts, "--sql-pool", f"main={server.url('parts')}",
                        "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD",
                        "--config", f"sql.main.migrations={migrations}", "--config", "sql.main.migrate=on_start",
                        env=env)
            try:
                crud_journey(args, host.port, label)
                concurrent_journey(args, host.port, label)
            finally:
                host.stop()
            check(PG_PASSWORD not in host.stderr(), f"{label}: the password is not logged")
            applied = server.psql("SELECT version || ':' || name FROM neura_migrations ORDER BY version", "parts")
            check(applied.stdout.split() == ["1:create_parts", "2:add_note"], f"{label} neura_migrations: {applied.stdout!r}")

            # A pool's password variable, and libpq's PG* variables, stay in
            # the host: a program granted --allow-env cannot read them (an
            # ordinary variable it can), and Context.config does not read them
            # under the configuration prefix. The pool's settings come from a
            # file here, as --config-file gives them.
            settings = Path(args.work) / "pool-settings.conf"
            settings.write_text("sql.main.password_env=NEURA_SQL_TEST_PASSWORD\n")
            planted = {**env, "PGPASSWORD": PG_PASSWORD, "PROBE_PLAIN": "plain"}
            host = Host(args, probe, "--allow-env", "--config-env-prefix", "NEURA_SQL_TEST_", "--sql-pool",
                        f"main={server.url('probe')}", "--config-file", str(settings), env=planted)
            try:
                status, body = call(args, host.port, "GET", "/env?PROBE_PLAIN")
                check(status == 200 and body == b"plain", f"{label}: an ordinary variable: {status} {body!r}")
                for name in ("NEURA_SQL_TEST_PASSWORD", "PGPASSWORD"):
                    status, body = call(args, host.port, "GET", f"/env?{name}")
                    check(status == 404, f"{label}: {name} reached a worker: {status}")
                status, body = call(args, host.port, "GET", "/config?PASSWORD")
                check(body == b"none", f"{label}: a password variable read as configuration: {body!r}")
            finally:
                host.stop()
            # The same in a run of the host's own, whose slot answers one lookup
            # over the last; the file's value behind such a variable is read.
            for mode in ("process", "in-process") if sys.platform.startswith("linux") else ("process",):
                for behind, expected in (([], b"none"), (["--config", "PASSWORD=file"], b"file")):
                    host = Host(args, probe, f"--isolation={mode}", "--config-env-prefix", "NEURA_SQL_TEST_", "--sql-pool",
                                f"main={server.url('probe')}", "--config-file", str(settings), *behind,
                                env={**planted, "NEURA_SQL_TEST_PLAIN": "plain"})
                    try:
                        for key, value in (("PLAIN", b"plain"), ("PASSWORD", expected)) * 3:
                            status, body = call(args, host.port, "GET", f"/config?{key}")
                            check(status == 200 and body == value, f"{label}, {mode}, configuration {key}: {status} {body!r}")
                        status, body = call(args, host.port, "GET", "/config-nul?PASSWORD")
                        check(body == b"none", f"{label}, {mode}, a password variable behind a zero byte: {body!r}")
                    finally:
                        host.stop()

            host = Host(args, probe, "--request-timeout", str(PROBE_DEADLINE), "--sql-pool", f"main={server.url('probe')}",
                        "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD",
                        "--config", "sql.main.max_connections=1", "--config", "sql.main.acquire_timeout=1",
                        "--config", "probe.db=postgresql", env=env)
            try:
                # One physical connection, alternating request lease modes.
                # A read transaction must be pinned independently of the
                # session default, which stays off in this disposable cluster.
                for method, mode in (("GET", b"on:off"), ("POST", b"off:off"), ("GET", b"on:off")):
                    check(call(args, host.port, method, "/access") == (200, mode),
                          f"{label}: expected read-only mode:default={mode!r} for {method}")
                probe_journey(args, host.port, label, host)
                sleeping = server.psql("SELECT count(*) FROM pg_stat_activity WHERE query LIKE 'SELECT pg_sleep%'")
                check(sleeping.stdout.strip() == "0", f"{label}: PQcancel ended the statement: {sleeping.stdout!r}")
            finally:
                host.stop()

            result = run_host(args, probe, "--listen", "127.0.0.1:0", "--sql-pool",
                              f"main=postgresql://postgres:{PG_PASSWORD}@127.0.0.1:{server.port}/probe?sslmode=disable")
            check(result.returncode == 1 and "holds a password" in result.stderr and PG_PASSWORD not in result.stderr,
                  f"{label}: a password in the URL is refused: {result.stderr}")
            result = run_host(args, probe, "--listen", "127.0.0.1:0", "--sql-pool",
                              "main=postgresql://postgres@db.example.com/probe?sslmode=disable")
            check(result.returncode == 1 and "allowed only when the url names only loopback hosts" in result.stderr,
                  f"{label}: sslmode lowered for a remote host: {result.stderr}")
            result = run_host(args, probe, "--listen", "127.0.0.1:0", "--sql-pool",
                              f"main=postgresql://postgres@127.0.0.1:{server.port}/probe",
                              "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD", env=env)
            check(result.returncode == 1 and "cannot connect" in result.stderr,
                  f"{label}: verify-full by default refuses a server without TLS: {result.stderr}")
        finally:
            server.stop()
        if not args.openssl:
            continue
        # verify-full against a server with TLS: check both certificate
        # identities, then try trust anchors with an unrelated subject and
        # with the actual issuer's subject but a freshly generated key.
        certificates = Path(args.work) / "pg-certificates"
        unrelated_ca = Path(args.work) / "pg-unrelated-ca"
        same_subject_ca = Path(args.work) / "pg-same-subject-ca"
        for directory in (certificates, unrelated_ca, same_subject_ca):
            shutil.rmtree(directory, ignore_errors=True)
        make_certificates(args.openssl, certificates)
        make_certificates(args.openssl, unrelated_ca, "neura-sql-unrelated-ca")
        make_certificates(args.openssl, same_subject_ca)
        server = start_server(version, image, certificates)
        try:
            for host_name, ca in (("localhost", certificates), ("127.0.0.1", certificates),
                                  ("localhost", unrelated_ca), ("localhost", same_subject_ca)):
                url = (f"main=postgresql://postgres@{host_name}:{server.port}/postgres"
                       f"?sslrootcert={ca / 'ca.crt'}")
                tls = Host(args, probe, "--sql-pool", url, "--config", "sql.main.password_env=NEURA_SQL_TEST_PASSWORD",
                           env=env, expect_ready=False)
                try:
                    if ca == certificates:
                        check(tls.ready, f"{label}: verify-full over TLS to {host_name}: {tls.stderr()}")
                        if tls.ready:
                            status, body = call(args, tls.port, "POST", "/setup")
                            check(status == 200, f"{label}: a statement over TLS: {status} {body!r}")
                    else:
                        diagnostics = tls.stderr()
                        # The connection must not become ready and libpq must report
                        # an SSL error for it. An unrelated CA is refused by the
                        # chain check: "certificate verify failed". A CA with the
                        # server certificate's issuer name and another key makes
                        # OpenSSL check the signature with the wrong public key,
                        # and which RSA error comes out depends on the random key
                        # bytes ("invalid padding", "data too large for modulus",
                        # "rsa lib", "block type is not 01", ...), so that case
                        # accepts any SSL error and the list is only examples.
                        lowered = diagnostics.lower()
                        wanted = "ssl error: certificate verify failed" if ca == unrelated_ca else "ssl error:"
                        check(not tls.ready and wanted in lowered,
                              f"{label}: verify-full refuses {ca.name}: {diagnostics}")
                finally:
                    tls.stop()
        finally:
            server.stop()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--curl")
    parser.add_argument("--openssl", help="makes certificates for the PostgreSQL TLS checks")
    parser.add_argument("--postgres", action="store_true", help="run the PostgreSQL tests instead")
    parser.add_argument("--postgres-build", action="store_true", help="the host has the PostgreSQL provider")
    parser.add_argument("--postgres-bin", action="append",
                        help="use the PostgreSQL server programs in this directory instead of Docker (repeatable)")
    parser.add_argument("--lease-tests", help="the program built from sql_postgres_lease_tests.cpp")
    parser.add_argument("--only")
    args = parser.parse_args()
    os.makedirs(args.work, exist_ok=True)
    if args.postgres:
        if not args.postgres_build:
            print("SKIP: the build has no PostgreSQL provider (NEURA_ENABLE_POSTGRES)")
            return SKIP
        if not args.postgres_bin and (not shutil.which("docker") or
                                      subprocess.run(["docker", "info"], capture_output=True).returncode != 0):
            print("SKIP: Docker is not available")
            return SKIP
        tests = [test_postgres]
    else:
        tests = [test_sqlite_crud, test_sqlite_probes, test_migrations, test_batches, test_record_replay, test_without_pools]
    for test in tests:
        if args.only and args.only != test.__name__:
            continue
        print("--", test.__name__, flush=True)
        try:
            test(args)
        except Exception as error:  # noqa: BLE001 - reported as a failure
            check(False, f"{test.__name__}: {error!r}")
    if FAILURES:
        print(f"{len(FAILURES)} failure(s)")
        return 1
    print("all SQL host checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
