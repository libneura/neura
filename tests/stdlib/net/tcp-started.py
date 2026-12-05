#!/usr/bin/env python3
"""Started TCP writes over loopback (Std.Net.TcpPending), in every tier setting.

loopback/cancel-write.nra cancels a started 4 MiB write to a peer that never
reads, and its wait() must return reporting the bytes sent; then a started
4 MiB write to a peer that reads completes. Each started write is one host
request (neura.net.write version 3). loopback/started-write.nra checks that
such a request runs to its end: a select arm on it loses to a 300 ms timer
while the socket has not taken every byte, the write goes on while the task
waits on something else and while it computes without parking, a close
settles it with Closed, and after a cancelled partial write the peer holds
that prefix followed by the next write. On Windows, which has no JIT, the two
JIT settings run tier 2 with the JIT automatic. Each tier setting runs every program live with --record and replays
the trace with every capability denied in the same setting; output and
status must be the same everywhere.
"""

import argparse
import os
import pathlib
import subprocess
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
}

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
                        if line.startswith("request neura.net.write 3 ") and line.endswith(" started"))
            assert writes == whole == 2, (label, "each started write is one version 3 request", writes, whole)
            for mode, expected in MODES.items():
                trace = root / f"started-write-{mode}.trace"
                live = run([str(args.neura), "run", "--allow-net", *options, "--record", str(trace), str(modes), "--",
                            mode], environment)
                assert live == expected, (label, mode, live)
                replayed = run([str(args.neura), "run", "--deny-all", *options, "--replay", str(trace), str(modes),
                                "--", mode], environment)
                assert replayed == expected, (label, mode, "replay", replayed)
            print(f"  {label}: cancel-write and the six started-write modes, output and replay identical",
                  flush=True)
        print("PASS a started write is one request to its end: cancel, completion, select, progress, close and "
              "the stream after a cancel, in every tier with replay", flush=True)


if __name__ == "__main__":
    main()
