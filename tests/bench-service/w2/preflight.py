#!/usr/bin/env python3
"""Bounded disposable PostgreSQL correctness check and live W2/W3 preflight."""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
from matrix import digest, read, write  # noqa: E402
sys.path.insert(0, str(ROOT / "w10"))
from drive import require_loopback_listener  # noqa: E402
from soak import resource_capture  # noqa: E402

W2 = ROOT / "w2"
W3 = ROOT / "w3"
AUDIT_SQL = """
SELECT json_build_object(
  'version', current_setting('server_version_num')::integer,
  'user', current_user, 'db', current_database(),
  'read_only', current_setting('transaction_read_only'),
  'statement_timeout', current_setting('statement_timeout'),
  'select', has_table_privilege('bench_w2.records', 'SELECT'),
  'write', has_table_privilege('bench_w2.records', 'INSERT,UPDATE,DELETE,TRUNCATE'),
  'fsync', current_setting('fsync'),
  'logged', (SELECT relpersistence = 'p' FROM pg_class WHERE oid='bench_w2.records'::regclass),
  'rows', (SELECT count(*) FROM bench_w2.records),
  'wrong_rows', (SELECT count(*) FROM bench_w2.records
    WHERE id NOT BETWEEN 0 AND 65535
      OR points <> (id::bigint * 17 + 3) % 100003 OR balance <> id::bigint * 29 - 500000));
"""
EXPLAIN_SQL = "EXPLAIN (FORMAT JSON) SELECT points, balance FROM bench_w2.records WHERE id = 7919::int4;"
NATIVE_READY = "neura-server-host: ready"


def check(pred, message):
    if not pred:
        raise ValueError(message)


def exact_w2_row(observed):
    return observed == dict(version=180007, user="w2_reader", db="w2", read_only="on",
                            statement_timeout="1s", select=True, write=False, fsync="on",
                            logged=True, rows=65536, wrong_rows=0)


def psql(pg, port, login, password, database, statements):
    env = {"PGPASSWORD": password, "PGCONNECT_TIMEOUT": "2", "PGSSLMODE": "disable",
           "LC_ALL": "C", "PATH": os.defpath}
    proc = subprocess.run([str(pg / "psql"), "-X", "-qAt", "-w", "-v", "ON_ERROR_STOP=1",
                           "-h", "127.0.0.1", "-p", str(port), "-U", login, "-d", database],
                          input=statements, capture_output=True, timeout=5, text=True, env=env)
    check(proc.returncode == 0, "trusted local PostgreSQL control query failed")
    return proc.stdout


def inspect_db(pg, port, pid, password):
    require_loopback_listener(pid, port)
    row = json.loads(psql(pg, port, "w2_reader", password, "w2", AUDIT_SQL))
    check(exact_w2_row(row), "W2 server/role/dataset read-only preconditions differ")
    explain = json.loads(psql(pg, port, "w2_reader", password, "w2", EXPLAIN_SQL))
    plan = explain[0]["Plan"]
    check(plan["Node Type"] == "Index Scan" and plan["Index Name"] == "records_pkey",
          "W2 planned lookup is not the pinned primary-key path")
    return dict(role_and_dataset=row, index_access=plan["Node Type"])


@contextmanager
def process(command, output, *, env=None, stop=signal.SIGTERM):
    with output.open("w+b") as log:
        child = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, start_new_session=True, env=env)
        try:
            yield child
        finally:
            if child.poll() is None:
                child.send_signal(stop)
                try:
                    child.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait(timeout=2)


def wait(callback, child, seconds=5):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        check(child.poll() is None, "fixture process exited before readiness")
        value = callback()
        if value:
            return value
        time.sleep(.025)
    raise ValueError("fixture readiness not established before deadline")


def ephemeral():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as lease:
        lease.bind(("127.0.0.1", 0))
        return lease.getsockname()[1]


def listener(pid, port):
    try:
        require_loopback_listener(pid, port)
    except (OSError, ValueError):
        return False
    return True


def endpoint(log, marker=None):
    # Bound log read even when a fixture keeps writing before ready.
    with log.open("rb") as handle:
        stdout = handle.read(65536).decode(errors="replace")
    if marker and marker not in stdout.splitlines():
        return None
    result = re.search(r"listening on http://127\.0\.0\.1:([0-9]{1,5})", stdout)
    return int(result.group(1)) if result else None


def smoke_wire(workload, port, path):
    check(workload == "w2", "fixture smoke uses W2's existing oracle")
    checked = subprocess.run([sys.executable, "-B", str(ROOT / "w1.py"), "--workload", workload,
                              "--port", str(port), "--count", "8", "--connections", "2",
                              "--output", str(path)], timeout=6, capture_output=True)
    check(checked.returncode == 0, "W2 response oracle rejected the fixture")
    return read(path)["summary"]["outcomes"]


def secret(path, value):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w", encoding="ascii") as handle:
        handle.write(value + "\n")


def java_inputs(classpath):
    files = []
    roots = []
    for entry in classpath.split(os.pathsep):
        check(entry, "empty Java classpath entry would import ambient files")
        path = Path(entry)
        if path.name == "*":
            files.extend(path.parent.glob("*.jar"))
        elif path.is_dir():
            roots.append(path)
        elif path.suffix == ".jar":
            files.append(path)
        else:
            raise ValueError("unsupported Java classpath item")
    checksums = {}
    for lock in (ROOT / "tomcat.sha256", W2 / "jdbc.sha256"):
        checksums.update((name, expected) for expected, name in
                         (line.split() for line in lock.read_text().splitlines()))
    check(len(files) == len(checksums) and {item.name for item in files} == set(checksums),
          "missing/extra Java pinned dependency")
    check(all(digest(item) == checksums[item.name] for item in files), "Java jar differs from pinned lock")
    check(len(roots) == 1 and (roots[0] / "TomcatRecord.class").is_file(), "actual W2 servlet class missing")
    return dict(servlet_class=digest(roots[0] / "TomcatRecord.class"), jars=checksums)


def smoke(args):
    check(args.confirm_disposable_loopback, "a fresh disposable cluster is explicitly required")
    check(shutil.disk_usage(Path(tempfile.gettempdir())).free >= 128 * 1024**2, "insufficient temp disk budget")
    pg = args.pg_bin.resolve()
    java = java_inputs(args.classpath)
    report = dict(classification="wire correctness on disposable localhost only", eligible=False,
                  engine_checks={}, java_artifacts=java)
    with tempfile.TemporaryDirectory(prefix="w2-local-scram-") as directory:
        work = Path(directory)
        data = work / "pg"
        admin, password = secrets.token_hex(24), secrets.token_hex(24)
        secret(work / "pg-pass", admin)
        build = subprocess.run([str(pg / "initdb"), "-D", str(data), "--locale=C", "--encoding=UTF8",
                                "--auth-host=scram-sha-256", "--auth-local=reject", "-U", "postgres",
                                "--pwfile=" + str(work / "pg-pass")],
                               timeout=20, capture_output=True)
        check(build.returncode == 0, "disposable cluster initialization failed")
        (work / "pg-pass").unlink()
        image = work / "record.nvr"
        built = subprocess.run([str(args.neura.resolve()), "build", str(W2 / "record.nra"), "-o", str(image)],
                               timeout=60, capture_output=True)
        check(built.returncode == 0, "Neura W2 build failed")
        # Never reuse a pre-existing cluster or process. The socket is
        # validated as owned by the freshly spawned PID before credentials.
        db_port = ephemeral()
        flags = [str(pg / "postgres"), "-D", str(data), "-h", "127.0.0.1", "-k", "", "-p", str(db_port),
                 "-c", "shared_buffers=16MB", "-c", "max_connections=20", "-c", "fsync=on"]
        with process(flags, work / "pg.log", stop=signal.SIGINT) as server:
            wait(lambda: listener(server.pid, db_port), server)
            # The unique new password consists only of our random hex digits.
            check(re.fullmatch("[a-f0-9]{48}", password), "invalid generated test password")
            bootstrap = f"""
CREATE ROLE w2_reader LOGIN NOSUPERUSER NOCREATEROLE NOCREATEDB NOREPLICATION NOBYPASSRLS PASSWORD '{password}';
CREATE DATABASE w2;
REVOKE ALL ON DATABASE w2 FROM PUBLIC;
GRANT CONNECT ON DATABASE w2 TO w2_reader;
"""
            wait(lambda: pg_ready(pg, db_port, admin), server)
            psql(pg, db_port, "postgres", admin, "postgres", bootstrap)
            psql(pg, db_port, "postgres", admin, "w2", (W2 / "seed.sql").read_text())
            report["postgres"] = inspect_db(pg, db_port, server.pid, password)
            env = dict(os.environ, NEURA_W2_PASSWORD=password)
            credentials = f"sql.w2.url=postgresql://w2_reader@127.0.0.1:{db_port}/w2?sslmode=disable&connect_timeout=1"
            commands = {
                "neura": ([str(args.host.resolve()), "--listen", "127.0.0.1:0", "--config", credentials,
                            "--config", "sql.w2.password_env=NEURA_W2_PASSWORD", "--config", "sql.w2.max_connections=8",
                            "--config", "sql.w2.max_waiting=64", "--config", "sql.w2.acquire_timeout=1",
                            str(image)], NATIVE_READY),
                "java": ([args.java, "-Djava.net.preferIPv4Stack=true", "-Xmx256m", "-XX:ActiveProcessorCount=2",
                           "-Djdk.virtualThreadScheduler.parallelism=2", "-Djdk.virtualThreadScheduler.maxPoolSize=2",
                           "-cp", args.classpath, "TomcatRecord", "0", "128", "128", str(work / "java"), str(db_port)], None),
            }
            (work / "java").mkdir(mode=0o700)
            for engine, (command, ready) in commands.items():
                log = work / f"{engine}.log"
                with process(command, log, env=env) as host:
                    port = wait(lambda: endpoint(log, ready), host)
                    ownership = "listener FD checked"
                    try:
                        require_loopback_listener(host.pid, port)
                    except PermissionError:
                        # Host secrets intentionally hide /proc/exe and FD
                        # links. For this owned smoke only, its stdout and
                        # live Popen identity attest the ephemeral bind.
                        check(host.poll() is None, "fixture host exited during listener verification")
                        ownership = "owned host startup observed; protected listener FD not inspectable"
                    report["engine_checks"][engine] = dict(
                        outcomes=smoke_wire("w2", port, work / f"{engine}.json"), ownership=ownership)
        report["hashes"] = dict(neura=digest(args.neura.resolve()), host=digest(args.host.resolve()),
                                image=digest(image), postgres=digest(pg / "postgres"),
                                fixture=digest(W2 / "record.nra"), seed=digest(W2 / "seed.sql"),
                                java_fixture=digest(W2 / "TomcatRecord.java"))
    return report


def pg_ready(pg, port, password):
    try:
        return psql(pg, port, "postgres", password, "postgres", "SELECT 1;").strip() == "1"
    except (ValueError, subprocess.TimeoutExpired):
        return False


def controlled(args):
    manifest = read(args.manifest)
    profile = read((W2 if args.workload == "w2" else W3) / "profile.json")
    result = dict(workload=args.workload, engine=args.engine, commit=args.commit,
                  manifest_sha256=digest(args.manifest), eligible_for_preflight=False, blockers=[],
                  notice="Preflight only; no controlled benchmark or performance result.")

    def verify(name, action):
        try:
            result[name] = action()
        except (OSError, ValueError, KeyError, TypeError, subprocess.TimeoutExpired) as error:
            result["blockers"].append(f"{name}: {error}")

    def profile_and_artifacts():
        check(manifest["profile"] == profile and manifest["settings"]["neura_revision"] == args.commit,
              "exact frozen profile or candidate revision differs")
        material = {}
        for item in args.artifact:
            name, path = item.split("=", 1)
            check(name not in material, "duplicate artifact binding")
            material[name] = digest(Path(path))
        mandatory = {"neura", "java", "generator", "image"} | (
            {"postgres", "seed"} if args.workload == "w2" else {"downstream"})
        check(mandatory <= material.keys(), "required fixture/runtime artifact is missing")
        check(all(manifest["artifacts"][name] == actual for name, actual in material.items()),
              "manifest artifact digest does not match file")
        return material

    def domains():
        return resource_capture({"service": dict(cgroup=args.service_cgroup, pid=args.service_pid),
                                 "generator": dict(cgroup=args.generator_cgroup, pid=args.generator_pid),
                                 "downstream": dict(cgroup=args.dependency_cgroup, pid=args.dependency_pid)})

    verify("artifact_identities", profile_and_artifacts)
    verify("resource_domains", domains)
    if args.workload == "w2":
        if args.pg_bin is None or args.w2_password_file is None or len(args.dependency_port) != 1:
            result["blockers"].append("postgres: local PostgreSQL tools, scoped SCRAM password file and one port required")
        elif "resource_domains" in result and "artifact_identities" in result:
            password = args.w2_password_file
            def pg_checks():
                check(digest(args.pg_bin / "postgres") == result["artifact_identities"]["postgres"],
                      "manifest does not pin the PostgreSQL executable used for preflight")
                check(password.stat().st_size <= 512 and password.stat().st_mode & 0o077 == 0,
                      "credential file is not a small private fixture credential")
                return inspect_db(args.pg_bin, args.dependency_port[0], args.dependency_pid,
                                  password.read_text().rstrip("\n"))
            verify("postgres", pg_checks)
        else:
            result["blockers"].append("postgres: live checks withheld until domains and artifacts qualify")
    elif len(args.dependency_port) != 3 or len(set(args.dependency_port)) != 3:
        result["blockers"].append("origins: exactly three distinct owned loopback ports required")
    elif "resource_domains" in result and "artifact_identities" in result:
        def origins():
            for port in args.dependency_port:
                require_loopback_listener(args.dependency_pid, port)
            return "three independently budgeted reachable-listener identities checked"
        verify("origins", origins)
    else:
        result["blockers"].append("origins: live checks withheld until domains and artifacts qualify")
    if not result["blockers"]:
        def wire():
            require_loopback_listener(args.service_pid, args.port)
            if args.workload == "w3":
                run = subprocess.run([sys.executable, "-B", str(W3 / "probe.py"), "--port", str(args.port)],
                                     capture_output=True, timeout=15)
                check(run.returncode == 0, "existing W3 wire/fault probe failed")
                return "existing W3 probe passed"
            with tempfile.TemporaryDirectory(prefix="w2-controlled-preflight-") as location:
                return smoke_wire("w2", args.port, Path(location) / "wire.json")
        verify("wire", wire)
    else:
        result["blockers"].append("wire: withheld until controlled preconditions pass")
    result["eligible_for_preflight"] = not result["blockers"]
    return result


def paired(neura, java):
    failures = []
    if (neura.get("engine"), java.get("engine")) != ("neura", "java"):
        failures.append("expected one result for each correctly named runtime")
    if not neura.get("eligible_for_preflight") or not java.get("eligible_for_preflight"):
        failures.append("one or both real-domain preflights were blocked")
    else:
        for field in ("artifact_identities", "workload", "commit", "manifest_sha256"):
            if neura[field] != java[field]:
                failures.append(f"paired {field} differed")
        a, b = neura["resource_domains"], java["resource_domains"]
        for field in ("boot_id", "topology"):
            if a[field] != b[field]:
                failures.append(f"paired {field} differed")
        for role in ("service", "generator", "downstream"):
            keys = ("cpus", "quota_us", "period_us", "memory_bytes", "swap_bytes")
            if any(a[role][key] != b[role][key] for key in keys):
                failures.append(f"paired {role} domain budget differed")
    return dict(paired_preflight_passed=not failures, blockers=failures,
                competitive_eligible=False, note="Readiness and resource checks only; no load or comparative claim.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subs = parser.add_subparsers(dest="command", required=True)
    probe = subs.add_parser("smoke")
    for key in ("pg-bin", "neura", "host", "output"):
        probe.add_argument(f"--{key}", type=Path, required=True)
    probe.add_argument("--java", default="java")
    probe.add_argument("--classpath", required=True)
    probe.add_argument("--confirm-disposable-loopback", action="store_true", required=True)
    controlled_run = subs.add_parser("controlled")
    controlled_run.add_argument("--workload", choices=("w2", "w3"), required=True)
    controlled_run.add_argument("--engine", choices=("neura", "java"), required=True)
    controlled_run.add_argument("--confirm-disposable-loopback", action="store_true", required=True)
    controlled_run.add_argument("--artifact", action="append", default=[])
    controlled_run.add_argument("--manifest", type=Path, required=True)
    controlled_run.add_argument("--commit", required=True)
    controlled_run.add_argument("--output", type=Path, required=True)
    controlled_run.add_argument("--port", type=int, required=True)
    controlled_run.add_argument("--dependency-port", type=int, action="append", default=[])
    controlled_run.add_argument("--pg-bin", type=Path)
    controlled_run.add_argument("--w2-password-file", type=Path)
    for role in ("service", "generator", "dependency"):
        controlled_run.add_argument(f"--{role}-pid", type=int, required=True)
        controlled_run.add_argument(f"--{role}-cgroup", required=True)
    pair = subs.add_parser("pair")
    for key in ("neura", "java", "output"):
        pair.add_argument(f"--{key}", type=Path, required=True)
    args = parser.parse_args()
    if args.output.exists():
        parser.error("need a fresh output path")
    if args.command == "controlled" and (
            not re.fullmatch("[0-9a-f]{40}", args.commit)
            or not all(1 <= port <= 65535 for port in [args.port, *args.dependency_port])):
        parser.error("full commit and valid numeric loopback port required")
    try:
        if args.command == "pair":
            report = paired(read(args.neura), read(args.java))
            write(args.output, report)
            return int(not report["paired_preflight_passed"])
        report = smoke(args) if args.command == "smoke" else controlled(args)
        write(args.output, report)
        return int(args.command == "controlled" and not report["eligible_for_preflight"])
    except (OSError, ValueError, KeyError, TypeError, subprocess.TimeoutExpired) as error:
        print(f"W2/W3 preflight unavailable: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
