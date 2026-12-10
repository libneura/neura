#!/usr/bin/env python3
"""QUIC handles shared between tasks over loopback (lane net-a milestone A1-0).

Builds loopback/p1-spike.nra, runs it live several times, records one run and
replays it with every capability denied, and checks the trace:

1. the coordinator's accept_stream and the two readers' stream_read were
   all pending at once (host-quic-provider shows their completion in one
   driver pass, which a live run cannot force: it depends on when the
   datagrams arrive);
2. the replay reproduces the output and touches no host service;
3. a closed connection's ID fails with Closed, also after a later connection
   reused its provider slot with a new generation;
4. a second read on a stream with a read pending fails at once (quic.busy);
5. the peer's application close code reaches a reader, and the trace records
   it in the read's success value ([bytes, ending 2, code 7]);
6. a session ticket resumes a later connection, by address and by the name
   "localhost", both sides report the peer's address, and a ticket for another
   name or bytes that are not a session are refused (loopback/resume.nra);
7. images without tasks deliver every byte written through close and the
   run's end, and a client that writes and then computes, with or without a
   parked task, acknowledges what the server sends it, because its connection
   is serviced between slices of the computation;
8. the started operations of Std.Net.Quic.QuicPending (loopback/started.nra):
   1,000 chunks through started writes and a select over a started read and a
   channel arrive with the same byte count and checksum; a blocking and a
   second started read beside a pending started one fail with quic.busy; a
   cancelled started read gives Cancelled; every started operation is a
   `started` request in the trace, and the replay reproduces the run;
9. a started 64 KiB read's answer is held outside the heap until it is taken
   (loopback/held.nra): the run that takes it reports a peak of the heap with the
   answer in it and the run that never does reports the answer's cells, and with --max-held-answer-cells
   below the answer the taking run traps HeapLimit at its wait while the
   other ends normally;
10. checks 8 and 9 hold in tiers 0, 1, 2, 2 with the JIT and NEURA_TIER3=off
   with the JIT (on Windows, which has no JIT, those two run tier 2 with the
   JIT automatic), each recorded and replayed in the same setting, and check 8
   under the shadow oracle (NEURA_TIER_CHECK=2);
11. peer verification refuses (loopback/peer-verification.nra): a client
   that trusts another CA or expects another server name gets
   PermissionDenied and the server accepts nothing; a server that requires a
   client certificate accepts no connection from a client without one (whose
   own handshake may complete first: its next operation then fails with
   quic.connection_closed naming TLS alert 116, certificate_required, never
   quic.busy) and no stream from it reaches the server, while a client with a
   certificate from that CA is served.
"""

import argparse
import os
import pathlib
import re
import subprocess
import tempfile
import threading


def run(command, expect=0):
    result = subprocess.run(command, text=True, capture_output=True, timeout=120)
    assert result.returncode == expect, (command, result.returncode, result.stdout, result.stderr)
    return result.stdout


def requests_and_deliveries(trace):
    lines = trace.read_text().splitlines()
    requests = [line for line in lines if line.startswith("request ")]
    delivered = {}
    for line in lines:
        if line.startswith("deliver "):
            parts = line.split()
            delivered[int(parts[2])] = int(parts[1])
    return requests, delivered


def check_parked_together(trace):
    """The coordinator's third accept_stream and the two readers' reads were
    all pending at once: each was issued before any of them was delivered.
    Returns their delivery ticks (equal when the datagrams arrived together;
    host-quic-provider checks one driver pass deterministically)."""
    requests, delivered = requests_and_deliveries(trace)
    accepts = [i for i, line in enumerate(requests) if "neura.net.quic.accept_stream" in line]
    assert len(accepts) == 3, accepts
    third = accepts[2]
    reads = [i for i in range(third + 1, len(requests)) if "neura.net.quic.stream_read" in requests[i]][:2]
    group = [third] + reads
    tasks = {re.search(r" task (\d+) ", requests[i]).group(1) for i in group}
    assert len(tasks) == 3, ("three different tasks", [requests[i] for i in group])
    issued = [int(re.search(r" tick (\d+)", requests[i]).group(1)) for i in group]
    ticks = [delivered[i] for i in group]
    assert max(issued) < min(ticks), ("all three pending before any delivery", issued, ticks)
    return ticks


def check_generations(trace):
    requests, _ = requests_and_deliveries(trace)
    connects = [i for i, line in enumerate(requests) if "neura.net.quic.connect" in line]
    assert len(connects) == 2, connects
    lines = trace.read_text().splitlines()
    ids = []
    for index in connects:
        at = lines.index(requests[index])
        ids.append(int(re.match(r"ok \[(\d+),", lines[at + 1]).group(1)))
    first, second = ids
    slot = (1 << 24) - 1
    assert first & slot == second & slot and first != second, ("same slot, new generation", ids)
    stale = [line for line in requests if "neura.net.quic.stream_write" in line and f"[{first}, 0, \"stale\"" in line]
    assert len(stale) == 1, "the stale handle was used after the slot was reused"


def check_close_payload(trace):
    lines = trace.read_text().splitlines()
    closes = [i for i, line in enumerate(lines) if line.startswith("request neura.net.quic.close") and ", 7, " in line]
    assert len(closes) == 1, closes
    reads = [i for i, line in enumerate(lines) if line.startswith("request neura.net.quic.stream_read") and i > closes[0]]
    answers = [lines[i + 1] for i in reads]
    assert any(re.fullmatch(r"ok \[0, 2, 7\]", answer) for answer in answers), answers


def no_tasks(neura, root, cert, key, mode, size):
    """Images without tasks: a client that writes and then closes, or that just
    ends, relies on close and on the run's end flushing what OpenSSL accepted."""
    images = {}
    here = pathlib.Path(__file__).parent / "loopback"
    for name in ("no-task-server", "no-task-client"):
        images[name] = root / f"{name}.nvr"
        if not images[name].exists():
            run([str(neura), "build", str(here / f"{name}.nra"), "-o", str(images[name])])
    server = subprocess.Popen([str(neura), "run", "--allow-net", "--allow-fs", str(images["no-task-server"]), "--",
                               str(cert), str(key), str(size)], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True)
    try:
        line = server.stdout.readline()
        port = re.fullmatch(r"PORT (\d+)\n", line)
        assert port, line
        client = run([str(neura), "run", "--allow-net", "--allow-fs", str(images["no-task-client"]), "--",
                      port.group(1), str(cert), str(size), mode])
        out, err = server.communicate(timeout=60)
    finally:
        if server.poll() is None:
            server.kill()
    assert server.returncode == 0, (server.returncode, out, err)
    return client, out


def computing_client(neura, root, cert, key, client_name, mode, size):
    """A client that writes and then computes until it is killed. The server
    reads what it wrote, writes back and finishes its stream, which completes
    acknowledged only when the client's stack has processed the datagrams and
    sent its acknowledgments: only the driver's background work between slices
    of the computation does that. The client must still be computing then.
    (Data the client writes is no test: the write call itself sends it on a
    loopback path, 3,000,000 bytes included.)"""
    here = pathlib.Path(__file__).parent / "loopback"
    images = {}
    for name in ("no-task-server", client_name):
        images[name] = root / f"{name}.nvr"
        if not images[name].exists():
            run([str(neura), "build", str(here / f"{name}.nra"), "-o", str(images[name])])
    server = subprocess.Popen([str(neura), "run", "--allow-net", "--allow-fs", str(images["no-task-server"]), "--",
                               str(cert), str(key), str(size), "ack"], stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
    client = None
    try:
        line = server.stdout.readline()
        port = re.fullmatch(r"PORT (\d+)\n", line)
        assert port, line
        client = subprocess.Popen([str(neura), "run", "--allow-net", "--allow-fs", str(images[client_name]), "--",
                                   port.group(1), str(cert), str(size)] + ([mode] if mode else []),
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        out, err = server.communicate(timeout=90)
        computing = client.poll() is None
    finally:
        if server.poll() is None:
            server.kill()
        if client is not None and client.poll() is None:
            client.kill()
    client_out, client_err = client.communicate(timeout=30)
    assert server.returncode == 0, (server.returncode, out, err)
    assert computing, ("the client stopped before the server had read everything", client_out, client_err)
    assert client_out == f"client wrote {size} bytes\nclient computing\n", (client_out, client_err)
    return out


def started_operations(neura, root, program):
    """Check 8: the started QUIC operations, live twice, recorded and replayed."""
    here = pathlib.Path(__file__).parent / "loopback"
    expected = (here / "started.expected").read_text()
    image = root / "started.nvr"
    run([str(neura), "build", str(here / "started.nra"), "-o", str(image)])
    for attempt in range(2):
        trace = root / f"started-{attempt}.trace"
        live = run([str(neura), "run", "--allow-net", "--allow-fs", "--record", str(trace), str(image)] + program)
        assert live == expected, (attempt, live)
    lines = (root / "started-0.trace").read_text().splitlines()
    assert lines[0] == "neura-trace 4", lines[0]
    started = [line for line in lines if line.startswith("request ") and line.endswith(" started")]
    for service in ("accept", "accept_stream", "stream_read", "stream_write"):
        count = sum(1 for line in started if line.startswith(f"request neura.net.quic.{service} "))
        assert count >= 1, (service, "no started request")
    writes = sum(1 for line in started if line.startswith("request neura.net.quic.stream_write "))
    assert writes == 1000, ("1,000 started writes", writes)
    replayed = run([str(neura), "run", "--deny-all", "--replay", str(root / "started-0.trace"), str(image)] + program)
    assert replayed == expected, replayed
    return len(started)


def held_answer(neura, root, program):
    """Check 9: a delivered 64 KiB answer costs no heap cells until it is taken."""
    here = pathlib.Path(__file__).parent / "loopback"
    image = root / "held.nvr"
    run([str(neura), "build", str(here / "held.nra"), "-o", str(image)])
    peaks = {}
    for mode in ("take", "leave"):
        result = subprocess.run([str(neura), "run", "--allow-net", "--allow-fs", "--stats", str(image)] + program
                                + [mode], text=True, capture_output=True, timeout=120)
        assert result.returncode == 0, (mode, result.returncode, result.stdout, result.stderr)
        taken = "took 65536 bytes\n" if mode == "take" else "left the answer\n"
        assert result.stdout == "client acknowledged: true\n" + taken + "ballast 20000\n", (mode, result.stdout)
        peaks[mode] = int(re.search(r"peak heap cells (\d+)", result.stderr).group(1))
    # The answer is 65,536 bytes in one list: 65,537 cells once taken. The
    # reported peak is the larger of the heap's and the held answers' (a run
    # needs a limit that holds both), so the run that leaves the answer
    # reports the answer's held cells, which count its bytes and the few
    # entries and fields that carry them (NVR.md, "Held answers"), and the
    # one that takes it reports the heap with the answer and the ballast.
    assert 65537 <= peaks["leave"] < 65537 + 64, peaks
    assert peaks["take"] >= 65537 + 20000, peaks
    # Held, the answer costs no heap cells: with a heap limit under the
    # answer and a held limit over it, the run that leaves it completes and
    # the one that takes it traps where it takes.
    kept = [str(neura), "run", "--allow-net", "--allow-fs", "--max-heap-cells", "40000", "--max-held-answer-cells",
            "70000", str(image)] + program
    left_in_small_heap = subprocess.run(kept + ["leave"], text=True, capture_output=True, timeout=120)
    assert left_in_small_heap.returncode == 0, (left_in_small_heap.stdout, left_in_small_heap.stderr)
    taken_in_small_heap = subprocess.run(kept + ["take"], text=True, capture_output=True, timeout=120)
    assert taken_in_small_heap.returncode == 137, (taken_in_small_heap.stdout, taken_in_small_heap.stderr)
    limited = subprocess.run([str(neura), "run", "--allow-net", "--allow-fs", "--max-held-answer-cells", "10000",
                              str(image)] + program + ["take"], text=True, capture_output=True, timeout=120)
    assert limited.returncode == 137, (limited.returncode, limited.stdout, limited.stderr)
    assert "held host answers exceed 10000 cells" in limited.stderr, limited.stderr
    assert limited.stdout == "client acknowledged: true\n", limited.stdout
    left = subprocess.run([str(neura), "run", "--allow-net", "--allow-fs", "--max-held-answer-cells", "10000",
                           str(image)] + program + ["leave"], text=True, capture_output=True, timeout=120)
    assert left.returncode == 0 and "left the answer" in left.stdout, (left.returncode, left.stdout, left.stderr)
    return peaks


# Every tier setting: each runs check 8's program and check 9's
# pair live, records, and replays with the same setting.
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


def run_env(command, environment, expect=0):
    result = subprocess.run(command, text=True, capture_output=True, timeout=180,
                            env={**os.environ, **environment})
    assert result.returncode == expect, (command, environment, result.returncode, result.stdout, result.stderr)
    return result


def tiers(neura, root, program):
    """Check 10: checks 8 and 9 in every tier setting, each recorded and
    replayed with the same setting, and check 8 once under the shadow oracle."""
    here = pathlib.Path(__file__).parent / "loopback"
    expected = (here / "started.expected").read_text()
    started, held = root / "started.nvr", root / "held.nvr"
    for label, options, environment in TIERS:
        trace = root / "tier-started.trace"
        live = run_env([str(neura), "run", "--allow-net", "--allow-fs", *options, "--record", str(trace),
                        str(started)] + program, environment)
        assert live.stdout == expected, (label, live.stdout)
        replayed = run_env([str(neura), "run", "--deny-all", *options, "--replay", str(trace), str(started)]
                           + program, environment)
        assert replayed.stdout == expected, (label, "replay", replayed.stdout)
        peaks = {}
        for mode in ("take", "leave"):
            trace = root / f"tier-held-{mode}.trace"
            live = run_env([str(neura), "run", "--allow-net", "--allow-fs", "--stats", *options, "--record",
                            str(trace), str(held)] + program + [mode], environment)
            peaks[mode] = int(re.search(r"peak heap cells (\d+)", live.stderr).group(1))
            replayed = run_env([str(neura), "run", "--deny-all", *options, "--replay", str(trace), str(held)]
                               + program + [mode], environment)
            assert replayed.stdout == live.stdout, (label, mode, live.stdout, replayed.stdout)
        assert 65537 <= peaks["leave"] < 65537 + 64 and peaks["take"] >= 65537 + 20000, (label, peaks)
        print(f"  {label}: started output and replay identical; held peaks {peaks['take']} taken, "
              f"{peaks['leave']} left", flush=True)
    shadow = run_env([str(neura), "run", "--allow-net", "--allow-fs", str(started)] + program,
                     {"NEURA_TIER_CHECK": "2"})
    assert shadow.stdout == expected, ("shadow", shadow.stdout, shadow.stderr)


def peer_verification(neura, openssl, root, cert, key):
    """Check 11: what a QUIC handshake refuses, with certificates made here."""
    def make(*arguments):
        run([str(openssl), *arguments])
    other_key, other = root / "other.key", root / "other.pem"
    ca_key, ca = root / "client-ca.key", root / "client-ca.pem"
    client_key, client_request, client = root / "client.key", root / "client.csr", root / "client.pem"
    extensions = root / "client.ext"
    curve = ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes"]
    make("req", "-x509", *curve, "-days", "2", "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost",
         "-keyout", str(other_key), "-out", str(other))
    make("req", "-x509", *curve, "-days", "2", "-subj", "/CN=client CA", "-addext", "basicConstraints=critical,CA:TRUE",
         "-addext", "keyUsage=critical,keyCertSign", "-keyout", str(ca_key), "-out", str(ca))
    make("req", *curve, "-subj", "/CN=client", "-keyout", str(client_key), "-out", str(client_request))
    extensions.write_text("extendedKeyUsage=clientAuth\nbasicConstraints=CA:FALSE\n")
    make("x509", "-req", "-in", str(client_request), "-CA", str(ca), "-CAkey", str(ca_key), "-days", "2",
         "-extfile", str(extensions), "-out", str(client))
    here = pathlib.Path(__file__).parent / "loopback"
    image = root / "peer-verification.nvr"
    run([str(neura), "build", str(here / "peer-verification.nra"), "-o", str(image)])
    out = run([str(neura), "run", "--allow-net", "--allow-fs", str(image), "--", str(cert), str(key), str(other),
               str(ca), str(client), str(client_key)])
    lines = out.splitlines()
    assert len(lines) == 10, out
    assert lines[0:2] == ["control, trusted and named: connected, reply 2 bytes", "  server: stream read 2 bytes"], out
    # Another CA, here one whose certificate also names localhost, and another name.
    assert lines[2:6] == ["untrusted CA: refused, PermissionDenied", "  server: no connection, TimedOut",
                          "wrong server name: refused, PermissionDenied", "  server: no connection, TimedOut"], out
    # TLS 1.3 lets the client finish before the server checks its (missing)
    # certificate, so the client may see its connection fail only afterwards:
    # its connect, or else its next operation, fails with the closed
    # connection and the server's alert certificate_required (116, transport
    # code 0x100 + 116), never quic.busy. The server never accepts it and
    # nothing is served.
    closed = ("quic.connection_closed: the connection closed with transport error 372 "
              "(TLS alert 116: certificate_required)")
    assert re.fullmatch(r"no client certificate: (refused, ConnectionReset|connected, (open|write|reply) <"
                        + re.escape(closed) + ">)", lines[6]), out
    assert lines[7] == "  server: no connection, TimedOut", out
    assert lines[8:10] == ["client certificate from the CA: connected, reply 2 bytes",
                           "  server: stream read 2 bytes"], out
    return lines[6]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", type=pathlib.Path, required=True)
    parser.add_argument("--openssl", type=pathlib.Path, required=True)
    parser.add_argument("--runs", type=int, default=3)
    args = parser.parse_args()
    assert re.match(r"OpenSSL 4\.1\.0\b", run([str(args.openssl), "version"])), "requires pinned OpenSSL 4.1.0"
    here = pathlib.Path(__file__).parent
    expected = (here / "loopback" / "p1-spike.expected").read_text()
    with tempfile.TemporaryDirectory(prefix="neura-quic-loopback-") as directory:
        root = pathlib.Path(directory)
        cert, key = root / "server.pem", root / "server.key"
        run([str(args.openssl), "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
             "-days", "2", "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost",
             "-keyout", str(key), "-out", str(cert)])
        image = root / "p1-spike.nvr"
        run([str(args.neura), "build", str(here / "loopback" / "p1-spike.nra"), "-o", str(image)])
        program = ["--", str(cert), str(key)]
        for attempt in range(args.runs):
            trace = root / f"live-{attempt}.trace"
            live = run([str(args.neura), "run", "--allow-net", "--allow-fs", "--record", str(trace), str(image)]
                       + program)
            assert live == expected, (attempt, live)
            ticks = check_parked_together(trace)
            check_generations(trace)
            check_close_payload(trace)
            print(f"  run {attempt}: accept_stream and two reads pending together, delivered at ticks {ticks}",
                  flush=True)
        print(f"PASS live runs ({args.runs}): output, three tasks parked at once, generation-checked IDs", flush=True)
        replayed = run([str(args.neura), "run", "--deny-all", "--replay", str(root / "live-0.trace"), str(image)]
                       + program)
        assert replayed == expected, replayed
        # The replay takes the recorded quantum and limits, whatever it is given.
        replayed = run([str(args.neura), "run", "--deny-all", "--replay", str(root / "live-0.trace"),
                        "--task-quantum", "3", str(image)] + program)
        assert replayed == expected, replayed
        print("PASS replay with every capability denied reproduces the run", flush=True)
        resume = root / "resume.nvr"
        run([str(args.neura), "build", str(here / "loopback" / "resume.nra"), "-o", str(resume)])
        resume_expected = (here / "loopback" / "resume.expected").read_text()
        resume_trace = root / "resume.trace"
        live = run([str(args.neura), "run", "--allow-net", "--allow-fs", "--record", str(resume_trace), str(resume)]
                   + program)
        assert live == resume_expected, live
        replayed = run([str(args.neura), "run", "--deny-all", "--replay", str(resume_trace), str(resume)] + program)
        assert replayed == resume_expected, replayed
        print("PASS session tickets resume, by address and by name, both sides report the peer, and the replay "
              "reproduces it", flush=True)
        refused = peer_verification(args.neura, args.openssl, root, cert, key)
        print(f"PASS peer verification: another CA and another name are refused, and a server requiring a client "
              f"certificate serves none without one ({refused!r}) but serves one from its CA", flush=True)
        size = 300000
        for mode, expected in (("close", "client closed"), ("exit", "client ends without closing")):
            client, server = no_tasks(args.neura, root, cert, key, mode, size)
            assert client == f"client wrote {size} bytes\n{expected}\n", client
            assert server == f"server read {size} bytes\n", server
        print("PASS without tasks, close and the run's end both deliver every byte written", flush=True)
        for client_name, mode, label in (("no-task-client", "compute", "without tasks"),
                                         ("task-compute-client", None, "with a task parked")):
            server = computing_client(args.neura, root, cert, key, client_name, mode, 16)
            assert server == "server read 16 bytes\nserver acknowledged true\n", (label, server)
        print("PASS a computing client's connection is serviced, without tasks and with a task parked", flush=True)
        count = started_operations(args.neura, root, program)
        print(f"PASS started QUIC operations: 1,000 chunks through a select lose nothing, quic.busy beside a "
              f"started read, a cancelled read, {count} started requests in the trace, and the replay", flush=True)
        peaks = held_answer(args.neura, root, program)
        print(f"PASS a held 64 KiB answer costs no heap cells until taken (peak {peaks['take']} taken, "
              f"{peaks['leave']} left), and over --max-held-answer-cells it traps only where it is taken", flush=True)
        tiers(args.neura, root, program)
        print("PASS checks 8 and 9 in every tier setting with replay, and check 8 under the shadow oracle", flush=True)


if __name__ == "__main__":
    main()
