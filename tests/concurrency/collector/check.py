#!/usr/bin/env python3
"""The concurrent collector's helper beside tasks.

Each program keeps enough linked data alive, and drops enough of it, for the
collector to hand its helper traces while tasks run: parked tasks, messages in
channels, cancelled tasks, finished tasks and selects that hold a value, and a
run that a trap ends. Every run with --gc=concurrent must give what
--gc=serial gives, statistics included. The number of traces the helper got has
a lower bound of its own, so the test fails when a change leaves it without
work. Only a trace that the collector adopts can do harm, so every case needs
one of those too. A trace is adopted when it is ready before the next
collection, and on a busy machine the helper may not get a processor by then.
The programs therefore sleep several times between two collections. A window
between collections is half the live cells, at least NEURA_GC_WINDOW.

A green run is no leave to remove a root. The collector also visits the value of
a select's send arm and the channel a task waits on. In these programs the
frames of that task or of the root task hold the same handles, so losing one of
those roots alone goes unnoticed here. Reference elements stored by Tier 3 code
set a record of their own that these programs do not reach either:
jit.tier_3_inline_gc_barriers covers its native form and backend-concurrent-gc
that and the interpreted one.
"""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
STARTED = re.compile(rb"^tier: concurrent GC: started (\d+), adopted (\d+),", re.MULTILINE)
# A trace that is not ready in time makes the collector pause before the next
# one, so the number depends on the machine. Two show that it went on after the
# first; an idle machine gives more in every case.
LEAST = 2
# Runs a case gets to adopt a trace. Each must give what the serial run gave.
ATTEMPTS = 3
# name: status, output, required diagnostic.
PROGRAMS = {
    "parked": (0, b"chains 1883080, closed true\n", b""),
    "channels": (0, b"sent 3000, kept 4692000\n", b""),
    "cancelled": (0, b"chains 16434528, closed true\n", b""),
    "sender": (0, b"total 3820\n", b""),
    "results": (0, b"kept 942240\n", b""),
    "trapped": (136, b"before\n", b"trap: source arithmetic failure"),
}
# The interpreter alone, the tiers as usual and from the first entry, and small
# task quanta, which put many task switches between a trace and its use.
MODES = {
    "tier0": (["--tier=0"], {}),
    "default": ([], {}),
    "eager": ([], {"NEURA_TIER_EAGER": "1"}),
    "quantum 7": (["--task-quantum", "7"], {}),
}


def require(ok, detail):
    if not ok:
        raise RuntimeError(detail)


def sole_holder(neura, image, env):
    """Make the parked send of sender.nra the only holder of its message."""
    text = image.with_suffix(".nvra")
    subprocess.run([neura, "disassemble", image, "-o", text], env=env, check=True, timeout=60)
    source = text.read_text()
    # The library's send: overwrite the parameter that it sends.
    send = re.compile(r"(exit scheduler channel-send target 0 arguments \[ slot:\d+:\d+ slot:(\d+):(\d+) \]"
                      r" result \d+ resume \d+ assign \[) \]")
    found = send.findall(source)
    require(len(found) == 1, found)
    kind, slot = found[0][1:]
    # The only constant of a class type is nil.
    nil = re.search(rf"constant:{kind}:\d+", source)
    require(nil, "no nil constant")
    before = source[:send.search(source).start()]
    function = re.findall(r"^function (\d+) ", before, re.MULTILINE)[-1]
    source = send.sub(rf"\g<1> {slot} = {nil.group()} ]", source)
    # Its caller: overwrite the slot that it passed.
    call = re.compile(rf"(exit call poll target {function} arguments \[ \S+ slot:{kind}:(\d+) \]"
                      r" result \d+ resume \d+ assign \[) \]")
    source, count = call.subn(rf"\g<1> \g<2> = {nil.group()} ]", source)
    require(count == 1, count)
    text.write_text(source)
    subprocess.run([neura, "assemble", text, "-o", image], env=env, check=True, timeout=60)


def outcome(result):
    # Everything but the collector's and the tiers' own statistics.
    return result.returncode, result.stdout, [
        line for line in result.stderr.splitlines() if not line.startswith((b"tier:", b"gpu:"))]


def main(neura):
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("NEURA_TIER", "NEURA_JIT", "NEURA_EXPERIMENT_", "NEURA_VERIFY_"))}
    # A small window gives runs of this size many collections.
    env.update(NEURA_GPU="off", NEURA_GC_WINDOW="256")
    with tempfile.TemporaryDirectory() as tmp:
        for name, (status, output, diagnostic) in PROGRAMS.items():
            image = Path(tmp) / (name + ".nvr")
            subprocess.run([neura, "build", HERE / (name + ".nra"), "-o", image], env=env, check=True, timeout=60)
            if name == "sender":
                sole_holder(neura, image, env)
            for mode, (options, extra) in MODES.items():
                def run(collector):
                    command = [neura, "run", "--allow-clock", "--gc=" + collector, "--scheduler=reference",
                               "--stats", "--tier-stats", *options, image]
                    return subprocess.run(command, env=dict(env, **extra), capture_output=True, timeout=60)

                # Side by side: both sleep most of the time.
                with ThreadPoolExecutor() as pool:
                    serial, concurrent = pool.map(run, ("serial", "concurrent"))
                require(serial.returncode == status and serial.stdout == output and diagnostic in serial.stderr,
                        (name, mode, serial))
                require(not STARTED.search(serial.stderr), (name, mode, serial))
                for attempt in range(ATTEMPTS):
                    if attempt:
                        concurrent = run("concurrent")
                    require(outcome(concurrent) == outcome(serial), (name, mode, serial, concurrent))
                    started = STARTED.search(concurrent.stderr)
                    require(started and int(started[1]) >= LEAST, (name, mode, "too few traces", concurrent))
                    if int(started[2]):
                        break
                require(int(started[2]) > 0, (name, mode, "no trace was adopted", concurrent))
                print(f"{name}, {mode}: {int(started[1])} traces, {int(started[2])} adopted")


if __name__ == "__main__":
    main(*sys.argv[1:])
