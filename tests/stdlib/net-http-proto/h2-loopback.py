#!/usr/bin/env python3
"""Public HTTP/2 frame output over real, verified TLS on private loopback."""

import argparse
import concurrent.futures
import pathlib
import re
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time


def run(command, timeout=30):
    result = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
    assert result.returncode == 0, (command, result.returncode, result.stdout, result.stderr)
    return result.stdout


def receive_exact(connection, size):
    data = bytearray()
    while len(data) < size:
        chunk = connection.recv(size - len(data))
        assert chunk, ("truncated peer data", size, len(data))
        data.extend(chunk)
    return bytes(data)


def frame(connection):
    head = receive_exact(connection, 9)
    size = int.from_bytes(head[:3], "big")
    assert size <= 16384, size
    return head[3], head[4], int.from_bytes(head[5:], "big"), receive_exact(connection, size)


def serve(listener, context, case, release):
    try:
        accepted = listener.accept()[0]
    except TimeoutError:
        # In cancel-connect the cancel can reach the connect before it has made its TCP connection: the connect's
        # worker loads the CA bundle first, and checks the cancel before each address it connects to, so a
        # cancelled connect may never reach this listener. Only there, and only once the client has finished,
        # does no connection count as the client having cancelled first. cancel-close cancels only after its
        # connect has completed, so a connection always arrives there.
        if case == "cancel-connect" and release.is_set():
            return
        raise
    with accepted:
        accepted.settimeout(5)
        accepted.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        if case in {"handshake-timeout", "cancel-connect"}:
            assert release.wait(10), "harness did not release silent peer"
            return
        # In wrong-alpn the client finishes its handshake, sees that h2 was not selected, sends close_notify and
        # closes without reading the rest (TLS 1.3 session tickets the server writes after the client's Finished).
        # Closing a socket with unread data resets the connection, so the server's ticket write or its read can
        # fail with a reset (Windows reports it as WinError 10053, ConnectionAbortedError): that only means the
        # client left. The case's checks are the client's result (h2.alpn) and that no preface arrived. A clean
        # end must be a close_notify, so ragged EOFs are not suppressed for this case; on Windows the reset also
        # discards what this end has not read yet, the close_notify included, and the end of stream without a
        # TLS shutdown that results is accepted there.
        left = (ConnectionAbortedError, ConnectionResetError) if case == "wrong-alpn" else ()
        if case == "wrong-alpn" and sys.platform == "win32":
            left += (ssl.SSLEOFError,)
        try:
            connection = context.wrap_socket(accepted, server_side=True,
                                             suppress_ragged_eofs=case != "wrong-alpn")
        except (ConnectionError, ssl.SSLEOFError):
            # In these cases the client ends the connection itself, as soon as it has seen the certificate or the
            # protocol the server chose. Its handshake can be complete while this end is still finishing its own
            # (sending session tickets), and it closes without a TLS shutdown; on Windows the close then reaches
            # this end as an aborted connection or as an end of stream under the handshake. No preface was read
            # then either; what the client reported is checked by the caller.
            if case in {"wrong-hostname", "untrusted", "default-trust", "wrong-alpn"}:
                return
            raise
        except ssl.SSLError:
            if case in {"wrong-hostname", "untrusted", "default-trust"}:
                return
            raise
        with connection:
            if case in {"wrong-hostname", "untrusted", "default-trust"}:
                raise AssertionError("unverified connection completed")
            if case == "wrong-alpn":
                try:
                    received = connection.recv(1)
                except left:
                    # The client's close reached this end as a reset (on Windows also as an end of stream
                    # without a TLS shutdown), with nothing read before it.
                    received = b""
                assert received == b"", "preface sent without h2 ALPN"
                return
            assert connection.selected_alpn_protocol() == "h2"
            assert receive_exact(connection, 24) == b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
            assert frame(connection) == (4, 0, 0, struct.pack(">HIHI", 2, 0, 1, 0))
            if case == "blocked-write":
                # The harness releases us only after the bounded client write
                # has failed, so an early close cannot impersonate a timeout.
                assert release.wait(20), "harness did not release non-reading peer"
                return
            connection.sendall(b"\0\0\0\x04\0\0\0\0\0")
            if case in {"close-timeout", "cancel-close"}:
                assert frame(connection) == (7, 0, 0, b"\0" * 8)
                assert release.wait(10), "harness did not release non-closing peer"
                return
            assert frame(connection) == (6, 0, 0, b"12345678")
            assert frame(connection) == (250, 0, 0, b"abc")
            assert frame(connection) == (7, 0, 0, b"\0" * 8)
            connection.unwrap().close()


def assert_heartbeat_during_wait(trace, service, error):
    requests = []
    completions = {}
    lines = trace.read_text(encoding="utf-8").splitlines()
    for index, line in enumerate(lines):
        if line.startswith("request "):
            request = re.fullmatch(r"request (\S+) \d+ (.*) task (\d+) tick (\d+)(?: (\w+))?", line)
            assert request, line
            name, arguments, task, issued, overlap = request.groups()
            requests.append((name, arguments, task, int(issued), overlap, lines[index + 1]))
        elif line.startswith("deliver "):
            _, tick, request_id, *flags = line.split()
            completions[int(request_id)] = (int(tick), flags)
    stalled = [(i, request) for i, request in enumerate(requests)
               if request[0] == "neura.net.tls." + service and request[-1] == f"error {error}"]
    assert len(stalled) == 1, (service, error, [(r[0], r[-1]) for r in requests if r[-1].startswith("error")])
    index, (_, _, task, issued, overlap, _) = stalled[0]
    assert overlap == "cancellable", (service, overlap)
    delivered, flags = completions[index]
    assert flags == (["cancelled"] if error == 15 else []), (service, flags)
    assert any(name == "neura.console.write_line" and args == '["heartbeat"]' and other != task
               and issued < tick < delivered for name, args, other, tick, _, _ in requests), (
        service, task, issued, delivered, [request[:4] for request in requests if "console" in request[0]])


def check_overlap(args, root, cert, key):
    image = root / "h2-overlap.nvr"
    source = pathlib.Path(__file__).with_name("loopback") / "h2-overlap-client.nra"
    run([str(args.compiler or args.neura), "build", str(source), "-o", str(image)])
    runner = [str(args.neura), "run", str(image)]
    scenarios = [
        ("handshake-timeout", "connect_overlapped", "TimedOut", 12),
        ("blocked-write", "write_overlapped", "TimedOut", 12),
        ("close-timeout", "read_overlapped", "TimedOut", 12),
        ("cancel-connect", "connect_overlapped", "Cancelled", 15),
        ("cancel-close", "read_overlapped", "Cancelled", 15),
    ]
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.set_alpn_protocols(["h2"])
    context.load_cert_chain(cert, key)
    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
        for case, service, expected, error in scenarios:
            trace = root / f"{case}.trace"
            with socket.socket() as listener:
                listener.bind(("127.0.0.1", 0))
                listener.settimeout(5)
                listener.listen(1)
                release = threading.Event()
                future = pool.submit(serve, listener, context, case, release)
                target = f"127.0.0.1:{listener.getsockname()[1]}"
                arguments = ["--", case, target, str(cert)]
                try:
                    actual = run(runner + ["--record", str(trace)] + arguments, timeout=25)
                finally:
                    release.set()
                future.result(timeout=5)
            assert [line for line in actual.splitlines() if line != "heartbeat"] == [expected], (case, actual)
            assert_heartbeat_during_wait(trace, service, error)
            print(f"PASS h2-{case}-heartbeat", flush=True)
            if case in {"handshake-timeout", "cancel-connect"}:
                assert run(runner + ["--replay", str(trace)] + arguments) == actual
                print(f"PASS h2-{case}-replay", flush=True)


def quiet_peer(listener, context, release):
    """Takes one connection (over TLS with `context`), sends SETTINGS after the client's preface, acknowledges the
    client's SETTINGS and then sends nothing until released or the client closes."""
    accepted = listener.accept()[0]
    with accepted:
        connection = context.wrap_socket(accepted, server_side=True) if context else accepted
        with connection:
            connection.settimeout(0.2)
            buffered = b""
            sent = False
            while not release.is_set():
                try:
                    chunk = connection.recv(65536)
                except (TimeoutError, socket.timeout):
                    continue
                except (OSError, ssl.SSLError):
                    return
                if not chunk:
                    return
                buffered += chunk
                if not sent and len(buffered) >= 24:
                    assert buffered[:24] == b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
                    buffered = buffered[24:]
                    connection.sendall(b"\0\0\0\x04\0\0\0\0\0")
                    sent = True
                while sent and len(buffered) >= 9:
                    size = int.from_bytes(buffered[:3], "big")
                    if len(buffered) < 9 + size:
                        break
                    if buffered[3] == 4 and not buffered[4] & 1:
                        connection.sendall(b"\0\0\0\x04\x01\0\0\0\0")
                    buffered = buffered[9 + size:]


def check_quiet(args, root, cert, key):
    """An H2Client stream whose server stays silent ends with TimedOut after the transport's own read timeout, the
    same over h2c and over TLS, and over TLS also when the program leaves the TLS stream's read timeout at zero,
    which a TLS stream reads as its 30-second default."""
    image = root / "h2-quiet.nvr"
    source = pathlib.Path(__file__).with_name("loopback") / "h2-quiet-client.nra"
    run([str(args.compiler or args.neura), "build", str(source), "-o", str(image)])
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.set_alpn_protocols(["h2"])
    context.load_cert_chain(cert, key)
    scenarios = [("tcp", 1000, {"TimedOut 1"}), ("tls", 1000, {"TimedOut 1"}), ("tls", 0, {"TimedOut 29", "TimedOut 30"})]
    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
        for mode, read_ms, expected in scenarios:
            with socket.socket() as listener:
                listener.bind(("127.0.0.1", 0))
                listener.settimeout(10)
                listener.listen(1)
                release = threading.Event()
                future = pool.submit(quiet_peer, listener, context if mode == "tls" else None, release)
                address = f"127.0.0.1:{listener.getsockname()[1]}"
                try:
                    actual = run([str(args.neura), "run", str(image), "--", mode, address, str(read_ms), str(cert)],
                                 timeout=45).strip()
                finally:
                    release.set()
                future.result(timeout=5)
            assert actual in expected, (mode, read_ms, actual, expected)
            print(f"PASS h2-quiet-{mode}-{read_ms}ms: {actual} s", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", type=pathlib.Path, required=True)
    parser.add_argument("--compiler", type=pathlib.Path,
                        help="another neura, of the same sources, that only compiles the test's programs; a sanitizer "
                             "build takes a Release one, since its own can need longer than the 30 seconds of a build")
    parser.add_argument("--openssl", type=pathlib.Path, required=True)
    parser.add_argument("--hpack", action="store_true", help="also verify pure codec recording with all capabilities denied")
    args = parser.parse_args()
    if args.compiler:
        # What a sanitizer would report while it compiles these programs is not looked for here. Running them is.
        print(f"NOTE: {args.compiler} compiles the programs, {args.neura} runs them", flush=True)
    with tempfile.TemporaryDirectory(prefix="neura-h2-loopback-") as directory:
        root = pathlib.Path(directory)
        cert, key = root / "server.pem", root / "server.key"
        run([str(args.openssl), "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
             "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
             "-keyout", str(key), "-out", str(cert)])
        image = root / "h2.nvr"
        source = pathlib.Path(__file__).with_name("loopback") / "h2-client.nra"
        run([str(args.compiler or args.neura), "build", str(source), "-o", str(image)])
        runner = [str(args.neura), "run", str(image)]
        cases = {"round-trip": "ok", "wrong-hostname": "PermissionDenied", "untrusted": "PermissionDenied",
                 "default-trust": "PermissionDenied", "wrong-alpn": "h2.alpn", "handshake-timeout": "TimedOut",
                 "blocked-write": "TimedOut", "close-timeout": "TimedOut", "refused": "ConnectionRefused"}
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            for case, expected in cases.items():
                context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
                context.minimum_version = ssl.TLSVersion.TLSv1_2
                context.set_alpn_protocols(["http/1.1" if case == "wrong-alpn" else "h2"])
                context.load_cert_chain(cert, key)
                trace = root / "h2.trace"
                with socket.socket() as listener:
                    listener.bind(("127.0.0.1", 0))
                    listener.settimeout(5)
                    address = f"127.0.0.1:{listener.getsockname()[1]}"
                    name = "wrong.test" if case == "wrong-hostname" else "localhost"
                    arguments = ["--", case, address, "" if case == "untrusted" else str(cert), name]
                    options = ["--record", str(trace)] if case == "round-trip" else []
                    if case == "refused":
                        # Nothing listens on a closed port, so Linux and macOS both refuse the
                        # connection. A bound socket that never listens is refused on Linux, but
                        # macOS drops the SYN and the connect times out.
                        listener.close()
                        started = time.monotonic()
                        actual = run(runner + arguments)
                        print(f"h2-refused: {actual.strip()} after {time.monotonic() - started:.2f} s", flush=True)
                    else:
                        listener.listen(1)
                        release = threading.Event()
                        future = pool.submit(serve, listener, context, case, release)
                        try:
                            actual = run(runner + options + arguments, timeout=20)
                        finally:
                            release.set()
                        future.result(timeout=5)
                    assert actual == expected + "\n", (case, actual, expected)
                print(f"PASS h2-{case}", flush=True)
                if case == "round-trip":
                    replayed = run(runner + ["--replay", str(trace)] + arguments)
                    assert replayed == actual, (replayed, actual)
                    print("PASS h2-round-trip-record-replay", flush=True)
            denied = run(runner + ["--deny-net", "--", "round-trip", "127.0.0.1:9", str(cert), "localhost"])
            assert denied == "CapabilityDenied\n", denied
            print("PASS h2-denied-net", flush=True)
        if args.hpack:
            trace = root / "hpack.trace"
            codec = ["--deny-all", "--", "hpack"]
            assert run(runner + ["--record", str(trace)] + codec) == "ok\n"
            assert run(runner + ["--replay", str(trace)] + codec) == "ok\n"
            print("PASS hpack-denied-all-record-replay", flush=True)
        check_overlap(args, root, cert, key)
        check_quiet(args, root, cert, key)


if __name__ == "__main__":
    main()
