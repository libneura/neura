#!/usr/bin/env python3
"""Exercise a standalone fullstack program from a read-only install with a real browser runtime.

python3 tests/project/standalone.py --neura build/neura --wasm build/wasm-runtime --browser /usr/bin/firefox
With a portable Linux build, add --docker IMAGE to repeat the requests in an unprivileged container.
Only the executable and a test configuration file are mounted. All probes run outside the container.
"""

import argparse
from contextlib import closing, contextmanager
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import socket
import sqlite3
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[2]
WINDOWS = os.name == "nt"
VERSION = {"Neura-Version": "1"}
WORKERS = ["--max-workers=1", "--ready-workers=1", "--worker-requests=4", "--request-timeout=30"]
TERMINATE = signal.CTRL_BREAK_EVENT if WINDOWS else signal.SIGTERM


def package(work, neura, wasm, output):
    project = work / "parts 木"
    shutil.copytree(ROOT / "examples/server/checked-parts", project, ignore=shutil.ignore_patterns("dist", ".neura"))
    manifest = project / "neura.toml"
    manifest.write_text(manifest.read_text().replace('kind = "web"', 'kind = "web"\nrouting = "history"'))
    runtime = work / "web"
    runtime.mkdir()
    for name in ("nvm.mjs", "nvm.wasm"):
        shutil.copyfile(wasm / name, runtime / name)
    for name in ("early.js", "boot.mjs", "dom.mjs", "fetch.mjs", "nvm.js", "ui.mjs", "ui-wire.mjs"):
        shutil.copyfile(ROOT / "hosts/web" / name, runtime / name)
    subprocess.run([neura, "build", "--target", "fullstack", "--update-lock", "--web-runtime", runtime],
                   cwd=project, check=True, timeout=600)
    subprocess.run([neura, "package", "--target", "fullstack", "--format", "standalone", "-o", output],
                   cwd=project, check=True, timeout=180)
    # No fallback to builder inputs on the next launch.
    shutil.rmtree(project)
    shutil.rmtree(runtime)


def request(port, path, status=200, headers=None, body=None):
    client = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    try:
        client.request("GET" if body is None else "POST", path, body=body, headers=headers or {})
        response = client.getresponse()
        data = response.read()
        assert response.status == status, (path, status, response.status, data[:200])
        return data, response.headers
    finally:
        client.close()


def verify(port, token, wasm, browsers):
    page, headers = request(port, "/")
    assert b"data-neura-ssr" in page and b"Browse parts" in page and b'id="neura-resume"' in page
    assert token.encode() not in page
    assert headers["Cache-Control"] == "no-store" and headers["Content-Security-Policy"]
    assert b"No such page." in request(port, "/unknown", headers={"Accept": "text/html"})[0]
    for path in ("/api/missing", "/server.json", "/__neura/dev", "/migrations/main/0001_create_parts.sql"):
        request(port, path, 404)
    match = re.search(rb'<script [^>]*id="neura-boot"[^>]*>([^<]+)</script>', page)
    assert match, page[:300]
    boot = json.loads(match[1])
    runtime, headers = request(port, "/" + boot["wasm"]["path"])
    assert headers["Content-Type"] == "application/wasm"
    assert runtime == (wasm / "nvm.wasm").read_bytes() and hashlib.sha256(runtime).hexdigest() == boot["wasm"]["digest"]
    stylesheet = re.search(rb'href="/?(styles/[^"]+[.]css)"', page)
    assert stylesheet and b"max-width" in request(port, "/" + stylesheet[1].decode())[0]
    path = "/api/parts/"
    action = path + "1/restock"
    auth = {**VERSION, "Authorization": "Bearer " + token, "Content-Type": "application/json"}
    change = b'{"amount":12}'
    assert json.loads(request(port, path, headers=VERSION)[0]) == [{"id": 1, "code": "bolt", "quantity": 0}]
    request(port, action, 401, VERSION, change)
    request(port, action, 409, {**auth, "Neura-Version": "2"}, change)
    # Disconnect while the sole worker is receiving a body. It must not
    # commit the action or hold the slot against the next request.
    with socket.create_connection(("127.0.0.1", port), timeout=10) as interrupted:
        interrupted.sendall((f"POST {action} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
                             f"Neura-Version: 1\r\nAuthorization: Bearer {token}\r\nContent-Type: application/json\r\n"
                             "Content-Length: 13\r\n\r\n").encode() + change[:-1])
    assert request(port, action, 200, auth, change)[0] == b"1"
    request(port, action, 401, VERSION, change)
    for _ in range(8):
        assert json.loads(request(port, path, headers=VERSION)[0])[0]["quantity"] == 12
    for browser in browsers:
        # The actual page must hydrate, navigate and complete a fetch.
        ready = """(() => {
            const app = document.querySelector("#app");
            if (document.documentElement.dataset.neuraState !== "running" || app.hasAttribute("data-neura-ssr"))
                return false;
            if (document.documentElement.dataset.neuraHydration !== "resumed")
                return "server-rendered page fell back to client rendering";
            if (location.pathname === "/" && !window.visited) {
                window.visited = true;
                app.querySelector('a[href="/parts"]').click();
            }
            return location.pathname === "/parts" && app.innerText.includes("12 in stock");
        })()"""
        result = subprocess.run(["node", ROOT / "tests/apps/web/load-page.mjs", browser,
                                 f"http://127.0.0.1:{port}/", "90", ready],
                                check=True, stdout=subprocess.PIPE, timeout=360)
        value = json.loads(result.stdout)["value"]
        assert value is True, (browser, value)
        print("verified browser load and navigation", browser)


def drain(service, log, port, admin, database, token):
    # Hold the writer lock to prevent the action from finishing until
    # after the launcher has relayed the shutdown request to the host.
    with closing(sqlite3.connect(database)) as db, closing(http.client.HTTPConnection("127.0.0.1", port, timeout=30)) as client:
        db.execute("BEGIN IMMEDIATE")
        client.request("POST", "/api/parts/1/restock", body=b'{"amount":1}',
                       headers={**VERSION, "Authorization": "Bearer " + token, "Content-Type": "application/json"})
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            metrics = request(admin, "/metrics")[0].splitlines()
            if b"neura_http_in_flight 1" in metrics and b"neura_workers_running 1" in metrics:
                break
            time.sleep(0.05)
        else:
            raise TimeoutError("restock did not reach the worker")
        service.send_signal(TERMINATE)
        while time.monotonic() < deadline:
            if b'"message":"draining"' in log.read_bytes():
                break
            time.sleep(0.05)
        else:
            raise TimeoutError("standalone did not start draining")
        # The POSIX launcher used to kill the host after ten seconds,
        # even with a longer drain timeout and a request in progress.
        if not WINDOWS:
            time.sleep(11)
        db.rollback()
        reply = client.getresponse()
        assert reply.status == 200 and reply.read() == b"1"


@contextmanager
def native(work, executable, config, token):
    scratch = work / "tmp ñ"
    scratch.mkdir()
    database = work / "data 木.db"
    env = {key: os.environ[key] for key in ("SystemRoot", "WINDIR") if key in os.environ}
    env.update(PATH="", TMPDIR=str(scratch), TMP=str(scratch), TEMP=str(scratch))
    log = work / "host.log"
    common = [executable, "--listen", "127.0.0.1:0", "--admin-listen", "127.0.0.1:0", "--config-file", config, *WORKERS]
    missing = subprocess.run(common, cwd=executable.parent, env=env, capture_output=True, timeout=60)
    assert missing.returncode and b"no url" in missing.stderr, missing.stderr
    assert not list(scratch.iterdir())
    if not WINDOWS and os.geteuid() != 0:
        result = subprocess.run(common, cwd=executable.parent, env=dict(env, TMPDIR=str(executable.parent)),
                                capture_output=True, timeout=60)
        assert result.returncode and b"private application directory" in result.stderr
    creation = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP} if WINDOWS else {}
    with log.open("wb") as output:
        service = subprocess.Popen([*common, "--sql-pool", f"main=sqlite:{database}"], cwd=executable.parent,
                                   env=env, stdout=output, stderr=subprocess.STDOUT, **creation)
        try:
            deadline = time.monotonic() + 90
            while service.poll() is None and time.monotonic() < deadline:
                data = log.read_bytes()
                port = re.search(rb"listening on http://127\.0\.0\.1:(\d+)", data)
                admin = re.search(rb"admin on http://127\.0\.0\.1:(\d+)", data)
                if port and admin and b"neura-server-host: ready" in data:
                    break
                time.sleep(0.1)
            else:
                raise RuntimeError(log.read_bytes()[-1500:])
            if not WINDOWS:
                service.send_signal(signal.SIGHUP)
                deadline = time.monotonic() + 15
                while service.poll() is None and time.monotonic() < deadline:
                    if b"reloaded the TLS certificate and key" in log.read_bytes():
                        break
                    time.sleep(0.1)
                else:
                    raise RuntimeError("standalone did not forward SIGHUP", log.read_bytes()[-1500:])
            yield int(port[1])
            drain(service, log, int(port[1]), int(admin[1]), database, token)
            assert service.wait(timeout=45) == 0, log.read_bytes()[-1500:]
        finally:
            if service.poll() is None:
                service.send_signal(TERMINATE)
                try:
                    service.wait(timeout=45)
                except subprocess.TimeoutExpired:
                    service.kill()
                    service.wait()
                    raise
    assert not list(scratch.iterdir())
    with closing(sqlite3.connect(database)) as db:
        assert db.execute("SELECT count(*) FROM neura_migrations").fetchone() == (2,)
        assert db.execute("SELECT quantity FROM parts").fetchone() == (13,)


@contextmanager
def container(image, executable, config):
    def docker(*args):
        return subprocess.check_output(["docker", *args], text=True, timeout=180,
                                       stderr=subprocess.STDOUT if args[0] == "logs" else None).strip()
    name = "neura-deploy-" + secrets.token_hex(8)
    program = "/srv/" + executable.name
    docker("run", "--detach", "--name", name, "--read-only", "--cap-drop=ALL", "--user=65534:65534",
           "--tmpfs", "/tmp:rw,exec,nosuid,nodev,size=256m", "--env", "PATH=", "--publish", "127.0.0.1::8080",
           "--mount", f"type=bind,src={executable.parent},dst=/srv,readonly", image,
           program, "--listen", "0.0.0.0:8080", "--sql-pool", "main=sqlite:/tmp/data.db",
           "--config-file", "/srv/" + config.name, *WORKERS)
    try:
        port = int(docker("port", name, "8080/tcp").rsplit(":", 1)[1])
        for _ in range(600):
            if "neura-server-host: ready" in docker("logs", name):
                break
            if docker("inspect", "-f", "{{.State.Running}}", name) != "true":
                raise RuntimeError("container exited before ready")
            time.sleep(0.1)
        else:
            raise TimeoutError("container startup")
        yield port
        docker("stop", "--time", "45", name)
        assert docker("inspect", "-f", "{{.State.ExitCode}}", name) == "0"
    finally:
        docker("rm", "-f", name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", required=True, type=Path)
    parser.add_argument("--wasm", required=True, type=Path)
    parser.add_argument("--browser", action="append", required=True)
    parser.add_argument("--docker")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="neura-deploy-") as scratch:
        work = Path(scratch).resolve()
        install = work / "install café"
        install.mkdir()
        executable = install / ("stock 猫.exe" if WINDOWS else "stock 猫")
        wasm = args.wasm.resolve()
        package(work, args.neura.resolve(), wasm, executable)
        token = secrets.token_hex(32)
        config = install / "operator.conf"
        config.write_text("auth.staff.token=" + token + "\n")
        executable.chmod(0o555)
        config.chmod(0o444)
        if not WINDOWS:
            install.chmod(0o555)
        try:
            with native(work, executable, config, token) as port:
                verify(port, token, wasm, args.browser)
            assert token.encode() not in (work / "host.log").read_bytes()
            if args.docker:
                with container(args.docker, executable, config) as port:
                    verify(port, token, wasm, args.browser)
        finally:
            if WINDOWS:
                executable.chmod(0o755)
                config.chmod(0o644)
            else:
                install.chmod(0o755)
        print("verified standalone fullstack package")


if __name__ == "__main__":
    main()
