#!/usr/bin/env python3
"""Writes doq-mapping.trace and doq-mapping.out, the recording that
doq-mapping.nra replays with every capability denied.

The trace is written, not recorded: it gives DoqTransport the provider
answers a loopback server cannot be made to give. Its requests are exactly
the ones the library makes, so they pin every argument of the exchange: the
server 127.0.0.1:853 and name "localhost", ALPN "doq", the transport
parameters (idle 30 s, payload 1,200), the three limits (5 s handshake,
0.5 s query, 5 s reply), the fill read of 65,538 bytes and the 1 ns close,
whose application error code is DOQ_PROTOCOL_ERROR (2) after a reply that
breaks the protocol and DOQ_NO_ERROR (0) otherwise.
A change to any of them, to the query, or to a message the program prints
must change this generator, and the replay fails until it does.

Regenerate from the repository root:

    python3 tests/stdlib/net-dns/programs/doq-mapping-trace.py tests/stdlib/net-dns/programs

then check with `neura build tests/stdlib/net-dns/programs/doq-mapping.nra -o m.nvr` and
`neura run --deny-all --replay tests/stdlib/net-dns/programs/doq-mapping.trace m.nvr`.
"""

import pathlib
import sys
Q = r'"\x00!\x00\x00\x01\x00\x00\x01\x00\x00\x00\x00\x00\x00\x03www\x07example\x03com\x00\x00\x01\x00\x01"'
R = r'"\x00!\x00\x00\x81\x00\x00\x01\x00\x00\x00\x00\x00\x00\x03www\x07example\x03com\x00\x00\x01\x00\x01"'
NONE = "18446744073709551615"
C = 16777217
connect = 'request neura.net.quic.connect 1 ["127.0.0.1", 853, 5000000000, "localhost", ["doq"], 0, 30000000000, 1200, 0, 0, 0]'
ok_conn = lambda alpn: f'ok [{C}, "{alpn}", 0, "127.0.0.1", 853]'
open_ = f'request neura.net.quic.open_stream 1 [{C}, 1]'
write = f'request neura.net.quic.stream_write 1 [{C}, 0, {Q}, 1, 500000000]'
read = f'request neura.net.quic.stream_read 2 [{C}, 0, 65538, 5000000000, 1]'
close = f'request neura.net.quic.close 1 [{C}, 0, 0, 1]'
close_broken = f'request neura.net.quic.close 1 [{C}, 2, 0, 1]'
sent = [connect, ok_conn("doq"), open_, "ok 0", write, f"ok [35, 0, {NONE}, 1]", read]
# Replies that break the protocol: another ID, the QR bit clear, a byte after the reply.
BAD_ID = R.replace(r'"\x00!\x00\x00', r'"\x00!\x12\x34', 1)
NOT_RESPONSE = R.replace(r'\x81', r'\x01', 1)
TRAILING = R[:-1] + 'X"'
P = "(127.0.0.1:853)"
cases = [
 ("handshake", [connect, "error 12"], f"TimedOut: DoQ exchange failed: the handshake did not complete within 5 s {P}"),
 ("alpn", [connect, ok_conn("h3"), close, "ok 0"], f'ConnectionReset: DoQ exchange failed: the server selected ALPN "h3" {P}'),
 ("busy", [connect, ok_conn("doq"), open_, "error 17", close, "ok 0"], f"ConnectionReset: DoQ exchange failed: opening a stream {P}"),
 ("write-reset", [connect, ok_conn("doq"), open_, "ok 0", write, f"ok [0, 1, 4, 0]", close, "ok 0"],
  f"ConnectionReset: DoQ exchange failed: the server reset the stream with application error 4 {P}"),
 ("write-short", [connect, ok_conn("doq"), open_, "ok 0", write, f"ok [10, 0, {NONE}, 0]", close, "ok 0"],
  f"TimedOut: DoQ exchange failed: sent 10 of 35 query bytes within 0.5 s {P}"),
 ("read-reset", [connect, ok_conn("doq"), open_, "ok 0", write, f"ok [35, 0, {NONE}, 1]", read, 'ok ["", 1, 9]', close, "ok 0"],
  f"ConnectionReset: DoQ exchange failed: the server reset the stream with application error 9 {P}"),
 ("read-closed", [connect, ok_conn("doq"), open_, "ok 0", write, f"ok [35, 0, {NONE}, 1]", read, r'ok ["\x00!\x00\x00\x81", 3, 10]', close, "ok 0"],
  f"ConnectionReset: DoQ exchange failed: the connection closed with transport error 10 {P}"),
 ("cancelled", [connect, ok_conn("doq"), open_, "ok 0", write, f"ok [35, 0, {NONE}, 1]", read, r'ok ["\x00!\x00\x00", 5, 15]', close, "ok 0"],
  f"Cancelled: DoQ exchange failed: reading the reply {P}"),
 ("open-closed", [connect, ok_conn("doq"), open_, "error 1", close, "ok 0"],
  f"Closed: DoQ exchange failed: opening a stream: the connection is closed {P}"),
 ("read-closed-id", [*sent, "error 1", close, "ok 0"],
  f"Closed: DoQ exchange failed: reading the reply: the connection is closed {P}"),
 ("write-over", [connect, ok_conn("doq"), open_, "ok 0", write, f"ok [99, 0, {NONE}, 0]", close, "ok 0"],
  f"Other: DoQ exchange failed: the query write reported 99 of 35 bytes sent {P}"),
 ("write-negative", [connect, ok_conn("doq"), open_, "ok 0", write, f"ok [4294967291, 0, {NONE}, 0]", close, "ok 0"],
  f"Other: DoQ exchange failed: the query write reported -5 of 35 bytes sent {P}"),
 ("code-big", [*sent, r'ok ["\x00!", 5, 4294967296]', close, "ok 0"],
  f"Other: DoQ exchange failed: reading the reply: the host answered error code 4294967296 {P}"),
 ("code-negative", [*sent, rf'ok ["\x00!", 5, {NONE}]', close, "ok 0"],
  f"Other: DoQ exchange failed: reading the reply: the host answered error code -1 {P}"),
 ("short", [*sent, rf'ok ["\x00\x05\x00\x00\x81\x00\x00", 4, {NONE}]', close_broken, "ok 0"],
  f"InvalidInput: DoQ exchange failed: the reply is shorter than a DNS header {P}"),
 ("bad-id", [*sent, f"ok [{BAD_ID}, 4, {NONE}]", close_broken, "ok 0"],
  f"InvalidInput: DoQ exchange failed: the reply's DNS ID is not 0 {P}"),
 ("not-response", [*sent, f"ok [{NOT_RESPONSE}, 4, {NONE}]", close_broken, "ok 0"],
  f"InvalidInput: DoQ exchange failed: the reply is not a response {P}"),
 ("trailing", [*sent, f"ok [{TRAILING}, 4, {NONE}]", close_broken, "ok 0"],
  f"InvalidInput: DoQ exchange failed: bytes follow the reply {P}"),
 ("truncated", [*sent, rf'ok ["\x00!\x00\x00\x81", 4, {NONE}]', close_broken, "ok 0"],
  f"UnexpectedEnd: DoQ exchange failed: the stream ended inside the reply {P}"),
 ("valid", [connect, ok_conn("doq"), open_, "ok 0", write, f"ok [35, 0, {NONE}, 1]", read, f"ok [{R}, 4, {NONE}]", close, "ok 0"],
  "reply id 4660, response true"),
]
trace = ["neura-trace 1"]
out = []
for label, lines, text in cases:
    trace += lines
    line = f"{label}: {text}"
    out.append(line)
    # A console line's quotes are escaped in the trace.
    escaped = line.replace('"', r'\"')
    trace += [f'request neura.console.write_line 1 ["{escaped}"]', "ok 0"]
trace.append("outcome completed 0")
d = sys.argv[1] if len(sys.argv) > 1 else str(pathlib.Path(__file__).parent)
open(f"{d}/doq-mapping.trace", "w").write("\n".join(trace) + "\n")
open(f"{d}/doq-mapping.out", "w").write("\n".join(out) + "\n")
