#!/usr/bin/env python3
"""Whole-call gRPC deadlines of Std.Net.Rpc.Grpc's client (deadline/client.nra) against misbehaving HTTP/2 peers.

Each case makes one call with a deadline to a raw h2c (or TLS) peer written here, and the call must end with
DEADLINE_EXCEEDED within the deadline plus GRANULARITY_MS of its start, its status message naming where the deadline
was noticed (a read or a TLS write that it ended, or the start of a wait after it passed), or complete inside it:

- send: the peer never grants flow-control window, so a 200,000-octet message stalls after 65,535 octets.
- stall: the peer answers the header fields, then nothing.
- trickle: the peer sends a message every 200 ms, each read inside any per-read bound, while the call passes its
  1,100 ms deadline (about five messages arrive first).
- prompt: a unary call the peer answers after 700 ms, inside a 1,000 ms deadline: OK.
- unary-stall: a unary call (the whole-body path); the peer answers the header fields, then nothing.
- keep-timeout (with --openssl): a write timeout the program set on its TLS stream after the client took it survives
  a call without a deadline and a call with one (a deadline lowers it only while its call runs).
- tls-send (with --openssl): the peer advertises the largest windows over TLS and stops reading the socket; the
  client sends 64 KiB messages until its TLS write blocks, and the deadline ends that write.

Each case runs at tier 0 and at tier 2 (JIT where this platform has it), live with --record, then replayed from
its trace with --deny-all; the replay prints the same lines.

tcp-send is the documented limit: over plain TCP the same peer leaves the client's write blocked, since the TCP
write has no timeout. The case checks that the client is still running GRACE seconds after the deadline (and on
Linux that its threads are asleep, so blocked rather than computing), then stops it. If the deadline passes before the
client has filled the socket buffers, the case runs again with a longer deadline (TCP_SEND_DEADLINES_MS).
"""

import argparse
import re
import pathlib
import platform
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time

PREFACE = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
DATA, HEADERS, RST_STREAM, SETTINGS, PING, GOAWAY, WINDOW_UPDATE = 0, 1, 3, 4, 6, 7, 8
END_STREAM, END_HEADERS, ACK = 1, 4, 1
GRANULARITY_MS = 500
GRACE = 3
# The two places a client's deadline is noticed. A read that is waiting when the deadline passes times out (READ). A
# deadline that passes while the client computes, between two waits, is noticed as the next wait would start, which
# then fails at once (STARTED_LATE).
READ = "stream read failed"
STARTED_LATE = "the stream's deadline passed"
# Each case: its deadline in milliseconds, a pattern of the client's first line, and where its status message may say
# the deadline was noticed (None for a call that succeeds). trickle gets about five messages; one either way is a
# loaded machine's jitter.
# send and trickle accept both places, because both happen there. send encodes and frames its 200,000-octet message
# before its last wait, which at tier 0 takes about half its deadline on an idle machine, so on a loaded one the
# deadline can pass first. A trickle message can arrive just before the deadline, and the next read then starts after
# it. stall and unary-stall accept only the read: they compute for a few milliseconds before the read that the
# deadline ends, so STARTED_LATE there would mean a read ended before the deadline or the client computed for most
# of it.
CASES = {
    "send": (600, "status 4, 0 messages, on time", (READ, STARTED_LATE)),
    "stall": (600, "status 4, 0 messages, on time", (READ,)),
    "trickle": (1100, r"status 4, [456] messages, on time", (READ, STARTED_LATE)),
    "prompt": (1000, "status 0, 1 messages, inside", None),
    "unary-stall": (600, "status 4, 0 messages, on time", (READ,)),
}
# tls-send's deadline per tier: the client must fill the socket buffers (about 27 messages of 64 KiB on Linux) before
# it, so that a blocked TLS write is what the deadline ends, and the status message must say so. Filling them is
# computation the deadline does not interrupt, several seconds at tier 0; each message of it takes well under
# GRANULARITY_MS, so the call still ends within the granularity if the deadline passes between two of them. It would
# then end with STARTED_LATE, which this case does not accept: it is here to show that the deadline ends a blocked
# TLS write.
# Both stay well under a TLS stream's own 30 s write timeout, so the deadline, not that timeout, ends the write.
FLOOD_DEADLINE_MS = {"tier 0": 15000, "tier 2": 6000}
# Building the flood's messages takes more than the default step limit at tier 0.
BIG_STEPS = ["--max-steps", "4000000000"]

def frame(kind, flags, stream, payload=b""):
    return struct.pack(">I", len(payload))[1:] + bytes([kind, flags]) + struct.pack(">I", stream) + payload


def literal(name, value):
    """An HPACK literal field without indexing, with a new name; no Huffman coding."""
    name, value = name.encode(), value.encode()
    assert len(name) < 127 and len(value) < 127
    return b"\x00" + bytes([len(name)]) + name + bytes([len(value)]) + value


def response_fields():
    return b"\x88" + literal("content-type", "application/grpc")  # \x88: :status 200, static index 8.


def message(text):
    body = text.encode()
    return b"\x00" + struct.pack(">I", len(body)) + body


class Peer:
    """Serves one connection in the manner of `mode`."""

    def __init__(self, mode, context=None):
        self.mode = mode
        self.context = context
        self.listener = socket.socket()
        if mode.endswith("-send") and mode != "send":
            # A small receive buffer, so the client's writes fill the path soon after the peer stops reading.
            self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(1)
        self.port = self.listener.getsockname()[1]
        self.done = threading.Event()
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def close(self):
        self.done.set()
        self.listener.close()

    def serve(self):
        try:
            connection, _ = self.listener.accept()
        except OSError:
            return
        try:
            if self.context:
                connection = self.context.wrap_socket(connection, server_side=True)
            self.talk(connection)
        except (OSError, ssl.SSLError):
            pass
        finally:
            self.done.wait(30)
            try:
                connection.close()
            except OSError:
                pass

    def talk(self, connection):
        buffered = b""

        def read_exactly(count):
            nonlocal buffered
            while len(buffered) < count:
                chunk = connection.recv(65536)
                if not chunk:
                    raise OSError("closed")
                buffered += chunk
            out, buffered = buffered[:count], buffered[count:]
            return out

        assert read_exactly(len(PREFACE)) == PREFACE
        if self.mode in ("tcp-send", "tls-send"):
            # SETTINGS_INITIAL_WINDOW_SIZE (4) at its largest, and the connection window raised to match.
            largest = 2 ** 31 - 1
            connection.sendall(frame(SETTINGS, 0, 0, struct.pack(">HI", 4, largest)) +
                               frame(WINDOW_UPDATE, 0, 0, struct.pack(">I", largest - 65535)))
        else:
            connection.sendall(frame(SETTINGS, 0, 0))
        while not self.done.is_set():
            header = read_exactly(9)
            length = int.from_bytes(header[:3], "big")
            kind, flags = header[3], header[4]
            stream = int.from_bytes(header[5:9], "big") & 0x7FFFFFFF
            payload = read_exactly(length)
            if kind == SETTINGS and not flags & ACK:
                connection.sendall(frame(SETTINGS, ACK, 0))
            elif kind == PING and not flags & ACK:
                connection.sendall(frame(PING, ACK, 0, payload))
            elif kind == HEADERS:
                self.answer(connection, stream, bool(flags & END_STREAM))
                if self.mode in ("tcp-send", "tls-send"):
                    # Stop reading: the client's writes fill the socket buffers and then block.
                    self.done.wait(60)
                    return

    def answer(self, connection, stream, ended):
        if self.mode in ("stall", "trickle", "unary-stall"):
            connection.sendall(frame(HEADERS, END_HEADERS, stream, response_fields()))
        if self.mode == "trickle":
            # Message k goes out 200 ms * k after the header fields, not 200 ms after the one before it: a wait
            # that ends late (by up to 160 ms on the macOS runners) then delays its own message only. With
            # each wait starting where the last one ended, the fourth message left 1,050 to 1,400 ms after the
            # client's launch there, and the client rightly counted three inside its 1,100 ms.
            started = time.monotonic()
            for index in range(20):
                if self.done.wait(max(0.0, started + 0.2 * (index + 1) - time.monotonic())):
                    return
                connection.sendall(frame(DATA, 0, stream, message("tick")))
        if self.mode in ("prompt", "keep-timeout"):
            time.sleep(0.7)
            connection.sendall(frame(HEADERS, END_HEADERS, stream, response_fields()) +
                               frame(DATA, 0, stream, message("pong")) +
                               frame(HEADERS, END_HEADERS | END_STREAM, stream, literal("grpc-status", "0")))


def tiers():
    jit = "on" if platform.system() == "Linux" and platform.machine() in ("x86_64", "AMD64") else "auto"
    return [("tier 0", ["--tier=0"]), (f"tier 2, jit {jit}", ["--tier=2", f"--jit={jit}"])]


def ended_by(name, line, causes):
    """Whether `line` is the status message of a deadline that one of `causes` noticed."""
    return line.startswith(f"{name}: deadline exceeded: ") and \
        any(line.endswith(f"passed in a wait ({cause})") for cause in causes)


def run_case(args, image, work, name, expected, causes, deadline=None, context=None, ca=None):
    for label, options in tiers():
        within = deadline if deadline is not None else FLOOD_DEADLINE_MS[label.split(",")[0]]
        peer = Peer(name, context)
        trace = work / f"{name}-{options[0][2:]}.trace"
        steps = BIG_STEPS if name == "tls-send" else []
        command = [args.neura, "run", *options, *steps, "--record", str(trace), str(image), "--", name,
                   f"127.0.0.1:{peer.port}", str(within), str(GRANULARITY_MS)] + ([ca] if ca else [])
        try:
            live = subprocess.run(command, capture_output=True, text=True, timeout=120)
        finally:
            peer.close()
        assert live.returncode == 0, (name, label, live.stdout, live.stderr)
        lines = live.stdout.strip().split("\n")
        assert re.match(f"{re.escape(name)}: {expected}", lines[0]), (label, lines, expected)
        if causes is None:
            assert len(lines) == 1, (label, lines)
        else:
            assert len(lines) == 2 and ended_by(name, lines[1], causes), (label, lines, causes)
        replay = subprocess.run([args.neura, "run", *options, *steps, "--deny-all", "--replay", str(trace), str(image), "--",
                                 *command[command.index("--") + 1:]], capture_output=True, text=True, timeout=120)
        assert replay.returncode == 0 and replay.stdout == live.stdout, (name, label, replay.stdout, replay.stderr)
        print(f"PASS {name} ({label}, {within} ms, live and replayed): {' / '.join(lines)}")


def thread_states(pid):
    """The scheduler state of each thread of `pid` (Linux: /proc), or None elsewhere."""
    tasks = pathlib.Path(f"/proc/{pid}/task")
    if not tasks.is_dir():
        return None
    return [(task / "stat").read_text().rsplit(")", 1)[1].split()[0] for task in tasks.iterdir()]


# tcp-send's deadlines, tried in turn. The case is about a write that is blocked when the deadline passes, so the
# client must fill the socket buffers first. Where tier 2 has no JIT a loaded machine can take longer than the first
# deadline for that (a macOS x86-64 runner sent 7 messages in its 6 s); the deadline then passes while the client
# computes, the next wait notices it (STARTED_LATE) and the client ends without any write having waited, on time or,
# when that wait starts more than the granularity after the deadline, late. That run shows nothing about the limit,
# so the case runs again with a longer deadline, four times the last one each time: the third is enough for a
# machine sixteen times slower than one that fills the buffers inside the first. A client that ends in any other
# way, or that ends at the last deadline, fails the case.
TCP_SEND_DEADLINES_MS = (FLOOD_DEADLINE_MS["tier 2"], 4 * FLOOD_DEADLINE_MS["tier 2"], 16 * FLOOD_DEADLINE_MS["tier 2"])


def tcp_write_limit(args, image):
    """The plain-TCP write the deadline cannot reach: GRACE seconds after its deadline the client is still running,
    and on Linux every one of its threads is asleep (not computing), twice a second apart: blocked in the write."""
    label, options = tiers()[1]
    for attempt, deadline in enumerate(TCP_SEND_DEADLINES_MS):
        ended = tcp_write_blocked(args, image, label, options, deadline)
        if ended is None:
            return
        lines = ended.strip().split("\n")
        first = r"tcp-send: status 4, 0 messages, (on time|late \d+), \d+ sent$"
        computing = len(lines) == 2 and re.match(first, lines[0]) and ended_by("tcp-send", lines[1], (STARTED_LATE,))
        if not computing or attempt + 1 == len(TCP_SEND_DEADLINES_MS):
            raise AssertionError(f"tcp-send ended, though the TCP write has no timeout: {ended!r}")
        print(f"RETRY tcp-send ({label}, {deadline} ms): the deadline passed before a write waited: {lines[0]}")


def tcp_write_blocked(args, image, label, options, deadline):
    """Runs tcp-send with `deadline` and checks that its write is blocked GRACE seconds after it. Returns None then,
    or what the client printed if it ended first."""
    peer = Peer("tcp-send")
    process = subprocess.Popen([args.neura, "run", *options, *BIG_STEPS, str(image), "--", "tcp-send",
                                f"127.0.0.1:{peer.port}", str(deadline), str(GRANULARITY_MS)],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        try:
            process.wait(timeout=deadline / 1000 + GRACE)
            return process.stdout.read()
        except subprocess.TimeoutExpired:
            pass
        states = []
        for _ in range(2):
            states.append(thread_states(process.pid))
            time.sleep(1)
        assert process.poll() is None, "tcp-send ended while it was observed"
        if states[0] is None:
            how = "still running (thread states not observable here)"
        else:
            assert all(state in ("S", "D") for sample in states for state in sample), states
            how = f"still running with all {len(states[0])} threads asleep"
        print(f"PASS tcp-send ({label}): {GRACE} s after its {deadline} ms deadline the client is {how}: its "
              "plain-TCP write is blocked (a known limit: the TCP write has no timeout)")
        return None
    finally:
        process.kill()
        process.wait(timeout=10)
        peer.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--openssl", help="an OpenSSL command line tool, for the TLS case")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="neura-rpc-deadline-") as name:
        work = pathlib.Path(name)
        image = work / "client.nvr"
        source = pathlib.Path(args.source) / "tests/stdlib/net-rpc/deadline/client.nra"
        subprocess.run([args.neura, "build", str(source), "-o", str(image)], check=True)
        for case, (deadline, expected, causes) in CASES.items():
            run_case(args, image, work, case, expected, causes, deadline)
        if args.openssl:
            certificate, key = work / "certificate.pem", work / "key.pem"
            subprocess.run([args.openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj",
                            "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", "-keyout",
                            str(key), "-out", str(certificate)], check=True, capture_output=True)
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(str(certificate), str(key))
            context.set_alpn_protocols(["h2"])
            run_case(args, image, work, "tls-send", "status 4, 0 messages, on time", ("TLS write failed",), None,
                     context, str(certificate))
            run_case(args, image, work, "keep-timeout",
                     "write timeout 7 s after a call without a deadline, 7 s after one with$", None, 0, context,
                     str(certificate))
        else:
            print("SKIP tls-send: no --openssl")
        tcp_write_limit(args, image)


if __name__ == "__main__":
    main()
