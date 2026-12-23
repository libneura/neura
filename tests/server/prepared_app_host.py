"""Live Linux trusted-pinned App opt-in through the real native host."""

import hashlib
import http.client
import os
from pathlib import Path
import queue
import re
import select
import signal
import socket
import struct
import subprocess
import threading
import time


def worker_of(parent, previous=None):
    end = time.monotonic() + 2
    while time.monotonic() < end:
        for entry in Path("/proc").iterdir():
            if not entry.name.isdecimal() or int(entry.name) == previous:
                continue
            try:
                fields = (entry / "stat").read_text().rsplit(")", 1)[1].split()
                if int(fields[1]) == parent and fields[0] != "Z":
                    return int(entry.name)
            except (OSError, ValueError, IndexError):
                pass
        time.sleep(0.01)
    raise RuntimeError("no owned prepared host process")


def run(host, image):
    image = Path(image)
    pin = hashlib.sha256(image.read_bytes()).hexdigest()
    mode = [host, "--experimental-prepared-app"]
    unsupported = [
        [pin, "--listen", "0.0.0.0:0"],
        *([pin, "--listen", "127.0.0.1:0", *flag] for flag in (
            ["--listen", "127.0.0.1:0"], ["--tls-listen", "127.0.0.1:0"], ["--h2c"],
            ["--allow-env"], ["--allow-net"], ["--allow-fs"], ["--allow-http-client"],
            ["--admin-listen", "127.0.0.1:0"], ["--config", "auth=x"],
            ["--sql-pool", "restricted"], ["--web-render"], ["--record-dir", "."],
            ["--worker-start", "zygote"], ["--no-startup-check"], ["--request-timeout", "6"],
         )),
        ["0" * 64, "--listen", "127.0.0.1:0"],
    ]
    for params in unsupported:
        refused = subprocess.run([*mode, *params, str(image)], capture_output=True, text=True, timeout=4)
        assert refused.returncode != 0 and "listening" not in refused.stdout and "ready" not in refused.stdout, (
            params, refused.stdout, refused.stderr)
    args = [*mode, pin, "--listen", "127.0.0.1:0", "--max-in-flight", "1",
            "--request-timeout", "1", "--drain-timeout", "1", str(image)]
    with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        events = queue.Queue()

        def watch():
            for line in proc.stdout:
                events.put(line.strip())
            events.put(None)

        threading.Thread(target=watch, daemon=True).start()
        idle = None
        try:
            port = None
            end = time.monotonic() + 5
            while True:
                line = events.get(timeout=max(0.01, end - time.monotonic()))
                if line is None:
                    raise RuntimeError(f"prepared host failed startup: {proc.stderr.read()}")
                if "listening on http://127.0.0.1:" in line:
                    port = int(line.rsplit(":", 1)[1])
                if port is not None and line.endswith("prepared App ready"):
                    break

            def request(path, headers=None, method="GET", body=None):
                with socket.create_connection(("127.0.0.1", port), timeout=3) as raw:
                    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
                    conn.sock = raw
                    try:
                        conn.request(method, path, body, headers or {})
                        reply = conn.getresponse()
                        return reply.status, reply.read(), reply.getheader("Content-Type")
                    finally:
                        conn.close()

            def after_another(path):
                # The one slot (--max-in-flight 1) is free again only when the
                # last request's handler has ended, just after its client has
                # the answer. Until then the host answers 503.
                until = time.monotonic() + 1
                while (reply := request(path))[0] == 503 and time.monotonic() < until:
                    time.sleep(0.005)
                return reply

            def raw_request(target):
                raw = socket.create_connection(("127.0.0.1", port), timeout=3)
                raw.sendall(f"GET /?{target} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n\r\n".encode())
                return raw

            def raw_after_another(target, half_close=False):
                # As after_another, for a request whose socket the test keeps.
                until = time.monotonic() + 1
                while True:
                    raw = raw_request(target)
                    if half_close:
                        raw.shutdown(socket.SHUT_WR)
                    answered = select.select([raw], [], [], 0.05)[0]
                    if (not answered or not raw.recv(64, socket.MSG_PEEK).startswith(b"HTTP/1.1 503") or
                            time.monotonic() > until):
                        return raw
                    raw.close()
                    time.sleep(0.005)

            first_id = request("/?request-id")
            assert first_id[0] == 200 and re.fullmatch(rb"[0-9a-f]{16}-00000002", first_id[1]), first_id
            alpha = after_another("/?alpha")
            assert alpha == (200, b"/alpha", "text/plain; charset=utf-8"), alpha
            assert request("/?cross", {"Host": "rebinding.invalid"})[0] == 421
            for header in ("Authorization", "Cookie", "Origin", "Upgrade"):
                assert request("/?restricted", {header: "not-allowed"})[0] == 501
            assert request("/?body", method="POST", body=b"x")[0] >= 400

            with raw_after_another("half-close", half_close=True) as client:
                reply = http.client.HTTPResponse(client)
                reply.begin()
                assert reply.status == 200 and reply.read() == b"/half-close"

            # Exercise the actual server's mailbox at capacity. A reset
            # must not drop the physical credit early or await HTTP timeout.
            # Keep alpha/half-close far below the eight-assignment rollover.
            old_pid = worker_of(proc.pid)
            os.kill(old_pid, signal.SIGSTOP)
            with raw_after_another("reset") as client:
                assert request("/?overload")[0] == 503
                reset_at = time.monotonic()
                client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            assert request("/?physical-credit")[0] == 503
            # Owner observes the TCP reset, enforces bounded cleanup and
            # reaps the stopped process instead of waiting 1s for timeout.
            until = reset_at + 0.8
            while Path(f"/proc/{old_pid}").exists() and time.monotonic() < until:
                time.sleep(0.01)
            assert not Path(f"/proc/{old_pid}").exists(), "TCP reset did not cancel and reap the stopped worker"
            assert after_another("/?recovered")[:2] == (200, b"/recovered")
            recovered_id = after_another("/?request-id")
            assert recovered_id[0] == 200 and recovered_id[1][:16] == first_id[1][:16]
            assert int(recovered_id[1][17:], 16) > int(first_id[1][17:], 16)

            # Unlike the reset case, a live client gets one deadline
            # response, and the stalled physical generation still retires.
            timeout_pid = worker_of(proc.pid, old_pid)
            os.kill(timeout_pid, signal.SIGSTOP)
            with raw_after_another("deadline") as client:
                reply = http.client.HTTPResponse(client)
                reply.begin()
                assert reply.status == 504 and reply.read() == b""
            until = time.monotonic() + 1
            while Path(f"/proc/{timeout_pid}").exists() and time.monotonic() < until:
                time.sleep(0.01)
            assert not Path(f"/proc/{timeout_pid}").exists()
            assert after_another("/?ready-to-drain")[:2] == (200, b"/ready-to-drain")

            # A connected but idle peer does not keep the process alive
            # past drain. Process waits for supervised reap before exiting.
            new_pid = worker_of(proc.pid, timeout_pid)
            idle = socket.create_connection(("127.0.0.1", port), timeout=3)
            proc.send_signal(signal.SIGTERM)
            assert proc.wait(timeout=3) == 0
            assert not Path(f"/proc/{new_pid}").exists(), "drain left a worker behind"
        finally:
            if idle:
                idle.close()
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=3)


if __name__ == "__main__":
    import sys
    run(*sys.argv[1:])
