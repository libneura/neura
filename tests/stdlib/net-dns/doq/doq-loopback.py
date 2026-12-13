#!/usr/bin/env python3
"""DNS over QUIC on the loopback interface: Std.Net.Dns.DoqTransport on the
general QUIC provider (doq/client.nra) against doq/responder.nra.

Every exchange is given its CA bundle explicitly, so the requests are the
same on every system, except one case on POSIX systems that leaves it out
and verifies with the system trust that SSL_CERT_FILE sets.

1. For every responder mode, and for a name or a CA bundle the client
   rejects, the client sends the RFC 8484 example query with ID 0 behind its
   length, which the responder prints, and reports the reply or the error
   kind CASES lists. Where the server closes the connection, the message
   carries the QUIC error's code.
2. The system trust (POSIX only). The explicit CA bundle wins over
   SSL_CERT_FILE; without the file capability, or without the network
   capability, the exchange reports CapabilityDenied. A
   CA bundle that does not exist gives NotFound, one that is not PEM
   PermissionDenied, a port nothing listens on TimedOut (after the 5 s
   handshake limit), and a server that offers only ALPN "h3"
   ConnectionReset.
3. The exchange's requests are connect, open_stream, stream_write with FIN,
   stream_read version 2 and close.
4. A query in a task lets the main task run while it waits: the main task's
   console line is requested before the query's open_stream, that is while
   its connect is pending (doq/tasks.nra). Cancelling the scope ends the
   query with Cancelled: at once, which reaches the connect, and half a
   second later, which reaches the reply's read, answered with error 15 by a
   silent server and with the bytes it read, ending 5 and code 15, by one
   that sent its reply without the FIN. All recorded and replayed.
5. The valid and truncated exchanges and the task programs in tiers 0, 1, 2,
   2 with the JIT and NEURA_TIER3=off with the JIT (on Windows, which has no
   JIT, those two run tier 2 with the JIT automatic), each recorded and replayed
   with every capability denied in the same setting, and the valid exchange
   under the shadow oracle (NEURA_TIER_CHECK=2).

On Windows the system-trust case is left out: the provider's system trust
there is the Windows certificate store, which SSL_CERT_FILE does not reach,
and no test installs anything in a machine's store.
"""

import argparse
import os
import pathlib
import re
import socket
import subprocess
import sys
import tempfile

QUERY_HEX = "002100000100000100000000000003777777076578616d706c6503636f6d0000010001"
REPLY = "reply id 4660, response true, questions 1, answers 0, rcode 0"

# Responder mode, server name, trust ("good" or "bad" CA bundle), what the
# client reports (a reply line or an error kind), and whether the responder
# receives the query.
CASES = (
    ("valid", "localhost", "good", REPLY, True),
    ("truncated", "localhost", "good", "UnexpectedEnd", True),
    ("close", "localhost", "good", "ConnectionReset", True),
    ("silent", "localhost", "good", "TimedOut", True),
    ("nofin", "localhost", "good", "TimedOut", True),
    ("extra", "localhost", "good", "InvalidInput", True),
    ("badid", "localhost", "good", "InvalidInput", True),
    ("noqr", "localhost", "good", "InvalidInput", True),
    ("short", "localhost", "good", "InvalidInput", True),
    ("valid", "somewhere.invalid", "good", "PermissionDenied", False),
    ("valid", "localhost", "bad", "PermissionDenied", False),
)

# Windows has no JIT, and --jit=on is refused there: its two JIT legs run
# tier 2 with the JIT left automatic, which takes the interpreter, and are
# labelled so. They are kept although the plain tier 2 leg also runs the
# interpreter there, because their option path differs: the JIT is chosen
# automatically instead of turned off, and the second sets NEURA_TIER3=off.
if os.name == "nt":
    JIT, JIT_LABEL = [], "tier 2, JIT automatic (the interpreter on Windows)"
else:
    JIT, JIT_LABEL = ["--jit=on"], "tier 2 with the JIT"
TIERS = (
    ("tier 0", ["--tier=0"], {}),
    ("tier 1", ["--tier=1"], {}),
    ("tier 2", ["--tier=2", "--jit=off"], {}),
    (JIT_LABEL, ["--tier=2", *JIT], {}),
    ("NEURA_TIER3=off, " + JIT_LABEL, ["--tier=2", *JIT], {"NEURA_TIER3": "off"}),
)


def run(command, environment=None, expect=0):
    result = subprocess.run(command, text=True, capture_output=True, timeout=120,
                            env={**os.environ, **(environment or {})})
    assert result.returncode == expect, (command, result.returncode, result.stdout, result.stderr)
    return result


class Responder:
    def __init__(self, neura, image, cert, key, mode, alpn="doq"):
        self.process = subprocess.Popen([str(neura), "run", "--allow-net", "--allow-fs", str(image), "--",
                                         str(cert), str(key), mode, alpn], stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True)
        line = self.process.stdout.readline()
        found = re.fullmatch(r"PORT (\d+)\n", line)
        assert found, line
        self.port = found.group(1)

    def finish(self):
        """What the responder received: the hex of the query, or None. The
        responder is ended once the client has: it has printed what it read."""
        try:
            out, _ = self.process.communicate(timeout=1)
        except subprocess.TimeoutExpired:
            self.process.kill()
            out, _ = self.process.communicate()
        found = re.search(r"^server received ([0-9a-f]*)$", out, re.MULTILINE)
        return found.group(1) if found else None


def outcome(stdout):
    """The reply line, or the error's kind and message."""
    line = stdout.strip()
    if line.startswith("reply "):
        return line, ""
    found = re.fullmatch(r"error (\w+): (.*)", line)
    assert found, line
    return found.group(1), found.group(2)


def exchange(neura, image, responder_image, cert, key, trust, mode, name, record=None, options=()):
    responder = Responder(neura, responder_image, cert, key, mode)
    command = [str(neura), "run", "--allow-net", *options]
    if record:
        command += ["--record", str(record)]
    result = run(command + [str(image), "--", responder.port, name, str(trust)])
    return outcome(result.stdout), responder.finish(), responder.port


def requests(trace):
    return [line.split()[1] + " " + line.split()[2] for line in trace.read_text().splitlines()
            if line.startswith("request ") and not line.startswith("request neura.console.")]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", type=pathlib.Path, required=True)
    parser.add_argument("--openssl", type=pathlib.Path, required=True)
    args = parser.parse_args()
    assert re.match(r"OpenSSL 4\.1\.0\b", run([str(args.openssl), "version"]).stdout), "requires pinned OpenSSL 4.1.0"
    here = pathlib.Path(__file__).parent
    with tempfile.TemporaryDirectory(prefix="neura-doq-loopback-") as directory:
        root = pathlib.Path(directory)
        cert, key = root / "server.pem", root / "server.key"
        other_cert, other_key = root / "other.pem", root / "other.key"
        for certificate, private in ((cert, key), (other_cert, other_key)):
            run([str(args.openssl), "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
                 "-days", "2", "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost",
                 "-keyout", str(private), "-out", str(certificate)])
        responder, new, tasks = root / "responder.nvr", root / "client.nvr", root / "tasks.nvr"
        for source, image in (("responder.nra", responder), ("client.nra", new), ("tasks.nra", tasks)):
            run([str(args.neura), "build", str(here / source), "-o", str(image)])
        trusts = {"good": cert, "bad": other_cert}

        # 1. Every responder mode, and the rejected handshakes.
        for mode, name, trust, expected, receives in CASES:
            (kind, message), received, _ = exchange(args.neura, new, responder, cert, key, trusts[trust], mode,
                                                    name)
            assert kind == expected, (mode, name, trust, kind, message)
            assert received == (QUERY_HEX if receives else None), (mode, received)
            if mode == "close":
                assert "application error 5" in message, message
            print(f"  {mode}, {name}, {trust} trust: {expected}; {message}", flush=True)
        print("PASS the query's bytes and the outcome of every case", flush=True)

        # 2. The system trust, an explicit CA bundle, the capabilities, and failures at or before the
        # handshake.
        checked = []
        if os.name == "nt":
            print("  the system trust: not on Windows, whose system trust is the certificate store", flush=True)
        else:
            checked.append("the system trust")
            responder_process = Responder(args.neura, responder, cert, key, "valid")
            result = run([str(args.neura), "run", "--allow-net", str(new), "--", responder_process.port,
                          "localhost"], {"SSL_CERT_FILE": str(cert)})
            assert outcome(result.stdout) == (REPLY, ""), result.stdout
            assert responder_process.finish() == QUERY_HEX
        responder_process = Responder(args.neura, responder, cert, key, "valid")
        result = run([str(args.neura), "run", "--allow-net", "--allow-fs", str(new), "--", responder_process.port,
                      "localhost", str(cert)], {"SSL_CERT_FILE": str(other_cert)})
        assert outcome(result.stdout) == (REPLY, ""), result.stdout
        assert responder_process.finish() == QUERY_HEX
        # neura run grants files and the network unless --deny-all takes them away.
        for options in (["--deny-all", "--allow-net"], ["--deny-all", "--allow-fs"]):
            denied = run([str(args.neura), "run", *options, str(new), "--", "853", "localhost", str(cert)])
            assert outcome(denied.stdout)[0] == "CapabilityDenied", (options, denied.stdout)
        closed = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        closed.bind(("127.0.0.1", 0))
        closed_port = str(closed.getsockname()[1])
        closed.close()
        not_pem = root / "not-pem.pem"
        not_pem.write_text("not a certificate\n")
        kinds = []
        for bundle in (cert, root / "missing.pem", not_pem):
            result = run([str(args.neura), "run", "--allow-net", "--allow-fs", str(new), "--", closed_port,
                          "localhost", str(bundle)])
            kinds.append(outcome(result.stdout)[0])
        assert kinds == ["TimedOut", "NotFound", "PermissionDenied"], kinds
        other = Responder(args.neura, responder, cert, key, "valid", "h3")
        result = run([str(args.neura), "run", "--allow-net", str(new), "--", other.port, "localhost", str(cert)])
        assert outcome(result.stdout)[0] == "ConnectionReset", result.stdout
        assert other.finish() is None
        checked += ["an explicit CA bundle", "the capabilities", "a closed port",
                    "a missing or unreadable CA bundle", "a server without doq"]
        print("PASS " + ", ".join(checked[:-1]) + " and " + checked[-1], flush=True)

        # 3. The requests of one exchange.
        trace = root / "exchange.trace"
        exchange(args.neura, new, responder, cert, key, cert, "valid", "localhost", trace)
        assert requests(trace) == ["neura.net.quic.connect 1", "neura.net.quic.open_stream 1",
                                   "neura.net.quic.stream_write 1", "neura.net.quic.stream_read 2",
                                   "neura.net.quic.close 1"], requests(trace)
        print("PASS one exchange makes the QUIC requests", flush=True)

        # 4 and 5. Tasks and every tier setting, recorded and replayed.
        for label, options, environment in TIERS:
            for mode, expected in (("valid", REPLY), ("truncated", "UnexpectedEnd")):
                trace = root / f"tier-{mode}.trace"
                responder_process = Responder(args.neura, responder, cert, key, mode)
                live = run([str(args.neura), "run", "--allow-net", *options, "--record", str(trace), str(new), "--",
                            responder_process.port, "localhost", str(cert)], environment)
                assert responder_process.finish() == QUERY_HEX, (label, mode)
                assert outcome(live.stdout)[0] == expected, (label, mode, live.stdout)
                replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(new),
                                "--", responder_process.port, "localhost", str(cert)], environment)
                assert replayed.stdout == live.stdout, (label, mode, live.stdout, replayed.stdout)
            for variant, mode in (("plain", "valid"), ("cancel", "silent"), ("late", "silent"), ("late", "nofin")):
                trace = root / f"tier-tasks-{variant}-{mode}.trace"
                responder_process = Responder(args.neura, responder, cert, key, mode)
                live = run([str(args.neura), "run", "--allow-net", *options, "--record", str(trace), str(tasks),
                            "--", responder_process.port, "localhost", str(cert), variant], environment)
                responder_process.finish()
                lines = live.stdout.splitlines()
                assert lines[0] == "main runs while the asker is asking", (label, variant, lines)
                recorded = trace.read_text().splitlines()
                if variant == "plain":
                    assert lines[-1] == "asker: reply id 4660, response true", (label, variant, lines)
                    main_line = next(i for i, line in enumerate(recorded) if "main runs while" in line)
                    opened = next(i for i, line in enumerate(recorded)
                                  if line.startswith("request neura.net.quic.open_stream "))
                    assert main_line < opened, (label, "the main task ran only after the connect")
                else:
                    assert lines[-1].startswith("asker: error Cancelled: "), (label, variant, lines)
                    assert any(line.endswith(" cancelled") for line in recorded if line.startswith("deliver ")), label
                if variant == "late":
                    read = next(i for i, line in enumerate(recorded)
                                if line.startswith("request neura.net.quic.stream_read 2 "))
                    answer = recorded[read + 1]
                    if mode == "silent":
                        assert answer == "error 15", (label, mode, answer)
                    else:
                        assert answer.startswith("ok [") and answer.endswith(", 5, 15]"), (label, mode, answer)
                replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(tasks),
                                "--", responder_process.port, "localhost", str(cert), variant], environment)
                assert replayed.stdout == live.stdout, (label, variant, live.stdout, replayed.stdout)
            print(f"  {label}: valid, truncated, a query in a task, and cancels at the connect and at the reply, "
                  f"each replayed", flush=True)
        responder_process = Responder(args.neura, responder, cert, key, "valid")
        shadow = run([str(args.neura), "run", "--allow-net", str(new), "--", responder_process.port, "localhost",
                      str(cert)], {"NEURA_TIER_CHECK": "2"})
        responder_process.finish()
        assert outcome(shadow.stdout) == (REPLY, ""), shadow.stdout
        print("PASS every tier setting with replay, tasks and cancellation, and the shadow oracle", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
