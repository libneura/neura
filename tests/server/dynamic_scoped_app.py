"""Drive real loopback HTTP through the internal dynamic scoped-heap fixture."""

import http.client
import queue
import signal
import socket
import struct
import subprocess
import threading
import time


def run(fixture, image):
    with subprocess.Popen([fixture, image], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        events = queue.Queue()

        def collect():
            for line in proc.stdout:
                events.put(line.strip())
            events.put(None)

        threading.Thread(target=collect, daemon=True).start()

        def expect(prefix, within=2):
            deadline = time.monotonic() + within
            while time.monotonic() < deadline:
                line = events.get(timeout=max(0.01, deadline - time.monotonic()))
                if line is None:
                    raise RuntimeError(f"dynamic fixture terminated before {prefix}: {proc.stderr.read()}")
                if line.startswith(prefix):
                    return line
            raise RuntimeError(f"dynamic fixture did not announce {prefix}")

        handles = []
        try:
            port = int(expect("dynamic scoped App ready ").rsplit(" ", 1)[1])
            keep = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
            handles.append(keep)

            def request(query):
                keep.request("GET", "/?" + query)
                reply = keep.getresponse()
                return reply.status, reply.read(), reply.getheader("Content-Type")

            def raw(query):
                client = socket.create_connection(("127.0.0.1", port), timeout=3)
                handles.append(client)
                client.sendall(f"GET /?{query} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n\r\n".encode())
                return client

            def read(client):
                reply = http.client.HTTPResponse(client)
                reply.begin()
                return reply.status, reply.read()

            assert request("alpha") == (200, b"alpha:11", "text/plain; charset=utf-8")
            original_connection = keep.sock
            assert request("beta")[:2] == (200, b"beta:12") and keep.sock is original_connection
            half = raw("half")
            half.shutdown(socket.SHUT_WR)
            assert read(half) == (200, b"half:13")
            half.close()

            rst = raw("hold-reset")
            expect("held /?hold-reset")
            timeout = raw("hold-timeout")
            expect("held /?hold-timeout")
            queued = raw("queued")
            expect("queued HTTP work")
            assert request("overload")[0] == 503 and keep.sock is original_connection
            rst.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            rst.close()
            expect("cancel /?hold-reset")
            assert read(queued) == (200, b"queued:14")
            queued.close()
            assert read(timeout) == (504, b"")
            timeout.close()
            expect("cancel /?hold-timeout")
            assert request("healthy-peer")[:2] == (200, b"healthy-peer:15")

            # More requests than there are immutable scopes, worker credits
            # or old v1 assignments; no declared guest request count.
            for i in range(12):
                assert request(f"later-{i}")[:2] == (200, f"later-{i}:{16+i}".encode())
                assert keep.sock is original_connection

            active = raw("hold-drain")
            expect("held /?hold-drain")
            proc.send_signal(signal.SIGTERM)
            expect("cancel /?hold-drain")
            assert proc.wait(timeout=2) == 0, proc.stderr.read()
            active.close()
        finally:
            for handle in handles:
                handle.close()
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=3)


    # A fault after the guest acknowledged one response must fail both
    # still-owned HTTP requests, not publish staged success or restart
    # the shared heap on a different process.
    with subprocess.Popen([fixture, image], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        events = queue.Queue()

        def collect():
            for line in proc.stdout:
                events.put(line.strip())
            events.put(None)

        threading.Thread(target=collect, daemon=True).start()
        try:
            line = events.get(timeout=3)
            assert line and line.startswith("dynamic scoped App ready "), line
            port = int(line.rsplit(" ", 1)[1])
            with socket.create_connection(("127.0.0.1", port), timeout=3) as peer:
                peer.sendall(f"GET /?hold-fault-peer HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n\r\n".encode())
                assert events.get(timeout=2) == "held /?hold-fault-peer"
                trigger = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
                try:
                    trigger.request("GET", "/?trap")
                    response = trigger.getresponse()
                    assert response.status == 502 and response.read() == b""
                finally:
                    trigger.close()
                abandoned = http.client.HTTPResponse(peer)
                abandoned.begin()
                assert abandoned.status == 502 and abandoned.read() == b""
                assert proc.wait(timeout=2) == 1
                assert "fixture App trapped" in proc.stderr.read()
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=3)
