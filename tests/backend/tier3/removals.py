"""Removals from lists under every collector mode: native code leaves what Tier 0 leaves."""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
NEURA = Path(sys.argv[1]).resolve()
ENV = {k: v for k, v in os.environ.items() if not k.startswith("NEURA_")}
# A small window, so that collections run between a removal and the append
# that gives the element to another list.
ENV.update(NEURA_GPU="off", LC_ALL="C.UTF-8", NEURA_GC_WINDOW="256")
TIMEOUT = 90 * int(os.getenv("NEURA_TEST_TIMEOUT_SCALE", "1"))
# The cases and their rounds. Only `moved` keeps many objects.
ROUNDS = {"moved": 9000, "stacks": 1500, "places": 1500, "bits": 1500}

MODES = {
    "default": ([], {}),
    "serial": (["--gc=serial"], {}),
    "concurrent": (["--gc=concurrent"], {}),
    "journal": ([], {"NEURA_EXPERIMENT_GC_JOURNAL": "4096"}),
    "short journal": ([], {"NEURA_EXPERIMENT_GC_JOURNAL": "2"}),
    "checked minor collections": (["--gc=serial"], {"NEURA_GC_VERIFY_MINOR": "1"}),
}
NATIVE = {
    "first run": {},
    "at once": {"NEURA_TIER3_AFTER": "1"},
    "checked": {"NEURA_TIER3_AFTER": "1", "NEURA_TIER3_VERIFY": "1"},
    "checked code": {"NEURA_TIER3_AFTER": "1", "NEURA_TIER3_VERIFY": "code"},
    "interpreted": {"NEURA_TIER3_AFTER": "1", "NEURA_TIER3": "interp"},
}


def run(image, kind, tier, options, env):
    command = [NEURA, "run", "--runtime=off", "--stats", "--tier-stats", f"--tier={tier}", *options,
               image, "--", kind, str(ROUNDS[kind])]
    result = subprocess.run(command, env={**ENV, **env}, capture_output=True, timeout=TIMEOUT)
    if result.returncode or b"stats: steps" not in result.stderr:
        raise RuntimeError((command, env, result))
    return result


def outcome(result):
    # The steps and the peak, and what the journal or the minor collections counted.
    lines = [line for line in result.stderr.splitlines()
             if line.startswith((b"stats:", b"neura:", b"tier: gc-journal"))]
    return result.stdout, lines


def helpers(result):
    return int(re.search(rb"helpers (\d+)", result.stderr)[1])


with tempfile.TemporaryDirectory() as directory:
    image = Path(directory) / "remove-elements.nvr"
    subprocess.run([NEURA, "build", HERE / "remove-elements.nra", "-o", image], check=True, env=ENV, timeout=TIMEOUT)
    for kind in ROUNDS:
        plain = run(image, kind, 0, [], {})
        for mode, (options, env) in MODES.items():
            expected = run(image, kind, 0, options, env)
            if expected.stdout != plain.stdout:
                raise AssertionError((kind, mode, "the collector changes the result", plain, expected))
            for name, settings in NATIVE.items():
                observed = run(image, kind, 2, options, {**env, **settings})
                if outcome(observed) != outcome(expected):
                    raise AssertionError((kind, mode, name, outcome(expected), outcome(observed)))
                # A build with AddressSanitizer leaves every change of a list's
                # length to the runtime, and every allocation.
                native = (re.search(rb"steps in native code [1-9]", observed.stderr) and
                          re.search(rb"allocations fast [1-9]", observed.stderr))
                if kind != "moved" or not native or not settings:
                    continue
                # Each round removes one reference. The journal has to see it,
                # so its removals are the runtime's; the others are not.
                if (helpers(observed) >= ROUNDS[kind]) != ("journal" in mode):
                    raise AssertionError((mode, name, "removals through the runtime", helpers(observed)))
        if kind == "moved":
            checked = run(image, kind, 0, *MODES["checked minor collections"])
            if not re.search(rb"minor collections [1-9]", checked.stderr):
                raise AssertionError(("no minor collection was checked", checked.stderr))
