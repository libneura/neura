#!/usr/bin/env python3
"""DTLS 1.3 public transports and OpenSSL interoperability on private loopback.

Every socket is bound to 127.0.0.1. Port zero and published bound addresses avoid
free-port races. Stdin barriers select application phases, not sleeps. The relay
never decrypts, edits protocol fields, or sends packets outside the two peers.

Upstream OpenSSL 4.1.0 issue coverage (ordinary regressions, not reproducers):
  #32878: The reciprocal update arrives before the client's pending update ACK.
          This does not test retransmission of another lost post-handshake record.
  #33277: deadline expiry exercises listener retries; it does not force a
          permanent receive-system-call failure in the provider's memory BIO.
  #33278: ordinary listener output is covered, but no retryable write failure is
          injected into its memory BIO (outgoing UDP is handled by the adapter).
  #33242: handshake flight loss/reordering is covered. No early ACK is crafted,
          so these tests do not establish the exact first-flight ACK ordering.
See https://openssl-library.org/post/2026-10-23-openssl-41-final-release/.
"""

import argparse
import collections
import contextlib
import hashlib
import pathlib
import queue
import re
import selectors
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).parent))
import crl_pki  # noqa: E402


WAIT = 15
CASES = ("round-trip", "mutual", "wrong-hostname", "wrong-ca", "missing-client-certificate",
         "handshake-drop", "handshake-reorder", "duplicate", "truncate", "loss-reorder",
         "idle-read", "receive-error",
         "client-timeout", "server-timeout", "denied-net", "openssl-server", "openssl-client",
         "key-update", "key-update-drop", "key-update-reorder",
         "crl-good", "crl-revoked-server", "crl-revoked-client", "crl-expired")
# The cases that drive OpenSSL's command-line tool interactively, through a pipe on its standard input, and
# what of each can run where the tool cannot be given standard input that way: its standard input is at end of
# file from the start and the Neura peer completes the handshake with it. The Windows run does these in place
# of the interactive cases of the same names; `--case` selects them on any platform. The key-update cases
# need no typing: their client is neura_dtls_key_update_peer (tests/host-standalone/dtls-key-update-peer.cpp).
REDUCED_OPENSSL = {"openssl-server": "openssl-server-reduced", "openssl-client": "openssl-client-reduced"}


# RFC 8446 section 4.1.3: the ServerHello random that marks a HelloRetryRequest.
HELLO_RETRY_RANDOM = hashlib.sha256(b"HelloRetryRequest").digest()
assert HELLO_RETRY_RANDOM.hex().startswith("cf21ad74e59a6111"), HELLO_RETRY_RANDOM.hex()


def hello_retry_with_cookie(data):
    """A plaintext DTLS 1.3 HelloRetryRequest record carrying a cookie extension."""
    # 13-byte DTLSPlaintext header (type 22), 12-byte handshake header (ServerHello, 2).
    if len(data) < 13 + 12 + 2 + 32 + 1 or data[0] != 22 or data[13] != 2:
        return False
    at = 13 + 12 + 2
    if data[at:at + 32] != HELLO_RETRY_RANDOM:
        return False
    at += 32
    at += 1 + data[at] + 2 + 1
    end = min(len(data), at + 2 + int.from_bytes(data[at:at + 2], "big"))
    at += 2
    while at + 4 <= end:
        if int.from_bytes(data[at:at + 2], "big") == 44:
            return True
        at += 4 + int.from_bytes(data[at + 2:at + 4], "big")
    return False


def address(text):
    host, port = text.rsplit(":", 1)
    assert host == "127.0.0.1", text
    return host, int(port)


def wire_text(text):
    return text.ljust(256) + "\n"


def run(command, **options):
    result = subprocess.run(command, text=True, capture_output=True, timeout=60, **options)
    assert result.returncode == 0, (command, result.returncode, result.stdout, result.stderr)
    return result.stdout


class Peer:
    """Drain both pipes while allowing bounded, ordered protocol-marker reads."""

    def __init__(self, command, stdin=subprocess.PIPE):
        self.command = command
        self.started = time.monotonic()
        self.process = subprocess.Popen(command, stdin=stdin, stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True, bufsize=1)
        self.output = {"stdout": [], "stderr": []}
        self.queues = {name: queue.Queue() for name in self.output}
        self.threads = []
        self.commands = []
        for name in self.output:
            thread = threading.Thread(target=self._read, args=(name,), daemon=True)
            thread.start()
            self.threads.append(thread)

    def _read(self, name):
        for line in getattr(self.process, name):
            text = line.rstrip("\r\n")
            self.output[name].append(text)
            self.queues[name].put(text)
        self.queues[name].put(None)

    def expect(self, expected, stream="stdout", exact=True, timeout=WAIT):
        limit = time.monotonic() + timeout
        while True:
            remaining = limit - time.monotonic()
            assert remaining > 0, ("marker timeout", expected, self.command, self.diagnostic())
            try:
                line = self.queues[stream].get(timeout=remaining)
            except queue.Empty:
                raise AssertionError(("marker timeout", expected, self.command, self.diagnostic())) from None
            assert line is not None, ("peer closed before marker", expected, self.command, self.diagnostic())
            matched = line == expected if exact else expected in line
            if matched:
                return line

    def diagnostic(self):
        diagnostic = {name: [line for line in lines if not re.match(r"^    [0-9a-f]{2}( |$)", line)][-25:]
                      for name, lines in self.output.items()}
        if hasattr(self, "related"):
            diagnostic["other-peer"] = self.related.diagnostic()
        diagnostic["commands"] = self.commands[-8:]
        diagnostic["seconds-since-start"] = round(time.monotonic() - self.started, 2)
        if hasattr(self, "relay"):
            diagnostic["relay"] = self.relay.snapshot()
        return diagnostic

    def count(self, fragment, stream="stdout"):
        return sum(fragment in line for line in self.output[stream])

    def expect_count(self, fragment, count, stream="stdout", timeout=WAIT):
        limit = time.monotonic() + timeout
        while self.count(fragment, stream) < count:
            remaining = limit - time.monotonic()
            assert remaining > 0, ("marker count timeout", fragment, count, self.diagnostic())
            try:
                line = self.queues[stream].get(timeout=remaining)
            except queue.Empty:
                raise AssertionError(("marker count timeout", fragment, count, self.diagnostic())) from None
            assert line is not None, ("peer closed before marker count", fragment, count, self.diagnostic())

    def send(self, text="go\n"):
        assert self.process.poll() is None, (self.command, self.output)
        self.process.stdin.write(text)
        self.process.stdin.flush()
        self.commands.append((text[:16].rstrip(), len(text)))

    def finish(self):
        code = self.process.wait(timeout=WAIT)
        for thread in self.threads:
            thread.join(timeout=2)
        assert code == 0, (self.command, code, self.output)

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait(timeout=5)
        for thread in self.threads:
            thread.join(timeout=2)
        for stream in (self.process.stdin, self.process.stdout, self.process.stderr):
            if stream:
                stream.close()


class Relay:
    """Two bound endpoints, with actions selected before releasing a barrier."""

    def __init__(self, handshake="plain"):
        self.sockets = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(2)]
        for sock in self.sockets:
            sock.bind(("127.0.0.1", 0))
        self.destinations = [None, None]
        self.lock = threading.Lock()
        self.mode = handshake
        self.events = collections.Counter()
        self.packets = collections.deque(maxlen=40)
        self.held = None
        self.failure = None
        self.stopped = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def endpoint(self, side):
        host, port = self.sockets[side].getsockname()
        return f"{host}:{port}"

    def connect(self, side, target):
        with self.lock:
            self.destinations[side] = address(target)

    def arm(self, mode):
        with self.lock:
            assert self.held is None, (self.mode, self.events)
            self.mode = mode

    def _forward(self, side, data):
        target = self.destinations[1 - side]
        assert target is not None, ("missing relay destination", side)
        self.sockets[1 - side].sendto(data, target)

    def _packet(self, side, data):
        # Side zero is the client's ingress, side one the server's ingress.
        self.events[f"packets-{side}"] += 1
        self.packets.append((self.mode, side, len(data)))
        if side == 1 and hello_retry_with_cookie(data):
            # The server's address validation: a cookie round trip precedes its flight.
            self.events["hello-retry"] += 1
        if self.mode == "handshake-drop" and side == 0 and not self.events["handshake-drop"]:
            self.events["handshake-drop"] += 1
            return
        # Let the plaintext cookie exchange through; reverse two encrypted
        # records in the fragmented server certificate flight itself.
        encrypted = bool(data) and data[0] & 0xE0 == 0x20
        if (self.mode == "handshake-reorder" and side == 1 and encrypted
                and not self.events["handshake-reorder"]):
            if self.held is None:
                self.held = (side, data)
                return
            held_side, held = self.held
            self._forward(side, data)
            self._forward(held_side, held)
            self.held = None
            self.events["handshake-reorder"] += 1
            self.events["distinct-handshake-reorder"] += held != data
            return
        # The fixture's application payload is 257 bytes. Client ACK and
        # KeyUpdate records are short; READY ensures its certificate flight
        # has already reached the server before application actions are armed.
        application = side == 0 and len(data) > 200
        if application and self.mode in {"duplicate", "truncate"} and not self.events[self.mode]:
            self.events[self.mode] += 1
            changed = data if self.mode == "duplicate" else data[:len(data) // 2]
            self._forward(side, changed)
        if application and self.mode == "loss-reorder":
            self.events["application-candidate"] += 1
            count = self.events["application-candidate"]
            if count == 1:
                self.events["application-drop"] += 1
                return
            if count == 2:
                self.held = (side, data)
                return
            if count == 3:
                self._forward(side, data)
                self._forward(*self.held)
                self.held = None
                self.events["application-reorder"] += 1
                return
        # With the pinned peers' five-byte unified header and 16-byte AEAD tag,
        # a standalone KeyUpdate is 35 bytes; an ACK is 40 bytes or longer.
        # The key-update peer's records also have to show the matching update in each direction.
        if self.mode == "key-drop" and side == 0 and len(data) == 35 and not self.events["key-drop"]:
            self.events["key-drop"] += 1
            return
        if self.mode == "key-reorder" and side == 1:
            if len(data) == 40 and not self.events["key-reorder"] and self.held is None:
                self.held = (side, data)
                return
            elif len(data) == 35 and self.held is not None:
                # Reverse two distinct protocol packets: the reciprocal
                # KeyUpdate is delivered before the preceding ACK of the
                # client's update. No old update is replayed after app data.
                held_side, held = self.held
                assert held_side == side and len(held) == 40 and held != data
                self._forward(side, data)
                self._forward(held_side, held)
                self.held = None
                self.events["key-reorder"] += 1
                self.events["distinct-key-reorder"] += 1
                return
        self._forward(side, data)

    def _run(self):
        try:
            with selectors.DefaultSelector() as selected:
                for side, sock in enumerate(self.sockets):
                    selected.register(sock, selectors.EVENT_READ, side)
                while not self.stopped.is_set():
                    for key, _ in selected.select(0.05):
                        try:
                            data, sender = key.fileobj.recvfrom(65535)
                        except ConnectionResetError:
                            # Windows reports the ICMP port-unreachable of an earlier send (the
                            # peer's socket is closed or not open yet) as a WSAECONNRESET on this
                            # socket's next receive (Python does not expose SIO_UDP_CONNRESET to
                            # turn that off). It says a datagram was lost, not that the relay
                            # failed: count it and go on.
                            with self.lock:
                                self.events["reset"] += 1
                            continue
                        assert sender[0] == "127.0.0.1", sender
                        with self.lock:
                            side = key.data
                            if self.destinations[side] is None:
                                self.destinations[side] = sender
                            assert sender == self.destinations[side], (sender, self.destinations)
                            self._packet(side, data)
        except BaseException as failure:
            self.failure = failure

    def check(self, *events):
        assert self.failure is None, self.failure
        for event in events:
            assert self.events[event] > 0, ("relay action not exercised", event, self.events)

    def snapshot(self):
        with self.lock:
            # events holds the datagram counts per direction (packets-0 enter at the
            # client's endpoint, packets-1 at the server's) and the endpoints and
            # destinations show whether the relay and the peers agree on addresses.
            return {"events": dict(self.events), "packets": list(self.packets), "held": self.held is not None,
                    "endpoints": [self.endpoint(0), self.endpoint(1)], "destinations": list(self.destinations)}

    def close(self):
        self.stopped.set()
        self.thread.join(timeout=2)
        assert not self.thread.is_alive(), "relay failed to stop"
        for sock in self.sockets:
            sock.close()


def neura_peer(stack, runner, relay, server, certificate, key, ca, name="localhost", scenario="round-trip",
               options=()):
    side = 1 if server else 0
    command = runner + list(options) + ["--", "server" if server else "client", relay.endpoint(side),
                                        str(certificate), str(key), str(ca), name, scenario]
    peer = Peer(command)
    stack.callback(peer.close)
    line = peer.expect("ADDRESS ", exact=False)
    relay.connect(side, line.removeprefix("ADDRESS "))
    return peer


def complete_pair(client, server, scenario):
    client.send()
    server.send()
    if scenario != "loss-reorder":
        client.expect("NEXT")
        server.expect("NEXT")
        client.send()
        server.send()
    client.expect("DONE")
    server.expect("DONE")
    client.send()
    server.send()
    client.expect("RESULT ok")
    server.expect("RESULT ok")
    client.finish()
    server.finish()


def pair(runner, root, certificates, case, record=False):
    cert, key, client_cert, client_key, wrong_ca = certificates
    with contextlib.ExitStack() as stack:
        relay = Relay(case if case.startswith("handshake-") else "plain")
        stack.callback(relay.close)
        mutual = case in {"mutual", "missing-client-certificate"}
        ca = client_cert if mutual else ""
        server = neura_peer(stack, runner, relay, True, cert, key, ca,
                            scenario=case if case in {"loss-reorder", "mutual"} else "round-trip")
        trace = root / "dtls.trace"
        options = ["--record", str(trace)] if record else []
        client = neura_peer(stack, runner, relay, False,
                            client_cert if case == "mutual" else "", client_key if case == "mutual" else "",
                            wrong_ca if case == "wrong-ca" else cert,
                            "wrong.test" if case == "wrong-hostname" else "localhost",
                            case if case in {"loss-reorder", "idle-read", "receive-error", "mutual"}
                            else "round-trip", options)
        if case in {"wrong-hostname", "wrong-ca"}:
            client.expect("ERROR PermissionDenied")
            client.finish()
        elif case == "missing-client-certificate":
            server.expect("ERROR PermissionDenied")
            server.finish()
        else:
            client.expect("READY")
            server.expect("READY")
            if case in {"idle-read", "receive-error"}:
                client.expect("READ TimedOut" if case == "idle-read" else "READ ConnectionReset")
            if case == "mutual":
                client.expect("CHAIN verified")
                server.expect("CHAIN verified")
            elif case == "round-trip":
                server.expect("CHAIN PermissionDenied")
            relay.arm(case if case in {"duplicate", "truncate", "loss-reorder"} else "plain")
            complete_pair(client, server, case)
            expected = ["RECEIVED second", "RECEIVED first"] if case == "loss-reorder" else [
                "RECEIVED ping-one", "RECEIVED ping-two"]
            assert [line for line in server.output["stdout"] if line.startswith("RECEIVED ")] == expected
        events = {"handshake-drop": ["handshake-drop"],
                  "handshake-reorder": ["handshake-reorder", "distinct-handshake-reorder"],
                  "duplicate": ["duplicate"], "truncate": ["truncate"],
                  "loss-reorder": ["application-drop", "application-reorder"]}
        # Every pair case reaches the server; each one validates the address first.
        relay.check("hello-retry", *events.get(case, []))
        recorded = "\n".join(client.output["stdout"]) + "\n"
        replay_command = runner + ["--replay", str(trace)] + client.command[len(runner) + len(options):]
    if record:
        # Both live peers and the relay are gone. Replay must use the recorded
        # UDP, TLS engine, clock and console events without opening a socket.
        replayed = run(replay_command, input="go\ngo\ngo\n")
        assert replayed == recorded, (recorded, replayed)
        print("PASS public-round-trip-record-replay", flush=True)
    print(f"PASS public-{case}", flush=True)


def revocation(runner, pki, case):
    """CRLs in the trust bundle (tests/stdlib/net-tls/crl_pki.py): a revoked server or client certificate fails
    the handshake on the side that verifies it, and an out-of-date CRL fails the load."""
    server_cert = pki["revoked_server" if case == "crl-revoked-server" else "server"]
    server_key = pki["revoked_server_key" if case == "crl-revoked-server" else "server_key"]
    client_cert = pki["revoked_client" if case == "crl-revoked-client" else "client"]
    client_key = pki["revoked_client_key" if case == "crl-revoked-client" else "client_key"]
    client_ca = pki["ca_expired_crl" if case == "crl-expired" else "ca_crl"]
    with contextlib.ExitStack() as stack:
        relay = Relay("plain")
        stack.callback(relay.close)
        # The round-trip scenario: the chain checks of "mutual" assume self-signed peers.
        server = neura_peer(stack, runner, relay, True, server_cert, server_key, pki["ca_crl"])
        client = neura_peer(stack, runner, relay, False, client_cert, client_key, client_ca)
        if case == "crl-expired":
            client.expect("ERROR InvalidInput")
            client.finish()
        else:
            if case == "crl-revoked-server":
                client.expect("ERROR PermissionDenied")
                client.finish()
            elif case == "crl-revoked-client":
                server.expect("ERROR PermissionDenied")
                server.finish()
            else:
                client.expect("READY")
                server.expect("READY")
                relay.arm("plain")
                complete_pair(client, server, "round-trip")
    print(f"PASS public-{case}", flush=True)


def timeout(runner, certificates, server):
    cert, key, _, _, _ = certificates
    with contextlib.ExitStack() as stack:
        relay = Relay()
        stack.callback(relay.close)
        silent = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        silent.bind(("127.0.0.1", 0))
        relay.connect(0 if server else 1, f"127.0.0.1:{silent.getsockname()[1]}")
        # Its other bound socket is deliberately silent, not an unbound port
        # whose ICMP rejection could replace the intended handshake timeout.
        peer = neura_peer(stack, runner, relay, server, cert if server else "", key if server else "",
                          "" if server else cert, scenario="timeout")
        started = time.monotonic()
        peer.expect("ERROR TimedOut", timeout=4)
        peer.finish()
        assert time.monotonic() - started < 4
        relay.check()
    print(f"PASS public-{'server' if server else 'client'}-timeout", flush=True)


def openssl_client(runner, openssl, certificates):
    cert, key, client_cert, client_key, _ = certificates
    with contextlib.ExitStack() as stack:
        relay = Relay()
        stack.callback(relay.close)
        server = neura_peer(stack, runner, relay, True, cert, key, client_cert)
        client = Peer([str(openssl), "s_client", "-dtls1_3", "-connect", relay.endpoint(0),
                       "-servername", "localhost", "-verify_hostname", "localhost", "-verify_return_error",
                       "-CAfile", str(cert), "-cert", str(client_cert), "-key", str(client_key), "-msg"])
        stack.callback(client.close)
        client.related = server
        client.relay = relay
        server.expect("READY")
        server.send()
        client.send(wire_text("ping-one"))
        client.expect(wire_text("pong-one").rstrip("\n"))
        server.expect("NEXT")
        server.send()
        client.send(wire_text("ping-two"))
        client.expect(wire_text("pong-two").rstrip("\n"))
        server.expect("DONE")
        server.send()
        server.expect("RESULT ok")
        server.finish()
        assert [line for line in server.output["stdout"] if line.startswith("RECEIVED ")] == [
            "RECEIVED ping-one", "RECEIVED ping-two"], server.diagnostic()
        assert client.count(wire_text("pong-two").rstrip("\n")) == 1, client.diagnostic()
        relay.check()
    print("PASS openssl-client-mutual-round-trip", flush=True)


def key_update(runner, peer, certificates, drop=False, reorder=False):
    """A key update requested by an OpenSSL client (neura_dtls_key_update_peer, over the pinned library) of the
    Neura server, between two exchanges, with the update lost once or the server's ACK of it delivered after the
    server's reciprocal update. The peer prints each handshake and ACK record it sends and receives."""
    cert, key, client_cert, client_key, _ = certificates
    with contextlib.ExitStack() as stack:
        relay = Relay()
        stack.callback(relay.close)
        server = neura_peer(stack, runner, relay, True, cert, key, client_cert)
        client = Peer([str(peer), relay.endpoint(0), str(cert), str(client_cert), str(client_key), "localhost"])
        stack.callback(client.close)
        client.related = server
        client.relay = relay
        server.expect("READY")
        client.expect("READY")
        server.send()
        client.send()
        client.expect("RECEIVED pong-one")
        server.expect("NEXT")
        # Second exchange proves the connection still carries both directions
        # after the requested reciprocal update, not merely a buffered reply.
        server.send()
        relay.arm("key-drop" if drop else "key-reorder" if reorder else "plain")
        client.send()
        client.expect("KEYUPDATE")
        # The peer prints UPDATED once its update was acknowledged, then sends ping-two. The server sends its
        # reciprocal update with its next record (before pong-two, or before its ACK in the reorder case, when
        # the client's retransmitted update makes it write); the peer fails unless it arrived and was acknowledged.
        client.expect("UPDATED")
        client.expect("RECEIVED pong-two")
        client.expect("RESULT ok")
        client.finish()
        server.expect("DONE")
        server.send()
        server.expect("RESULT ok")
        server.finish()
        assert [line for line in server.output["stdout"] if line.startswith("RECEIVED ")] == [
            "RECEIVED ping-one", "RECEIVED ping-two"], server.diagnostic()
        # After the client's update: the server's ACK of it, the server's reciprocal update, and the client's ACK
        # of that, in the order the client saw them.
        records = client.output["stdout"]
        assert "MSG >>> KeyUpdate" in records[:records.index("KEYUPDATE")], client.diagnostic()
        after = records[records.index("MSG >>> KeyUpdate") + 1:]
        assert "MSG <<< ACK" in after and "MSG <<< KeyUpdate" in after, client.diagnostic()
        assert "MSG >>> ACK" in after[after.index("MSG <<< KeyUpdate") + 1:], client.diagnostic()
        assert not any("NewSessionTicket" in line for line in records), client.diagnostic()
        if drop:
            # The lost update was sent again.
            assert records.count("MSG >>> KeyUpdate") >= 2, client.diagnostic()
        relay.check(*(["key-drop"] if drop else ["key-reorder", "distinct-key-reorder"] if reorder else []))
    label = "key-update-drop" if drop else "key-update-reorder" if reorder else "key-update"
    print(f"PASS openssl-client-{label}", flush=True)


def openssl_server(runner, openssl, certificates):
    cert, key, client_cert, client_key, _ = certificates
    with contextlib.ExitStack() as stack:
        relay = Relay()
        stack.callback(relay.close)
        server = Peer([str(openssl), "s_server", "-dtls1_3", "-accept", "127.0.0.1:0", "-naccept", "1",
                       "-cert", str(cert), "-key", str(key), "-CAfile", str(client_cert), "-Verify", "1",
                       "-verify_return_error"])
        stack.callback(server.close)
        accepted = server.expect("ACCEPT 127.0.0.1:", exact=False)
        relay.connect(1, accepted.removeprefix("ACCEPT "))
        client = neura_peer(stack, runner, relay, False, client_cert, client_key, cert)
        # A failure shows both peers, the relay's datagram counts and addresses, and the time since
        # the peer started (what separates a slow s_server, a reset socket and an address mismatch).
        client.related = server
        client.relay = relay
        server.relay = relay
        client.expect("READY")
        client.send()
        server.expect(wire_text("ping-one").rstrip("\n"))
        server.send(wire_text("pong-one"))
        client.expect("NEXT")
        client.send()
        server.expect(wire_text("ping-two").rstrip("\n"))
        server.send(wire_text("pong-two"))
        client.expect("DONE")
        client.send()
        client.expect("RESULT ok")
        client.finish()
        relay.check()
    print("PASS openssl-server-mutual-round-trip", flush=True)


def reduced_openssl_server(runner, openssl, certificates):
    """The handshake and the first datagrams of an OpenSSL s_server interop, with no typed input.

    OpenSSL's s_server reads a piped standard input before it looks at the socket on Windows
    (apps/s_server.c, has_stdin_waiting and raw_read_stdin), so nothing can be typed to it there. This starts
    it with -quiet and standard input at end of file from the start (-quiet prints no ACCEPT line, so the
    port is chosen here). Mutual authentication is checked by the handshake itself (the Neura client
    completes it, and s_server verifies the client certificate with -Verify), and s_server must send a
    datagram after the handshake or close the connection. The ping is not required to be printed: with end
    of file on standard input s_server ends after the handshake (it reads zero bytes and stops), and
    s_server -rev and -www do not exist for DTLS, so the full case (openssl_server) is the one that asserts
    the printed ping."""
    cert, key, client_cert, client_key, _ = certificates
    with contextlib.ExitStack() as stack:
        relay = Relay()
        stack.callback(relay.close)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as chooser:
            chooser.bind(("127.0.0.1", 0))
            port = chooser.getsockname()[1]
        server = Peer([str(openssl), "s_server", "-dtls1_3", "-quiet", "-accept", f"127.0.0.1:{port}",
                       "-naccept", "1", "-cert", str(cert), "-key", str(key), "-CAfile", str(client_cert),
                       "-Verify", "1", "-verify_return_error"], stdin=subprocess.DEVNULL)
        stack.callback(server.close)
        relay.connect(1, f"127.0.0.1:{port}")
        client = neura_peer(stack, runner, relay, False, client_cert, client_key, cert)
        client.related = server
        client.relay = relay
        server.relay = relay
        client.expect("READY")
        before = relay.snapshot()["events"].get("packets-1", 0)
        client.send()
        # s_server stops after the handshake (its standard input is at end of file), so its closing
        # datagram can arrive before or after the ping: either a datagram after READY or the client
        # reporting the closed connection is its answer. The peer prints "ERROR <code>" for a failed
        # exchange, and the only acceptable one is the closed connection (the code of dtls-peer.nra's
        # "peer closed before a message"): any other error fails with the client's diagnostic.
        closed = "ERROR test.dtls.closed"
        limit = time.monotonic() + WAIT
        while True:
            errors = [line for line in client.output["stdout"] if line.startswith("ERROR ")]
            assert all(line == closed for line in errors), ("the client failed after the handshake", errors,
                                                           client.diagnostic())
            if relay.snapshot()["events"].get("packets-1", 0) > before:
                answer = "datagram"
                break
            if errors:
                answer = "close"
                break
            assert time.monotonic() < limit, ("s_server sent nothing after the handshake", client.diagnostic())
            time.sleep(0.1)
        printed = any(wire_text("ping-one").rstrip("\n") in line for line in server.output["stdout"])
    print(f"PASS openssl-server-handshake-and-answer (answered by {answer}; the ping was "
          f"{'printed' if printed else 'not printed'})", flush=True)


def reduced_openssl_client(runner, openssl, certificates):
    """The handshake of an OpenSSL s_client interop, with no typed input (see reduced_openssl_server).

    s_client starts with standard input at end of file; the Neura server must complete the mutual
    DTLS 1.3 handshake with it (the server prints READY once it has)."""
    cert, key, client_cert, client_key, _ = certificates
    with contextlib.ExitStack() as stack:
        relay = Relay()
        stack.callback(relay.close)
        server = neura_peer(stack, runner, relay, True, cert, key, client_cert)
        client = Peer([str(openssl), "s_client", "-dtls1_3", "-connect", relay.endpoint(0),
                       "-servername", "localhost", "-verify_hostname", "localhost", "-verify_return_error",
                       "-CAfile", str(cert), "-cert", str(client_cert), "-key", str(client_key), "-ign_eof"],
                      stdin=subprocess.DEVNULL)
        stack.callback(client.close)
        client.related = server
        client.relay = relay
        server.relay = relay
        server.expect("READY")
    print("PASS openssl-client-handshake", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", type=pathlib.Path, required=True)
    parser.add_argument("--openssl", type=pathlib.Path, required=True)
    parser.add_argument("--key-update-peer", type=pathlib.Path, required=True,
                        help="neura_dtls_key_update_peer, the client of the key-update cases")
    parser.add_argument("--case", action="append", choices=CASES + tuple(REDUCED_OPENSSL.values()),
                        help="run only the selected case; repeat to select several")
    args = parser.parse_args()
    assert re.match(r"OpenSSL 4\.1\.0\b", run([str(args.openssl), "version"])), "requires pinned OpenSSL 4.1.0"
    with tempfile.TemporaryDirectory(prefix="neura-dtls-loopback-") as directory:
        root = pathlib.Path(directory)
        cert, key = root / "server.pem", root / "server.key"
        client_cert, client_key = root / "client.pem", root / "client.key"
        wrong_ca, wrong_key = root / "wrong.pem", root / "wrong.key"
        # A regular multi-SAN certificate makes the server flight span several
        # datagrams, so the reorder case can assert it reversed distinct bytes.
        san = "DNS:localhost," + ",".join(f"DNS:loopback-{index:02}.example.test" for index in range(64))
        for certificate, private, name, extensions in [
                (cert, key, "localhost", ["-addext", "subjectAltName=" + san]),
                (client_cert, client_key, "dtls-client", ["-addext", "extendedKeyUsage=clientAuth"]),
                (wrong_ca, wrong_key, "unrelated-root", [])]:
            run([str(args.openssl), "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
                 "-subj", f"/CN={name}", "-keyout", str(private), "-out", str(certificate)] + extensions)
        image = root / "peer.nvr"
        source = pathlib.Path(__file__).with_name("loopback") / "dtls-peer.nra"
        run([str(args.neura), "build", str(source), "-o", str(image)])
        runner = [str(args.neura), "run", str(image)]
        certificates = cert, key, client_cert, client_key, wrong_ca
        pki = None
        for case in args.case or CASES:
            if sys.platform == "win32" and case in REDUCED_OPENSSL:
                # OpenSSL's s_server and s_client on Windows read a piped standard input before they look at
                # the socket (apps/s_server.c, has_stdin_waiting and raw_read_stdin), so the printed ping of
                # the interactive case never arrives. The handshake and the answer do: check those.
                case = REDUCED_OPENSSL[case]
            if case == "openssl-server-reduced":
                reduced_openssl_server(runner, args.openssl, certificates)
            elif case == "openssl-client-reduced":
                reduced_openssl_client(runner, args.openssl, certificates)
            elif case in {"client-timeout", "server-timeout"}:
                timeout(runner, certificates, case == "server-timeout")
            elif case == "denied-net":
                denied = run(runner + ["--deny-net", "--", "client", "127.0.0.1:9", "", "", str(cert),
                                       "localhost", "timeout"])
                assert denied == "ERROR CapabilityDenied\n", denied
                print("PASS public-denied-net", flush=True)
            elif case == "openssl-server":
                openssl_server(runner, args.openssl, certificates)
            elif case == "openssl-client":
                openssl_client(runner, args.openssl, certificates)
            elif case.startswith("crl-"):
                if pki is None:
                    pki = crl_pki.make(args.openssl, root / "crl")
                revocation(runner, pki, case)
            elif case in {"key-update", "key-update-drop", "key-update-reorder"}:
                key_update(runner, args.key_update_peer, certificates, drop=case == "key-update-drop",
                           reorder=case == "key-update-reorder")
            else:
                pair(runner, root, certificates, case, record=case == "round-trip")


if __name__ == "__main__":
    main()
