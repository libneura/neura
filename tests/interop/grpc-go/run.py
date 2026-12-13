#!/usr/bin/env python3
"""grpc-go 1.84's interop cases against Std.Net.Rpc, both directions, on loopback.

- grpc-go's interop client cases (tclient/main.go, which calls google.golang.org/grpc/interop's Do* functions)
  against testservice.nra's grpc.testing.TestService, served by Std.Net.Rpc.GrpcServer.
- testservice.nra's client for each case against grpc-go's official interop server.

The Go programs are built from the module cache only: GOPROXY=off, GOFLAGS=-mod=readonly and GOTOOLCHAIN=local,
so nothing is ever downloaded. Without a Go toolchain new enough for go.mod, or without the modules in the cache,
the test reports SKIP (status 77). CI has no Go, so there it is always skipped.
"""

import argparse
import os
import pathlib
import re
import shutil
import socket
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
SKIP = 77

BOTH = ["empty_unary", "large_unary", "client_streaming", "server_streaming", "ping_pong", "empty_stream",
        "custom_metadata", "status_code_and_message", "special_status_message", "unimplemented_method",
        "unimplemented_service", "cancel_after_begin", "cancel_after_first_response", "timeout_on_sleeping_server"]
GO_CLIENT_ONLY = ["health_check", "health_watch", "reflection_list"]


def version_of(go):
    try:
        out = subprocess.run([go, "env", "GOVERSION"], capture_output=True, text=True, timeout=60,
                             env=dict(os.environ, GOTOOLCHAIN="local")).stdout.strip()
    except (OSError, subprocess.TimeoutExpired):
        return None
    found = re.match(r"go(\d+)\.(\d+)(?:\.(\d+))?", out)
    return tuple(int(part or 0) for part in found.groups()) if found else None


def required_version():
    text = (HERE / "go.mod").read_text()
    found = re.search(r"^go (\d+)\.(\d+)(?:\.(\d+))?", text, re.M)
    return tuple(int(part or 0) for part in found.groups())


def find_go(explicit):
    """A Go toolchain at least as new as go.mod asks: the one given, `go` on PATH, or a toolchain the module cache
    already holds (golang.org/toolchain@...). None when there is none."""
    wanted = required_version()
    candidates = [explicit] if explicit else []
    on_path = shutil.which("go")
    if on_path:
        candidates.append(on_path)
    for go in candidates:
        version = version_of(go)
        if version and version >= wanted:
            return go
    caches = []
    if on_path:
        cache = subprocess.run([on_path, "env", "GOMODCACHE"], capture_output=True, text=True,
                               env=dict(os.environ, GOTOOLCHAIN="local")).stdout.strip()
        if cache:
            caches.append(pathlib.Path(cache))
    caches.append(pathlib.Path.home() / "go" / "pkg" / "mod")
    for cache in caches:
        for toolchain in sorted((cache / "golang.org").glob("toolchain@v0.0.1-go*")):
            go = toolchain / "bin" / "go"
            version = version_of(str(go)) if go.exists() else None
            if version and version >= wanted:
                return str(go)
    return None


def go_env(work):
    env = dict(os.environ)
    env.update(GOPROXY="off", GOFLAGS="-mod=readonly", GOSUMDB="off", GONOSUMDB="*", GOTOOLCHAIN="local",
               GOWORK="off", GOCACHE=str(work / "gocache"))
    return env


def free_port():
    probe = socket.socket()
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
    probe.close()
    return port


def last_line(result):
    text = (result.stdout + result.stderr).strip()
    return text.splitlines()[-1] if text else ""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--go")
    args = parser.parse_args()
    work = pathlib.Path(args.work)
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    go = find_go(args.go)
    if not go:
        print(f"SKIP: no Go toolchain at least go{'.'.join(map(str, required_version()))} (CI has no Go)")
        return SKIP
    env = go_env(work)
    listed = subprocess.run([go, "list", "-deps", "./tclient", "google.golang.org/grpc/interop/server"], cwd=HERE,
                            capture_output=True, text=True, env=env)
    if listed.returncode != 0:
        print("SKIP: the modules are not all in the module cache, and this test never downloads:",
              last_line(listed))
        return SKIP
    for output, package in [(work / "tclient", "./tclient"), (work / "server", "google.golang.org/grpc/interop/server")]:
        built = subprocess.run([go, "build", "-o", str(output), package], cwd=HERE, capture_output=True, text=True,
                               env=env)
        if built.returncode != 0:
            print(f"FAIL: go build {package}: {built.stdout}{built.stderr}")
            return 1
    image = work / "testservice.nvr"
    subprocess.run([args.neura, "build", str(HERE / "testservice.nra"), "-o", str(image)], check=True)
    results = []
    neura = subprocess.Popen([args.neura, "run", "--allow-net", str(image), "--", "server"], stdout=subprocess.PIPE,
                             text=True)
    try:
        address = neura.stdout.readline().strip()
        for case in BOTH + GO_CLIENT_ONLY:
            done = subprocess.run([str(work / "tclient"), address, case], capture_output=True, text=True, timeout=60)
            results.append(("grpc-go client -> Neura server", case, done.returncode == 0, last_line(done)))
    finally:
        neura.kill()
        neura.wait()
    port = free_port()
    server = subprocess.Popen([str(work / "server"), f"--port={port}"], stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL)
    try:
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", port), timeout=0.1).close()
                break
            except OSError:
                time.sleep(0.05)
        for case in BOTH:
            done = subprocess.run([args.neura, "run", "--allow-net", str(image), "--", "client", str(port), case],
                                  capture_output=True, text=True, timeout=60)
            results.append(("Neura client -> grpc-go server", case, done.returncode == 0, last_line(done)))
    finally:
        server.kill()
        server.wait()
    for direction, case, ok, detail in results:
        print(("PASS" if ok else "FAIL"), direction, case, "" if ok else detail)
    passed = sum(1 for result in results if result[2])
    print(passed, "of", len(results), "passed")
    shutil.rmtree(work, ignore_errors=True)
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
