#!/usr/bin/env python3
"""Exercise the public TLS and ACME HTTPS APIs against local TLS peers."""

import argparse
import concurrent.futures
import os
import pathlib
import socket
import ssl
import subprocess
import tempfile
import time


CA_REJECTIONS = {"untrusted", "wrong-name"}


def receive_exact(connection, size):
    data = bytearray()
    while len(data) < size:
        chunk = connection.recv(size - len(data))
        if not chunk:
            break
        data.extend(chunk)
    return bytes(data)


def receive_head(connection):
    data = bytearray()
    while not data.endswith(b"\r\n\r\n"):
        chunk = connection.recv(1)
        if not chunk or len(data) >= 16384:
            raise AssertionError("incomplete or oversized HTTP request head")
        data.extend(chunk)
    return bytes(data)


def serve(listener, context, case):
    with listener.accept()[0] as accepted:
        accepted.settimeout(5)
        if case == "handshake-timeout":
            time.sleep(1.1)
            return
        try:
            connection = context.wrap_socket(accepted, server_side=True)
        except ssl.SSLError:
            if case in CA_REJECTIONS:
                return
            raise
        with connection:
            if case in CA_REJECTIONS:
                raise AssertionError("an unverified peer completed a handshake")
            if case in {"chunked-response", "truncated-http-body", "absolute-http-deadline"}:
                head = receive_head(connection)
                assert head.startswith(b"GET /directory?name=test HTTP/1.1\r\n"), head
                assert b"Host: 127.0.0.1:" in head, head
                if case == "absolute-http-deadline":
                    # Each wait is below the request's 400 ms deadline, but their sum exceeds it.
                    time.sleep(0.22)
                    connection.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n")
                    time.sleep(0.27)
                    try:
                        connection.sendall(b"hello")
                    except (ConnectionError, ssl.SSLError):
                        pass
                    return
                if case == "chunked-response":
                    connection.sendall(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                                       b"2\r\nhe\r\n3\r\nllo\r\n0\r\n\r\n")
                else:
                    connection.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc")
            else:
                got = receive_exact(connection, 4)
                assert got == b"ping", got
                if case == "round-trip":
                    connection.sendall(b"pong")
                elif case == "truncated-record":
                    with socket.socket(fileno=connection.detach()) as raw:
                        raw.sendall(b"\x17\x03\x03\x00\x20abc")
                    return
            try:
                connection.unwrap().close()
            except (ConnectionError, ssl.SSLError):
                # A client may already have closed after a complete response.
                if case == "orderly-close":
                    raise


# NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md). The
# limit of run() only guards against a hang, so it grows on slow machines.
RUN_TIMEOUT = 30 * int(os.environ.get("NEURA_TEST_TIMEOUT_SCALE", "1"))


def run(args):
    result = subprocess.run(args, text=True, capture_output=True, timeout=RUN_TIMEOUT)
    if result.returncode:
        raise AssertionError(f"command exited with {result.returncode}: {result.stderr}\n{result.stdout}")
    return result.stdout.strip()


def buffered_server(runner, openssl, certificate, key, client_certificate, client_key):
    server_args = runner + ["--", "server", str(certificate), str(key), str(client_certificate)]
    for authenticated in (True, False):
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            with subprocess.Popen(server_args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as server:
                try:
                    address = pool.submit(server.stdout.readline).result(timeout=8).strip()
                    if not address.startswith("127.0.0.1:"):
                        output, error = server.communicate(timeout=8)
                        raise AssertionError(f"invalid Neura server address: {address!r}\n{output}\n{error}")
                    client_args = [str(openssl), "s_client", "-quiet", "-tls1_3", "-connect", address, "-servername",
                                   "localhost", "-verify_hostname", "localhost", "-verify_return_error", "-CAfile",
                                   str(certificate)]
                    if authenticated:
                        client_args.extend(["-cert", str(client_certificate), "-key", str(client_key)])
                    client = subprocess.run(client_args, text=True, input="ping", capture_output=True, timeout=10)
                    server_out, server_err = server.communicate(timeout=8)
                    assert server.returncode == 0, f"Neura server failed: {server_err}"
                    if authenticated:
                        assert client.returncode == 0 and client.stdout == "pong", (client.stdout, client.stderr)
                        assert server_out.strip() == "ping", (server_out, server_err)
                        print("PASS buffered-server-mutual-tls13")
                    else:
                        assert client.returncode != 0 and not client.stdout, (client.stdout, client.stderr)
                        assert server_out.strip() == "PermissionDenied", (server_out, server_err)
                        assert "alert certificate required" in client.stderr.lower(), client.stderr
                        print("PASS buffered-server-missing-client-certificate")
                finally:
                    if server.poll() is None:
                        server.kill()


def handoff_server(neura, openssl, certificate, key, root):
    """TlsAcceptor.accept_handle and TlsStream.adopt (loopback/handoff.nra): a silent client's handshake waits in
    its own task while a second client is served; a lone silent client times out in its own task; a missing key
    fails the adoption and closes the connection."""
    image = root / "handoff.nvr"
    run([str(neura), "build", str(pathlib.Path(__file__).with_name("loopback") / "handoff.nra"), "-o", str(image)])

    def start(mode):
        server = subprocess.Popen([str(neura), "run", str(image), "--", mode, str(certificate), str(key)],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        address = server.stdout.readline().strip()
        if not address.startswith("127.0.0.1:"):
            server.kill()
            raise AssertionError(f"invalid Neura server address: {address!r}\n{server.stderr.read()}")
        host, port = address.split(":")
        return server, address, (host, int(port))

    server, address, endpoint = start("pair")
    try:
        silent = socket.create_connection(endpoint, timeout=5)
        client = subprocess.run([str(openssl), "s_client", "-quiet", "-alpn", "h2", "-connect", address,
                                 "-servername", "localhost", "-verify_hostname", "localhost", "-verify_return_error",
                                 "-CAfile", str(certificate)], text=True, input="ping", capture_output=True, timeout=20)
        assert client.returncode == 0 and client.stdout == "pong", (client.stdout, client.stderr)
        assert server.stdout.readline().strip() == "as TCP: net.handoff_kind"
        served = server.stdout.readline().strip()
        assert served.startswith("speaking served 4 bytes over h2 from 127.0.0.1:"), served
        silent.close()
        output, error = server.communicate(timeout=20)
        assert server.returncode == 0, (output, error)
        lines = output.splitlines()
        assert len(lines) == 2 and lines[0].startswith("silent handshake: ") and lines[1] == "done", (output, error)
        print("PASS handoff: a stalled handshake waits in its own task while another client is served")
    finally:
        if server.poll() is None:
            server.kill()

    server, address, endpoint = start("silent")
    try:
        with socket.create_connection(endpoint, timeout=5):
            output, error = server.communicate(timeout=20)
        assert output.splitlines() == ["silent handshake: TimedOut", "done"], (output, error)
        print("PASS handoff: a silent client's handshake times out in the adopting task")
    finally:
        if server.poll() is None:
            server.kill()

    server, address, endpoint = start("badkey")
    try:
        with socket.create_connection(endpoint, timeout=10) as connection:
            assert connection.recv(1) == b"", "the connection stayed open after the failed adoption"
            output, error = server.communicate(timeout=20)
        assert output.splitlines()[0].startswith("badkey handshake: ") and output.splitlines()[1:] == ["done"], output
        print("PASS handoff: a failed adoption closes the connection")
    finally:
        if server.poll() is None:
            server.kill()


def ending_error_replays(neura, certificate, key, root):
    """A TLS stream's ending error in a replay. loopback/cancel-write.nra: a scope cancels an overlapped write,
    and a later read on the same stream answers error 15 (Cancelled) without a cancel of its own. The recorded
    run replays; the same trace with the cancel taken out is refused at the read. loopback/adopt-read.nra, an
    image without tasks: its read answered 15 is refused, since nothing cancels a request there."""
    loopback = pathlib.Path(__file__).with_name("loopback")
    arguments = ["--", str(certificate), str(key)]
    never_cancelled = "(neura.net.tls.read_overlapped) is answered with error 15 (Cancelled)"

    def record(name, client):
        image = root / f"{name}.nvr"
        trace = root / f"{name}.trace"
        run([str(neura), "build", str(loopback / f"{name}.nra"), "-o", str(image)])
        server = subprocess.Popen([str(neura), "run", "--record", str(trace), str(image)] + arguments,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            address = server.stdout.readline().strip()
            assert address.startswith("127.0.0.1:"), (address, server.stderr.read())
            host, port = address.split(":")
            raw = socket.create_connection((host, int(port)), timeout=10)
            # A small receive buffer, which the client never reads, holds the server's write up.
            raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            context = ssl.create_default_context(cafile=str(certificate))
            with context.wrap_socket(raw, server_hostname="localhost") as connection:
                client(connection)
                output, error = server.communicate(timeout=30)
        finally:
            if server.poll() is None:
                server.kill()
        assert server.returncode == 0, (output, error)
        return image, trace, address + "\n" + output

    def replay(image, trace):
        return subprocess.run([str(neura), "run", "--deny-all", "--replay", str(trace), str(image)] + arguments,
                              text=True, capture_output=True, timeout=RUN_TIMEOUT)

    def answer_line(lines, service):
        index = next(i for i, line in enumerate(lines) if line.startswith(f"request {service} "))
        return index + 1

    image, trace, output = record("cancel-write", lambda connection: None)
    assert output.splitlines()[1:] == ["write: Cancelled", "read: Cancelled", "done"], output
    lines = trace.read_text().splitlines()
    assert lines[answer_line(lines, "neura.net.tls.read_overlapped")] == "error 15", "the read answered 15"
    replayed = replay(image, trace)
    assert replayed.returncode == 0 and replayed.stdout == output, (replayed.stdout, replayed.stderr)
    print("PASS ending-error: a read after a cancelled write answers 15, and the recorded run replays")

    # Without the cancel: the scope's deadline never expires, the write completes, and the read's 15 has no
    # cancel on its stream before it. The records are found by what they are: the write by its service, its
    # answer as the line after it, its delivery by its request number, and the one clock reading.
    requests = [index for index, line in enumerate(lines) if line.startswith("request ")]
    number, request = next((number, index) for number, index in enumerate(requests)
                           if lines[index].startswith("request neura.net.tls.write_overlapped "))
    issued = int(lines[request].split(" tick ")[1].split()[0])
    clocks = [index for index, line in enumerate(lines) if line.startswith("clock ")]
    deliveries = [index for index, line in enumerate(lines)
                  if line.startswith("deliver ") and line.split()[2] == str(number)]

    def shown(indexes):
        return "\n".join(line if len(line) <= 120 else line[:50] + " ... " + line[-60:]
                         for line in (lines[index] for index in indexes))

    # The write must have waited on the socket when the deadline passed: its delivery, cancelled, follows the
    # one clock reading, at a tick no earlier than the write's. A write issued after the deadline had passed
    # was cancelled at once, and without the reading its delivery would come before the write is issued.
    context = shown([request, request + 1] + clocks + deliveries)
    assert len(clocks) == 1 and len(deliveries) == 1, context
    clock_tick = int(lines[clocks[0]].split()[1])
    assert lines[deliveries[0]].endswith(" cancelled") and issued <= clock_tick, context
    assert lines[request + 1] == "error 15", context
    lines[request + 1] = "ok 8388608"
    lines[deliveries[0]] = lines[deliveries[0]].removesuffix(" cancelled")
    lines = [line.replace('["write: Cancelled"]', '["write: written"]') for line in lines]
    del lines[clocks[0]]
    edited = root / "cancel-write-edited.trace"
    edited.write_text("\n".join(lines) + "\n")
    refused = replay(image, edited)
    assert refused.returncode != 0 and never_cancelled + " at tick" in refused.stderr, \
        (refused.stderr, "the edited trace's write, answer, deliveries and clock readings:",
         shown([index for index, line in enumerate(lines)
                if index in (request, request + 1) or line.startswith(("deliver ", "clock "))]))
    print("PASS ending-error: a read answered 15 with no cancel on its stream before it is refused")

    image, trace, output = record("adopt-read", lambda connection: connection.sendall(b"ping"))
    assert output.splitlines()[1:] == ["read: 4 bytes", "done"], output
    replayed = replay(image, trace)
    assert replayed.returncode == 0 and replayed.stdout == output, (replayed.stdout, replayed.stderr)
    lines = trace.read_text().splitlines()
    lines[answer_line(lines, "neura.net.tls.read_overlapped")] = "error 15"
    edited = root / "adopt-read-edited.trace"
    edited.write_text("\n".join(lines) + "\n")
    refused = replay(image, edited)
    assert refused.returncode != 0 and never_cancelled + ", but the run never cancelled it" in refused.stderr, \
        refused.stderr
    print("PASS ending-error: without tasks, a TLS read answered 15 is refused")


def expired_shutdown(neura, certificate, key, root, mode):
    """A write shutdown whose deadline has passed (loopback/shutdown-expired.nra), on an adopted stream (mode
    "adopt", the overlapped service) or an accepted one ("accept", the direct service): the socket takes the
    close_notify at once, so the shutdown sends it and succeeds, the client reads a close_notify, and the stream
    still reads what the client sent. Before, the shutdown failed TimedOut without trying, and the connection then
    ended with no close_notify, which the client saw as an end of the connection in violation of the protocol."""
    image = root / "shutdown-expired.nvr"
    run([str(neura), "build", str(pathlib.Path(__file__).with_name("loopback") / "shutdown-expired.nra"), "-o",
         str(image)])
    server = subprocess.Popen([str(neura), "run", str(image), "--", str(certificate), str(key), mode],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        address = server.stdout.readline().strip()
        assert address.startswith("127.0.0.1:"), (address, server.stderr.read())
        host, port = address.split(":")
        context = ssl.create_default_context(cafile=str(certificate))
        raw = socket.create_connection((host, int(port)), timeout=10)
        with context.wrap_socket(raw, server_hostname="localhost", suppress_ragged_eofs=False) as connection:
            connection.sendall(b"ping")
            try:
                received = connection.recv(1)
            except ssl.SSLEOFError as error:
                raise AssertionError("the connection ended without a close_notify") from error
            assert received == b"", received
        output, error = server.communicate(timeout=30)
    finally:
        if server.poll() is None:
            server.kill()
    assert server.returncode == 0 and output.splitlines() == ["shutdown: Ok", "read: 4 bytes", "done"], \
        (mode, output, error)
    print(f"PASS {mode}: a write shutdown whose deadline has passed still sends its close_notify, and the stream "
          "still reads")


def h2_timeouts_server(neura, certificate, key, root):
    """The HTTP/2 server's preface and idle timeouts over TLS (loopback/h2-timeouts.nra): a client that sends no
    preface is closed after the 300 ms preface timeout, and one that sends its preface and SETTINGS, acknowledges
    the server's and then stays silent is closed after the 600 ms idle timeout with a GOAWAY."""
    image = root / "h2-timeouts.nvr"
    run([str(neura), "build", str(pathlib.Path(__file__).with_name("loopback") / "h2-timeouts.nra"), "-o", str(image)])
    server = subprocess.Popen([str(neura), "run", str(image), "--", str(certificate), str(key)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        address = server.stdout.readline().strip()
        if not address.startswith("127.0.0.1:"):
            server.kill()
            raise AssertionError(f"invalid Neura server address: {address!r}\n{server.stderr.read()}")
        host, port = address.split(":")
        context = ssl.create_default_context(cafile=str(certificate))
        context.set_alpn_protocols(["h2"])

        def open_tls():
            connection = context.wrap_socket(socket.create_connection((host, int(port)), timeout=5),
                                             server_hostname="localhost")
            assert connection.selected_alpn_protocol() == "h2", connection.selected_alpn_protocol()
            return connection

        def read_to_end(connection, data=b""):
            # The server must end the connection within the socket timeout; a timeout here is a failure.
            while True:
                try:
                    chunk = connection.recv(4096)
                except (ConnectionResetError, ssl.SSLEOFError, ssl.SSLZeroReturnError):
                    return data
                if not chunk:
                    return data
                data += chunk

        def frame_types(data):
            types, at = [], 0
            while at + 9 <= len(data):
                size = int.from_bytes(data[at:at + 3], "big")
                types.append((data[at + 3], data[at + 4]))
                at += 9 + size
            return types

        with open_tls() as silent:
            read_to_end(silent)
        print("PASS h2 timeouts: a TLS client without a preface is closed after the preface timeout")

        with open_tls() as idle:
            idle.sendall(b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" + bytes(9)[:3] + b"\x04" + bytes(5))
            data = b""
            while (4, 0) not in frame_types(data):
                chunk = idle.recv(4096)
                assert chunk, ("the server ended before its SETTINGS", data)
                data += chunk
            idle.sendall(b"\x00\x00\x00\x04\x01\x00\x00\x00\x00")
            types = frame_types(read_to_end(idle, data))
        assert (7, 0) in types, ("no GOAWAY before the idle close", types)
        print("PASS h2 timeouts: an idle TLS connection gets a GOAWAY and is closed after the idle timeout")
        output, error = server.communicate(timeout=20)
        assert server.returncode == 0 and output.splitlines()[-1:] == ["done"], (output, error)
    finally:
        if server.poll() is None:
            server.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", type=pathlib.Path, required=True)
    parser.add_argument("--openssl", type=pathlib.Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="neura-tls-loopback-") as name:
        root = pathlib.Path(name)
        certificate = root / "certificate.pem"
        key = root / "key.pem"
        run([str(args.openssl), "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
             "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
             "-keyout", str(key), "-out", str(certificate)])
        client_certificate = root / "client-certificate.pem"
        client_key = root / "client-key.pem"
        run([str(args.openssl), "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
             "-subj", "/CN=neura-loopback-client", "-addext", "extendedKeyUsage=clientAuth", "-keyout",
             str(client_key), "-out", str(client_certificate)])
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.minimum_version = ssl.TLSVersion.TLSv1_3
        context.maximum_version = ssl.TLSVersion.TLSv1_3
        context.set_alpn_protocols(["http/1.1"])
        context.load_cert_chain(certificate, key)
        image = root / "client.nvr"
        source = pathlib.Path(__file__).with_name("loopback") / "client.nra"
        run([str(args.neura), "build", str(source), "-o", str(image)])
        runner = [str(args.neura), "run", str(image)]
        buffered_server(runner, args.openssl, certificate, key, client_certificate, client_key)
        handoff_server(args.neura, args.openssl, certificate, key, root)
        ending_error_replays(args.neura, certificate, key, root)
        expired_shutdown(args.neura, certificate, key, root, "adopt")
        expired_shutdown(args.neura, certificate, key, root, "accept")
        h2_timeouts_server(args.neura, certificate, key, root)
        trace = root / "tls.trace"
        cases = {"round-trip": "pong", "orderly-close": "end", "untrusted": "PermissionDenied",
                 "wrong-name": "PermissionDenied", "handshake-timeout": "TimedOut", "truncated-record": "ConnectionReset",
                 "chunked-response": "200:hello", "truncated-http-body": "acme.transport",
                 "absolute-http-deadline": "TimedOut", "refused": "ConnectionRefused"}
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            for case, expected in cases.items():
                with socket.socket() as listener:
                    listener.settimeout(5)
                    listener.bind(("127.0.0.1", 0))
                    address = f"127.0.0.1:{listener.getsockname()[1]}"
                    if case == "absolute-http-deadline":
                        mode = "https-deadline"
                    elif case in {"chunked-response", "truncated-http-body"}:
                        mode = "https"
                    else:
                        mode = "tls"
                    identity = "wrong.test" if case == "wrong-name" else "localhost"
                    arguments = ["--", mode, address, "" if case == "untrusted" else str(certificate), identity]
                    if case == "refused":
                        # Nothing listens on a closed port, so Linux and macOS both refuse the
                        # connection. A bound socket that never listens is refused on Linux, but
                        # macOS drops the SYN and the connect times out.
                        listener.close()
                        actual = run(runner + arguments)
                    else:
                        listener.listen(1)
                        peer = pool.submit(serve, listener, context, case)
                        options = ["--record", str(trace)] if case == "round-trip" else []
                        actual = run(runner + options + arguments)
                        peer.result(timeout=8)
                    assert actual == expected, f"{case}: expected {expected!r}, got {actual!r}"
                    print(f"PASS {case}")
                    if case == "round-trip":
                        replay = run(runner + ["--replay", str(trace)] + arguments)
                        assert replay == expected, f"replay differs: {replay!r}"
                        print("PASS round-trip replay")


if __name__ == "__main__":
    main()
