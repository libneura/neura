#!/usr/bin/env python3
"""Started TCP writes and write timeouts over loopback (Std.Net.TcpPending, TcpStream), in every tier setting.

loopback/cancel-write.nra cancels a started 4 MiB write to a peer that never
reads, and its wait() must return reporting the bytes sent; then a started
4 MiB write to a peer that reads completes. Each started write is one host
request (neura.net.write version 4). loopback/started-write.nra checks that
such a request runs to its end: a select arm on it loses to a 300 ms timer
while the socket has not taken every byte, the write goes on while the task
waits on something else and while it computes without parking, a close
settles it with Closed, and after a cancelled partial write the peer holds
that prefix followed by the next write; its timeout modes check the write
timeout (a started and an overlapping blocking write ended TimedOut after N
bytes, the stream's later writes failing at once with that error, a read
still working) and a cancel before the timeout, and its unsettled and
timeout-abandon modes that a stream refuses every other write, sending
nothing, until a started write has been waited for (timeout-abandon with a
peer that has read what the timed-out write left, so the socket has room,
and a refusal that names the abandon, after which shutdown_write works); its
dropped and shutdown-unsettled modes that shutdown_write is refused like a
write while a started write has not been waited for; its reset modes that a
write the peer's reset ended after N bytes reports N and ends the writing
side; and its first-part mode the first-send rule and the part bound of the
overlapping form with a 1 ns write timeout. loopback/write-timeout.nra is
the blocking write with a timeout in a program with a native binding, and
loopback/write-first-part.nra the first-send rule and the part bound of the
blocking form; both must stay images without tasks (their traces are
version 1). They are the only runs that reach the Windows copies of the
blocking and overlapping handlers, since backend-host is not built there.

For every timeout the program prints N, the bytes the socket took. Every
platform must show 0 <= N <= length and the same N in the replay; on Linux the
test also asserts 0 < N < length, labelled as a Linux-only check, since how
much a socket takes from a peer that never reads is the platform's choice
(Windows prints its N). With a 1 ns timeout every platform must show N at
most one part, 262144; on Linux N is above 0 and the same in both forms. A
reset after N bytes must show 0 < N < length and a kind other than TimedOut,
Cancelled and Other everywhere, and ConnectionReset on Linux. On Windows, which has no JIT, the two
JIT settings run tier 2 with the JIT automatic. Each tier setting runs every program live with --record and replays
the trace with every capability denied in the same setting; output and
status must be the same everywhere.
"""

import argparse
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

EXPECTED = ("cancelled write: Cancelled, reports the bytes sent\n"
            "full write: Ok\n"
            "peer received 4194304 of 4194304 bytes\n")

MODES = {
    "select": "timer arm first\nwrite: Cancelled, reports the bytes sent\n",
    "slow": "timer arm first\nwrite: Ok\npeer received 4194304 bytes\n",
    "progress": "peer received 4194304 bytes before wait()\nwrite: Ok\n",
    "compute": "peer received 4194304 bytes while the task computed\nwrite: Ok\n",
    "close": "write after the close: Closed\n",
    "continue": ("write: Cancelled, reports the bytes sent\ntail: Ok\n"
                 "peer holds a prefix of the data, then TAIL: true\n"),
    "timeout-cancel": "write: Cancelled, reports the bytes sent\n",
    "unsettled": ("blocking write before the wait: Other, refused: true\n"
                  "started write before the wait: Other, refused: true\n"
                  "write: Cancelled, reports the bytes sent\ntail: Ok\n"
                  "peer holds a prefix of the data, then TAIL: true\n"),
    "timeout-abandon": ("blocking write after it: Other, abandoned: true\n"
                        "started write after it: Other, abandoned: true\nshutdown_write after it: Ok\n"
                        "read: hello\nclose: Ok\n"
                        "the peer received nothing after what the timed-out write left: true\n"),
    "dropped": "blocking write after it: Other, refused: true\nshutdown_write after it: Other, refused: true\n",
    "shutdown-unsettled": ("shutdown_write before the wait: Other, refused: true\n"
                           "write: Cancelled, reports the bytes sent\ntail: Ok\nshutdown_write after the wait: Ok\n"
                           "peer holds a prefix of the data, then TAIL: true\n"),
}

# The modes whose first line reports a timeout after N bytes: N varies, so they are matched against a pattern.
AFTER_TIMEOUT = ("blocking write after it: TimedOut, the same error: true\n"
                 "started write after it: TimedOut, the same error: true\nread: hello\nclose: Ok\n")
TIMEOUT_MODES = {
    "timeout": (r"write: TimedOut after (\d+) bytes of (\d+)\n", AFTER_TIMEOUT),
    "timeout-blocking": (r"write: TimedOut after (\d+) bytes of (\d+)\n", AFTER_TIMEOUT),
}
# A write the peer's reset ended after N bytes: its kind, N and the length, then the stream after it.
RESET = (r"write: (\w+) after (\d+) bytes of (\d+)\n",
         "blocking write after it: the same error: true\nstarted write after it: the same error: true\nclose: Ok\n")
RESET_MODES = ("reset", "reset-started")
# The first part with a 1 ns write timeout: the overlapping form (started-write.nra, a task image) and the blocking
# form (write-first-part.nra, an image without tasks).
FIRST_PART = (r"four bytes with a 1 ns write timeout: Ok\nfour bytes started with a 1 ns write timeout: Ok\n"
              r"write: TimedOut after (\d+) bytes of 4194304\nstarted write: TimedOut after (\d+) bytes of 4194304\n$")
FIRST_PART_BLOCKING = r"four bytes with a 1 ns write timeout: Ok\nwrite: TimedOut after (\d+) bytes of 4194304\n$"
PART = 262144
NATIVE_TIMEOUT = (r"native abs\(-12\): Int32\(12\)\nwrite timeout: 200 ms\n"
                  r"write: TimedOut after (\d+) bytes of (\d+)\n",
                  "second write: the same error: true\nread: hello\nclose: Ok\n")
LINUX = sys.platform.startswith("linux")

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


# One command's limit, scaled as CTest scales the entry's own (NEURA_TEST_TIMEOUT_SCALE, CMakeLists.txt).
LIMIT = 300 * int(os.environ.get("NEURA_TEST_TIMEOUT_SCALE", "1"))


def run(command, environment=None):
    # Each run prints its time, and a run that times out prints what it had written, so that a slow runner can be
    # told from a run that waits for ever, and the step it waited in from its output.
    started = time.monotonic()
    try:
        result = subprocess.run(command, text=True, capture_output=True, timeout=LIMIT,
                                env={**os.environ, **(environment or {})})
    except subprocess.TimeoutExpired as timeout:
        raise AssertionError((f"timed out after {LIMIT} s", command[1:], timeout.stdout, timeout.stderr)) from None
    print(f"    {time.monotonic() - started:.1f} s: {' '.join(command[1:2] + command[-2:])}", flush=True)
    assert result.returncode == 0, (command, result.returncode, result.stdout, result.stderr)
    return result.stdout


def timed_out(label, what, live, replayed, pattern):
    """Checks a timeout's output: the pattern's head with N and the length, then its fixed tail; the bounds every
    platform guarantees, and on Linux that the socket took a part; and that the replay printed the same."""
    head, tail = pattern
    match = re.match(head, live)
    assert match and live[match.end():] == tail, (label, what, live)
    count, length = int(match.group(1)), int(match.group(2))
    assert 0 <= count <= length, (label, what, "0 <= N <= length", count, length)
    if LINUX:
        assert 0 < count < length, (label, what, "Linux only: 0 < N < length", count, length)
    assert replayed == live, (label, what, "replay", replayed)
    return count


def reset_after(label, mode, live, replayed):
    """Checks a reset mode's output: a kind other than TimedOut, Cancelled and Other (ConnectionReset on Linux),
    0 < N < length, the fixed tail, and the same output in the replay."""
    head, tail = RESET
    match = re.match(head, live)
    assert match and live[match.end():] == tail, (label, mode, live)
    kind, count, length = match.group(1), int(match.group(2)), int(match.group(3))
    assert kind not in ("TimedOut", "Cancelled", "Other"), (label, mode, "the reset's kind", kind)
    if LINUX:
        assert kind == "ConnectionReset", (label, mode, "Linux only: ConnectionReset", kind)
    assert 0 < count < length, (label, mode, "0 < N < length", count, length)
    assert replayed == live, (label, mode, "replay", replayed)
    return f"{kind} N={count}"


def first_parts(label, pattern, live, replayed, what):
    """The N of each write that a 1 ns timeout ended, checked: at most one part everywhere, above 0 on Linux, and
    the same in the replay."""
    match = re.match(pattern, live)
    assert match, (label, what, live)
    counts = [int(group) for group in match.groups()]
    for count in counts:
        assert 0 <= count <= PART, (label, what, "0 <= N <= 262144", counts)
        if LINUX:
            assert count > 0, (label, what, "Linux only: N > 0", counts)
    assert replayed == live, (label, what, "replay", replayed)
    return counts


def refuses_unexplained_cancel(neura, image, trace, mode):
    """Edits the timed-out write's answer [N, 12] in `trace` to [N, 15], a cancel the run never sent: the replay
    must refuse it, in an image with tasks and in one without."""
    text = trace.read_text()
    edited, count = re.subn(r"^(ok \[\d+), 12\]$", r"\1, 15]", text, flags=re.MULTILINE)
    assert count == 1, (trace.name, "one timed-out write answer", count)
    forged = trace.with_name(trace.stem + "-forged.trace")
    forged.write_text(edited)
    result = subprocess.run([neura, "run", "--deny-all", "--replay", str(forged), str(image), *mode], text=True,
                            capture_output=True, timeout=LIMIT)
    assert result.returncode != 0 and "(neura.net.write) is answered with code 15 (Cancelled)" in result.stderr \
        and "but the run never cancelled it" in result.stderr, (trace.name, result.returncode, result.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", type=pathlib.Path, required=True)
    args = parser.parse_args()
    here = pathlib.Path(__file__).parent
    with tempfile.TemporaryDirectory(prefix="neura-tcp-started-") as directory:
        root = pathlib.Path(directory)
        image = root / "cancel-write.nvr"
        run([str(args.neura), "build", str(here / "loopback" / "cancel-write.nra"), "-o", str(image)])
        modes = root / "started-write.nvr"
        run([str(args.neura), "build", str(here / "loopback" / "started-write.nra"), "-o", str(modes)])
        native = root / "write-timeout.nvr"
        run([str(args.neura), "build", str(here / "loopback" / "write-timeout.nra"), "-o", str(native)])
        first = root / "write-first-part.nvr"
        run([str(args.neura), "build", str(here / "loopback" / "write-first-part.nra"), "-o", str(first)])
        for label, options, environment in TIERS:
            trace = root / "cancel-write.trace"
            live = run([str(args.neura), "run", "--allow-net", *options, "--record", str(trace), str(image)],
                       environment)
            assert live == EXPECTED, (label, live)
            replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(image)],
                           environment)
            assert replayed == EXPECTED, (label, "replay", replayed)
            writes = sum(1 for line in trace.read_text().splitlines()
                         if line.startswith("request neura.net.write ") and line.endswith(" started"))
            whole = sum(1 for line in trace.read_text().splitlines()
                        if line.startswith("request neura.net.write 4 ") and line.endswith(" started"))
            assert writes == whole == 2, (label, "each started write is one version 4 request", writes, whole)
            for mode, expected in MODES.items():
                trace = root / f"started-write-{mode}.trace"
                live = run([str(args.neura), "run", "--allow-net", *options, "--record", str(trace), str(modes), "--",
                            mode], environment)
                assert live == expected, (label, mode, live)
                replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(modes),
                                "--", mode], environment)
                assert replayed == expected, (label, mode, "replay", replayed)
            counts = []
            for mode, pattern in TIMEOUT_MODES.items():
                trace = root / f"started-write-{mode}.trace"
                live = run([str(args.neura), "run", "--allow-net", *options, "--record", str(trace), str(modes), "--",
                            mode], environment)
                replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(modes),
                                "--", mode], environment)
                counts.append(f"{mode} N={timed_out(label, mode, live, replayed, pattern)}")
            for mode in RESET_MODES:
                trace = root / f"started-write-{mode}.trace"
                live = run([str(args.neura), "run", "--allow-net", *options, "--record", str(trace), str(modes), "--",
                            mode], environment)
                replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(modes),
                                "--", mode], environment)
                counts.append(f"{mode} {reset_after(label, mode, live, replayed)}")
            trace = root / "started-write-first-part.trace"
            live = run([str(args.neura), "run", "--allow-net", *options, "--record", str(trace), str(modes), "--",
                        "first-part"], environment)
            replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(modes), "--",
                            "first-part"], environment)
            overlapping = first_parts(label, FIRST_PART, live, replayed, "first-part")
            trace = root / "write-first-part.trace"
            live = run([str(args.neura), "run", "--allow-net", *options, "--record", str(trace), str(first)],
                       environment)
            replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(first)],
                           environment)
            blocking = first_parts(label, FIRST_PART_BLOCKING, live, replayed, "write-first-part")
            header = trace.read_text().split("\n", 1)[0]
            assert header == "neura-trace 1", (label, "write-first-part has no tasks", header)
            if LINUX:
                assert len(set(overlapping + blocking)) == 1, (label, "Linux only: the same first part in both forms",
                                                              overlapping, blocking)
            counts.append(f"1 ns first parts N={overlapping + blocking}")
            trace = root / "write-timeout.trace"
            live = run([str(args.neura), "run", "--allow-net", "--allow-native", *options, "--record", str(trace),
                        str(native)], environment)
            replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(native)],
                           environment)
            counts.append(f"native N={timed_out(label, 'write-timeout', live, replayed, NATIVE_TIMEOUT)}")
            header = trace.read_text().split("\n", 1)[0]
            assert header == "neura-trace 1", (label, "a program with a native binding has no tasks", header)
            print(f"  {label}: cancel-write, the {len(MODES)} started-write modes, the timeout, reset and first-part "
                  f"modes, write-timeout and write-first-part, output and replay identical ({', '.join(counts)})",
                  flush=True)
        # The last tier's traces: [N, 15] needs a cancel the run sent, like error 15.
        refuses_unexplained_cancel(str(args.neura), modes, root / "started-write-timeout.trace", ["--", "timeout"])
        refuses_unexplained_cancel(str(args.neura), native, root / "write-timeout.trace", [])
        print("PASS a forged [N, 15] write answer without a cancel is refused, with tasks and without", flush=True)
        print("PASS a started write is one request to its end: cancel, completion, select, progress, close, "
              "the stream after a cancel, an abandon and a reset, shutdown_write while unsettled, the write timeout "
              "(started, blocking, with a native binding) and its first part in both forms, in every tier with "
              "replay" + (", with 0 < N < length (Linux only)" if LINUX else ", with 0 <= N <= length"),
              flush=True)


if __name__ == "__main__":
    main()
