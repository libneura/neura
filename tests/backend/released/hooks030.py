#!/usr/bin/env python3
"""A 0.3.0-format image that uses class hooks still runs (docs/runtime/NVR.md, Class hooks).

Class hooks were removed from the language in 0.3.1, but the runtime keeps
executing the images 0.3.0 wrote, which are NVR 1.9 at most. hooks030.nvr is in
that format: it declares NVR 1.9 (checked below) and uses nothing newer, with
the hook operations 33 and 34 and every extended reference state form (a read
with a typed fallback, a whole-destination write to a field, a global and an
aggregate component, a cast that checks a nil's policy). It was built from
hooks030.source by the 0.3.1 pre-release compiler at commit 81ed2a2a3, the last
that compiled class hooks, not by 0.3.0 itself: no v0.3.0 binary was at hand. The program runs a
getter and setters, stores a policy-carrying nil in a field, packs a hooked
reference into a five-word `any`, and ends in a trap raised inside a setter.

Each execution mode gives the output, status and trap message the program had
when it was built; `inspect-image`, `disassemble`/`assemble` and `decompile`
read the image.

Usage: hooks030.py <neura> <source-dir>
"""

import json
import os
import pathlib
import subprocess
import sys
import tempfile

NEURA = str(pathlib.Path(sys.argv[1]).resolve())
HERE = pathlib.Path(sys.argv[2]).resolve() / "tests" / "backend" / "released"
IMAGE = HERE / "hooks030.nvr"

NATIVE_JIT = os.name != "nt"
SHADOW_ARGS = ["--jit=on"] if NATIVE_JIT else ["--jit=off"]
SHADOW_ENV = {"NEURA_TIER_EAGER": "1", "NEURA_TIER_CHECK": "2"}
if not NATIVE_JIT:
    SHADOW_ENV["NEURA_TIER3"] = "interp"

MODES = [
    ("default", [], {}),
    ("tier 0", ["--tier=0"], {}),
    ("tier 1", ["--tier=1"], {}),
    ("tier 2", ["--tier=2"], {}),
    ("jit off", ["--jit=off"], {}),
    *([("jit on", ["--jit=on"], {})] if NATIVE_JIT else []),
    ("tier 3 interp", [], {"NEURA_TIER3": "interp", "NEURA_TIER_EAGER": "1"}),
    ("eager check 2", SHADOW_ARGS, SHADOW_ENV),
]

# What the pre-release compiler's own runtime printed for this image.
OUTPUT = ("local ss\nfield sgsS\nnil-field gn\nglobal gsS\ncomponent gsgsSg\ncast GgGg\nany ggsg\n"
          "closing \n")
TRAP = "trap: explicit program failure (trap reason 3): no Session is stored once sessions are closed"

failures = []


def run(args, env=None):
    environment = dict(os.environ, NEURA_GPU="off")
    environment.update(env or {})
    return subprocess.run([NEURA, *args], capture_output=True, encoding="utf-8", env=environment, timeout=120)


def check(condition, message):
    if not condition:
        failures.append(message)


def main():
    header = IMAGE.read_bytes()[:8]
    check(header[:4] == b"NEUR" and header[4:8] == bytes([1, 0, 9, 0]), "the fixture is an NVR 1.9 image")

    for name, args, env in MODES:
        result = run(["run", *args, str(IMAGE)], env)
        check(result.returncode == 134, f"{name}: status {result.returncode}: {result.stderr}")
        check(result.stdout.replace("\r\n", "\n") == OUTPUT, f"{name}: output {result.stdout!r}")
        check(TRAP in result.stderr, f"{name}: trap {result.stderr!r}")

    inspected = run(["inspect-image", "--json", str(IMAGE)])
    check(inspected.returncode == 0, f"inspect-image: {inspected.stderr}")
    if inspected.returncode == 0:
        check(json.loads(inspected.stdout).get("minorVersion") == 9, "inspect-image reports NVR 1.9")

    with tempfile.TemporaryDirectory() as directory:
        listing = pathlib.Path(directory) / "hooks030.nvra"
        rebuilt = pathlib.Path(directory) / "hooks030.nvr"
        result = run(["disassemble", str(IMAGE), "-o", str(listing)])
        check(result.returncode == 0, f"disassemble: {result.stderr}")
        if result.returncode == 0:
            text = listing.read_text(encoding="utf-8")
            check("state hook-enter" in text and "state hook-leave" in text, "the listing names the hook operations")
            result = run(["assemble", str(listing), "-o", str(rebuilt)])
            check(result.returncode == 0, f"assemble: {result.stderr}")
            if result.returncode == 0:
                check(rebuilt.read_bytes() == IMAGE.read_bytes(), "assembling the listing gives the same image")

        decompiled = pathlib.Path(directory) / "hooks030.txt"
        result = run(["decompile", str(IMAGE), "-o", str(decompiled)])
        check(result.returncode == 0, f"decompile: {result.stderr}")
        if result.returncode == 0:
            text = decompiled.read_text(encoding="utf-8")
            check("image NVR 1.9" in text, "the decompiler names the version")
            check('hook_enter(set, ' in text and '"Session")' in text, "the decompiler shows a setter's event")
            check('hook_enter(get, ' in text, "the decompiler shows a getter's event")

    if failures:
        print("\n".join(failures))
        return 1
    print(f"the released image ran in {len(MODES)} modes and every tool read it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
