#!/usr/bin/env python3
"""Compare an actual SDK Std.App image through the installed CLI and local mux worker.

The default CLI listener remains the existing v1 implementation. Also
check local protocol fixtures and, where supported, the explicitly enabled
native host's restricted loopback App route.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import http.client
from pathlib import Path
import queue
import signal
import subprocess
import threading
import time

import prepared_app_host
import prepared_native_route_matrix


def http_outputs(neura, image, extra=()):
    with subprocess.Popen(
        [neura, "serve", str(image), "--listen", "127.0.0.1:0", *extra],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    ) as process:
        events = queue.Queue()

        def watch():
            for line in process.stdout:
                events.put(line.strip())
            events.put(None)

        reader = threading.Thread(target=watch, daemon=True)
        reader.start()
        try:
            port = None
            ready_by = time.monotonic() + 15
            while True:
                remaining = ready_by - time.monotonic()
                if remaining <= 0:
                    raise RuntimeError("neura serve did not become ready within 15 seconds")
                line = events.get(timeout=remaining)
                if line is None:
                    raise RuntimeError("neura serve closed before becoming ready")
                if "listening on http://127.0.0.1:" in line:
                    port = int(line.rsplit(":", 1)[1])
                if port is not None and line.endswith("ready"):
                    break

            def request(query):
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                try:
                    connection.request("GET", f"/?{query}")
                    response = connection.getresponse()
                    content_type = response.getheader("Content-Type")
                    if response.status != 200 or content_type != "text/plain; charset=utf-8":
                        raise RuntimeError(f"{query}: unexpected response {response.status} {content_type!r}")
                    return response.read().decode("utf-8")
                finally:
                    connection.close()

            with ThreadPoolExecutor(max_workers=2) as clients:
                outputs = list(clients.map(request, ("alpha", "beta")))
        finally:
            if process.poll() is None:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        if process.returncode != 0:
            raise RuntimeError(f"neura serve failed to drain: {process.returncode}")
        return outputs


def config_provider_boundary(host, sdk, compiler, source, work):
    configured = (work / "prepared-config-boundary.nvr").resolve()
    fixture = Path(source).with_name("prepared-config-boundary.nra")
    subprocess.run([compiler, "build", fixture, "-o", configured], check=True, timeout=35)
    # Exact same image has a real configuration binding on v1. It is not
    # merely malformed/unsupported source, and no private fixture handles it.
    v1 = http_outputs(sdk, configured, ("--config", "provider_probe=disposable-fixture-value"))
    if v1 != ["disposable-fixture-value:alpha", "disposable-fixture-value:beta"]:
        raise RuntimeError(f"ordinary HTTP App did not use its scoped configuration: {v1}")
    rejected = subprocess.run(prepared_native_route_matrix.command(host, configured),
                              capture_output=True, text=True, timeout=8)
    if rejected.returncode == 0 or "listening" in rejected.stdout or "ready" in rejected.stdout or \
            "authenticate" not in rejected.stderr:
        raise RuntimeError(f"pinned App with config import did not fail at prepared activation: {rejected}")
    print("owner-local prepared provider contract preserves v1 App configuration and refuses it before readiness")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--compiler-neura", help="SDK dispatcher; uses --neura by default")
    parser.add_argument("--worker-fixture", required=True)
    parser.add_argument("--server-host", help="real server host executable for prepared worker launch")
    parser.add_argument("--source", required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    image = (args.work / "bodyless-app.nvr").resolve()
    subprocess.run([args.compiler_neura or args.neura, "build", args.source, "-o", str(image)],
                   check=True, timeout=35)
    legacy = http_outputs(args.neura, image)
    mux = subprocess.run([args.worker_fixture, "--verify-app", str(image)], check=True,
                         capture_output=True, text=True, timeout=20).stdout.splitlines()
    if legacy != mux or mux != ["/alpha", "/beta"]:
        raise RuntimeError(f"isolated App replies differ: v1={legacy}, mux={mux}")
    native_mux = subprocess.run([args.worker_fixture, "--verify-app-native", str(image)], check=True,
                                capture_output=True, text=True, timeout=20).stdout.splitlines()
    if native_mux != legacy:
        raise RuntimeError(f"native fixture responses differ: v1={legacy}, native={native_mux}")
    ingress = (args.work / "bounded-ingress-app.nvr").resolve()
    subprocess.run([args.compiler_neura or args.neura, "build",
                    Path(args.source).with_name("mux-bounded-ingress.nra"), "-o", str(ingress)],
                   check=True, timeout=35)
    forbidden = (args.work / "bounded-ingress-forbidden-config.nvr").resolve()
    subprocess.run([args.compiler_neura or args.neura, "build",
                    Path(args.source).with_name("prepared-config-boundary.nra"), "-o", str(forbidden)],
                   check=True, timeout=35)
    subprocess.run([args.worker_fixture, "--verify-bounded-ingress", str(ingress), str(forbidden)],
                   check=True, timeout=20)
    subprocess.run([args.worker_fixture, "--verify-credited-ingress", str(ingress)], check=True, timeout=20)
    subprocess.run([args.worker_fixture, "--verify-native-lifecycle", str(image)], check=True, timeout=20)
    subprocess.run([args.worker_fixture, "--verify-http-mailbox", str(image)], check=True, timeout=20)
    if args.server_host:
        prepared = subprocess.run([args.worker_fixture, "--verify-prepared-worker", args.server_host, str(image)],
                                  check=True, capture_output=True, text=True, timeout=25)
        if "prepared worker activation unavailable" not in prepared.stdout:
            prepared_app_host.run(args.server_host, image)
            config_provider_boundary(args.server_host, args.neura, args.compiler_neura or args.neura,
                                     args.source, args.work)
            prepared_native_route_matrix.run(
                args.server_host, args.compiler_neura or args.neura, image,
                Path(args.source).with_name("prepared-network-denied.nra.in"),
                args.work / "native-boundary",
            )
        else:
            print(prepared.stdout.strip())
    print("matching Std.App output through v1 and NWM2; live HTTP mailbox lifetime checks passed")


if __name__ == "__main__":
    main()
