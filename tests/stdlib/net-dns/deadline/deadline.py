#!/usr/bin/env python3
"""One time limit per DNS exchange (Std.Net.Dns.DnsTransport.ExchangeDeadline).

client.nra runs one exchange with a one-second limit against a peer that
keeps it busy without ever answering it:

1. UDP: after the query the peer sends a datagram with the wrong ID from the
   server's address every 0.1 s for up to SECONDS. Each one used to restart
   the wait, so the exchange lasted as long as the peer kept sending.
2. TCP: the peer accepts, reads the query, and sends a valid framed answer
   one byte every 0.1 s, which would take SECONDS in all.
3. DoT: as TCP, over TLS (one record per byte), with a certificate made by
   the `openssl` command; skipped when there is none, and without --tls
   (a build without TLS, where the client refuses DoT before it connects).
4. DoH: the peer accepts an HTTP POST and sends a 200 response with the
   answer one byte every 0.1 s, head and body alike. The deadline here is the
   one `neura.http.fetch` enforces in the host over the whole fetch, so it
   holds with the clock capability denied too.

The result is a count, not a time: how many datagrams or bytes the peer had
sent when the client's exchange ended. With one deadline the exchange ends
with TimedOut after about ten of them whatever SECONDS is; the check is that
the count stays below a third of what the peer would send in SECONDS, and
does not grow when the peer is given four times as long. With the clock
capability denied, each wait gets the whole limit and the exchange ends after
at most 32 waits.
"""

import argparse
import pathlib
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

HERE = pathlib.Path(__file__).resolve().parent
INTERVAL = 0.1
WAITS_WITHOUT_CLOCK = 32
# A response to the client's query 4660 for example.com A, with one answer.
ANSWER = bytes.fromhex(
    "123481800001000100000000076578616d706c6503636f6d0000010001"
    "c00c000100010000012c0004c0000201")


# Every wait of a peer has a limit (PEER_WAIT past its run): a client that
# never sends, or never connects, ends the peer instead of holding the test
# until CTest's own timeout.
PEER_WAIT = 30.0


def udp_peer(sock, seconds, counter, stop):
    try:
        data, peer = sock.recvfrom(4096)
    except OSError:
        return
    end = time.monotonic() + seconds
    while time.monotonic() < end and not stop.is_set():
        try:
            sock.sendto(b"\x00\x00\x81\x80" + b"\x00" * 8, peer)
        except OSError:
            break
        counter[0] += 1
        time.sleep(INTERVAL)


def tcp_peer(listener, seconds, counter, stop, context=None):
    try:
        connection, _ = listener.accept()
        connection.settimeout(seconds + PEER_WAIT)
    except OSError:
        return
    if context is not None:
        try:
            connection = context.wrap_socket(connection, server_side=True)
        except (OSError, ssl.SSLError):
            connection.close()
            return
    with connection:
        try:
            length = connection.recv(2)
            connection.recv(int.from_bytes(length, "big") if len(length) == 2 else 0)
        except OSError:
            return
        framed = len(ANSWER).to_bytes(2, "big") + ANSWER
        # Spread the answer over `seconds`: at most one byte per interval.
        steps = min(len(framed), int(seconds / INTERVAL))
        for index in range(steps):
            if stop.is_set():
                break
            try:
                connection.sendall(framed[index:index + 1])
            except OSError:
                break
            counter[0] += 1
            time.sleep(INTERVAL)


def read_request(connection):
    """The whole HTTP request, or None when the client closes first."""
    received = b""
    while b"\r\n\r\n" not in received:
        chunk = connection.recv(4096)
        if not chunk:
            return None
        received += chunk
    head, _, body = received.partition(b"\r\n\r\n")
    length = 0
    for line in head.split(b"\r\n")[1:]:
        name, _, value = line.partition(b":")
        if name.strip().lower() == b"content-length":
            length = int(value.strip())
    while len(body) < length:
        chunk = connection.recv(4096)
        if not chunk:
            return None
        body += chunk
    return received


def doh_peer(listener, seconds, counter, stop):
    try:
        connection, _ = listener.accept()
        connection.settimeout(seconds + PEER_WAIT)
    except OSError:
        return
    with connection:
        try:
            request = read_request(connection)
        except OSError:
            return
        if request is None:
            return
        response = (b"HTTP/1.1 200 OK\r\nContent-Type: application/dns-message\r\nContent-Length: "
                    + str(len(ANSWER)).encode() + b"\r\n\r\n" + ANSWER)
        steps = min(len(response), int(seconds / INTERVAL))
        for index in range(steps):
            if stop.is_set():
                break
            try:
                connection.sendall(response[index:index + 1])
            except OSError:
                break
            counter[0] += 1
            time.sleep(INTERVAL)


def run(neura, image, mode, seconds, clock=True, tls=None):
    if mode == "udp":
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    else:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("127.0.0.1", 0))
    if mode != "udp":
        sock.listen(1)
    sock.settimeout(seconds + PEER_WAIT)
    port = sock.getsockname()[1]
    counter = [0]
    stop = threading.Event()
    if mode == "udp":
        peer = threading.Thread(target=udp_peer, args=(sock, seconds, counter, stop))
    elif mode == "doh":
        peer = threading.Thread(target=doh_peer, args=(sock, seconds, counter, stop))
    else:
        context = tls[0] if mode == "dot" else None
        peer = threading.Thread(target=tcp_peer, args=(sock, seconds, counter, stop, context))
    peer.start()
    grants = ["--deny-all", "--allow-net"] + (["--allow-clock"] if clock else [])
    extra = []
    if mode == "doh":
        grants.append("--allow-http-client")
    if mode == "dot":
        grants.append("--allow-fs")
        extra = [str(tls[1])]
    try:
        # The count is read when the client prints its outcome, the moment the
        # exchange ended, not when its process has exited: the peer goes on
        # sending while the process ends, and on Windows ending a process can
        # take longer than one INTERVAL.
        process = subprocess.Popen([neura, "run", *grants, str(image), "--", mode, str(port), *extra],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        timer = threading.Timer(seconds + 60, process.kill)
        timer.start()
        try:
            first = process.stdout.readline()
            sent = counter[0]
            rest, err = process.communicate()
        finally:
            timer.cancel()
        result = subprocess.CompletedProcess(process.args, process.returncode, first + rest, err)
    finally:
        stop.set()
        peer.join()
        sock.close()
    return result, sent


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--seconds", type=float, default=4.0)
    parser.add_argument("--tls", action="store_true", help="the build has TLS: run the DoT exchange too")
    args = parser.parse_args()
    failures = []
    with tempfile.TemporaryDirectory() as scratch:
        image = pathlib.Path(scratch) / "client.nvr"
        subprocess.run([args.neura, "build", str(HERE / "client.nra"), "-o", str(image)], check=True)
        modes = ["udp", "tcp", "doh"]
        tls = None
        openssl = shutil.which("openssl") if args.tls else None
        if openssl:
            certificate = pathlib.Path(scratch) / "certificate.pem"
            key = pathlib.Path(scratch) / "key.pem"
            subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj",
                            "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", "-keyout",
                            str(key), "-out", str(certificate)], check=True, capture_output=True)
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(certificate, key)
            tls = (context, certificate)
            modes.append("dot")
        else:
            print("SKIP dot: " + ("no openssl command to make a certificate" if args.tls
                                  else "a build without TLS has no DNS over TLS"), flush=True)
        for mode in modes:
            counts = []
            for seconds in (args.seconds, 4 * args.seconds):
                result, sent = run(args.neura, image, mode, seconds, tls=tls)
                output = result.stdout.strip()
                would = int(seconds / INTERVAL)
                print(f"{mode} peer for {seconds:g} s: {output!r}, the peer sent {sent} of {would}", flush=True)
                if result.returncode != 0 or output != "error TimedOut":
                    failures.append(f"{mode}: expected 'error TimedOut', got {output!r} {result.stderr.strip()!r}")
                if sent * 3 >= would:
                    failures.append(f"{mode}: the exchange lasted for {sent} of {would} peer steps")
                counts.append(sent)
            if counts[1] > 2 * max(counts[0], 1):
                failures.append(f"{mode}: the wait grew with the peer: {counts}")
            # Without the clock capability each wait gets the whole limit, and an exchange waits at most
            # WAITS_WITHOUT_CLOCK times. The host's fetch deadline does not need the capability, so DoH keeps
            # the bound of the runs above.
            result, sent = run(args.neura, image, mode, 6.0, clock=False, tls=tls)
            output = result.stdout.strip()
            print(f"{mode} peer for 6 s, clock denied: {output!r}, the peer sent {sent}", flush=True)
            bound = int(6.0 / INTERVAL) // 3 if mode == "doh" else WAITS_WITHOUT_CLOCK + 1
            if output != "error TimedOut" or sent > bound:
                failures.append(f"{mode}, clock denied: {output!r} after {sent} peer steps")
    for failure in failures:
        print("FAIL:", failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
