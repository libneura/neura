"""Compare the native shortcuts with the original image at Tier 0."""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
NEURA = Path(sys.argv[1]).resolve()
ENV = {k: v for k, v in os.environ.items() if not k.startswith("NEURA_")}
ENV.update(NEURA_GPU="off", LC_ALL="C.UTF-8")
TIMEOUT = 90 * int(os.getenv("NEURA_TEST_TIMEOUT_SCALE", "1"))


def run(image, args, tier, options=(), **env):
    command = [NEURA, "run", "--runtime=off", "--stats", f"--tier={tier}", *options, image, "--", *args]
    result = subprocess.run(command, env={**ENV, **env}, capture_output=True, timeout=TIMEOUT)
    if b"stats: steps" not in result.stderr or (result.returncode and b"trap:" not in result.stderr):
        raise RuntimeError((command, result))
    return result.returncode, result.stdout, result.stderr


def compare(image, args, options=(), trap=None):
    expected = run(image, args, 0, options)
    if trap is not None and (not expected[0] or trap not in expected[2]):
        raise AssertionError((image, args, trap, expected))
    if not options and trap is None and expected[0]:
        raise AssertionError((image, args, expected))
    for settings in ({}, {"NEURA_TIER3_AFTER": "1", "NEURA_TIER3_VERIFY": "1"},
                     {"NEURA_TIER3_AFTER": "1", "NEURA_TIER3_VERIFY": "code"}):
        observed = run(image, args, 2, options, **settings)
        if observed != expected:
            raise AssertionError((image, args, options, settings, expected, observed))
    return int(re.search(rb"stats: steps (\d+)", expected[2])[1])


with tempfile.TemporaryDirectory() as directory:
    def build(name):
        image = Path(directory) / (Path(name).name + ".nvr")
        subprocess.run([NEURA, "build", HERE / (name + ".nra"), "-o", image],
                       check=True, env=ENV, timeout=TIMEOUT)
        return image

    for name in ("budget-dispatch", "budget-reentry"):
        image = build(name)
        compare(image, [])
        compare(image, ["trap"], trap=b"steps per call")
        if not re.search(rb"steps in native code [1-9]", run(image, [], 2, ["--tier-stats"])[2]):
            raise AssertionError(f"{name} did not execute outside the call budget in native code")

    text = "abcà♢éФζ" * 1000
    stride = ["24577", "0", "3", "24576"]
    for name, args, feature in (
        ("byte-reduction", [text], b"byte reduction"),
        ("byte-reduction-dependent", [text], None),
        ("byte-search", [text + ":end"], b"byte search"),
        ("byte-search-dependent", [text + "xy:end"], None),
        ("strided-fill", stride, b"strided fill"),
        ("strided-dependent", stride, None),
        ("strided-dot", ["19", "-1", "ok"], b"strided reduction"),
        ("recurrence", ["0"], b"scalar suffix table"),
        ("recurrence-dependent", ["0"], None),
        ("recursive-read", ["300"], b"read-only recursion"),
        ("recursive-register", [], b"read-only recursion"),
        ("recursive-inputs", [], b"read-only recursion"),
        ("recursive-fields", [], b"read-only recursion"),
        ("recursive-build", [], b"allocating recursion"),
        ("recursive-write", [], None),
    ):
        image = build(name)
        steps = compare(image, args)
        for limit in (steps // 2, steps - 1, steps):
            compare(image, args, ["--max-steps", str(limit)])
        if "--check-paths" in sys.argv:
            dump = run(image, args, 2, NEURA_TIER_DUMP="1")[2]
            for marker in (b"scalar suffix table", b"read-only recursion", b"allocating recursion",
                           b"byte reduction", b"byte search", b"strided fill", b"strided reduction"):
                if (marker in dump) != (feature == marker):
                    raise AssertionError((name, marker, feature))
            if (b"read-only reuse" in dump) != (name == "recursive-fields"):
                raise AssertionError((name, "read-only reuse"))
            if name in ("recursive-register", "recursive-inputs"):
                if (b"recursive register argument" in dump) != (name == "recursive-register"):
                    raise AssertionError((name, "recursive register argument"))
        if name == "byte-reduction":
            compare(image, [text, "overflow"], trap=b"arithmetic")
            for length in (0, 1, 8, 9, 256, 257):
                compare(image, ["x" * length])
            for offset in (-1, 1):
                compare(image, args, ["--max-steps", str(steps // 2 + offset)])
        if name == "byte-search":
            for length in (0, 1, 15, 16, 30, 31, 32, 33, 45, 63, 1024):
                compare(image, ["x" * length])
                compare(image, ["x" * length + ":y:" + "z" * 40])
            for offset in (-1, 1):
                compare(image, args, ["--max-steps", str(steps // 2 + offset)])
        if name == "strided-fill":
            # Consecutive budgets stop at the test, write and increment.
            for limit in (84001, 84002, 84003):
                compare(image, args, ["--max-steps", str(limit)], trap=b"step limit")
            for count in (0, 1, 8, 9, 17):
                compare(image, ["128", "2", "5", str(5 * count)])
            compare(image, ["8192", "0", "0", "8191"], ["--max-steps", "41000"], trap=b"step limit")
            compare(image, ["8192", "8191", "-1", "8191"], trap=b"bounds")
            compare(image, ["8192", "0", "1", "8192"], trap=b"bounds")
            compare(image, ["8192", "1", "2147483647", "8191"])
        if name == "strided-dot":
            for side in (0, 1, 4, 5, 8, 9, 16, 17):
                compare(image, [str(side), "-1", "ok"])
            for mode in ("mul", "add"):
                for position in (1, 3, 7, 8, 16):
                    compare(image, ["19", str(position), mode], trap=b"arithmetic")
            for offset in (-1, 1):
                compare(image, args, ["--max-steps", str(steps // 2 + offset)], trap=b"step limit")
        if name == "recurrence":
            compare(image, ["1"], trap=b"arithmetic")
        if name == "recursive-read":
            compare(image, ["-1"], trap=b"arithmetic")
            for frames in (25, 255, 256, 257):
                compare(image, args, ["--max-frames", str(frames)])
        if name == "recursive-register":
            # Entry, main and 64 invocations of sum_down, including the base case.
            compare(image, args, ["--max-frames", "65"], trap=b"frame depth limit")
            for frames in (66, 67):
                if compare(image, args, ["--max-frames", str(frames)]) != steps:
                    raise AssertionError((name, frames, "frame limit changed steps"))
        if name in ("recursive-inputs", "recursive-fields", "recursive-build"):
            compare(image, ["overflow"], trap=b"arithmetic")
            compare(image, args, ["--max-frames", "30"])

    # An allocation can use the rest of a page only when the whole call
    # succeeds. Check the retry with unequal branches, a collection, and
    # limits that interrupt construction. The counters must match as well.
    image = build("leaf-path")
    for args in (["grow", "10"], ["staggered", "24"]):
        for gc in ("--gc=serial", "--gc=concurrent"):
            steps = compare(image, args, [gc])
            compare(image, args, [gc, "--max-steps", str(steps * 4 // 5)], trap=b"step limit")
            compare(image, args, [gc, "--max-heap-cells", "5000"], trap=b"heap limit")
            compare(image, args, [gc, "--max-frames", "8"], trap=b"frame depth limit")
            if compare(image, args, [gc, "--max-heap-cells", "18000"]) != steps:
                raise AssertionError((args, gc, "collection changed steps"))
            if "--check-paths" in sys.argv:
                dump = run(image, args, 2, [gc], NEURA_TIER_DUMP="1")[2]
                if b"allocating recursion" not in dump:
                    raise AssertionError((args, gc, "allocating recursion"))

    # A full list, a four-byte run that straddles a grow, and an
    # alternating destination that cannot keep a bound across turns.
    image = build("append-room")
    for gc in ("--gc=serial", "--gc=concurrent"):
        args = ["256"]
        steps = compare(image, args, [gc])
        compare(image, args, [gc, "--max-steps", str(steps * 3 // 4)], trap=b"step limit")
        for cells in (1198, 1199, 1200, 1201):
            compare(image, args, [gc, "--max-heap-cells", str(cells)], trap=b"heap limit")
        if compare(image, args, [gc, "--max-heap-cells", "1750"]) != steps:
            raise AssertionError((args, gc, "collection changed steps"))
        if "--check-paths" in sys.argv:
            dump = run(image, args, 2, [gc], NEURA_TIER_DUMP="1")[2]
            if b"append room " not in dump:
                raise AssertionError((args, gc, "append room"))

    # Each narrow storage width can reuse room. Exhaust the cell budget
    # in each loop, then give it enough to collect between calls.
    image = build("append-narrow")
    for gc in ("--gc=serial", "--gc=concurrent"):
        args = ["256"]
        steps = compare(image, args, [gc])
        compare(image, args, [gc, "--max-steps", str(steps // 2)], trap=b"step limit")
        for cells in (350, 530, 710):
            compare(image, args, [gc, "--max-heap-cells", str(cells)], trap=b"heap limit")
        if compare(image, args, [gc, "--max-heap-cells", "820"]) != steps:
            raise AssertionError((args, gc, "narrow append changed steps"))
        if "--check-paths" in sys.argv:
            dump = run(image, args, 2, [gc], NEURA_TIER_DUMP="1")[2]
            if len(set(re.findall(rb"append room f\d+ head \d+", dump))) < 3:
                raise AssertionError((args, gc, "narrow append room"))

    # Filtering with a scalar field update, then appending from a
    # snapshot of the same list's length. Growth can relocate its data.
    image = build("append-references")
    for gc in ("--gc=serial", "--gc=concurrent"):
        args = ["256"]
        steps = compare(image, args, [gc])
        compare(image, args, [gc, "--max-steps", str(steps // 2)], trap=b"step limit")
        compare(image, args, [gc, "--max-heap-cells", "1800"], trap=b"heap limit")
        if compare(image, args, [gc, "--max-heap-cells", "2100"]) != steps:
            raise AssertionError((args, gc, "reference append changed steps"))
        if "--check-paths" in sys.argv:
            dump = run(image, args, 2, [gc], NEURA_TIER_DUMP="1")[2]
            if b"append room " not in dump:
                raise AssertionError((args, gc, "reference append room"))

    # Counters that start below zero, in loops hot enough for the default
    # settings: a guard the range pass took out again proves nothing.
    image = build("guard-facts")
    for start in ("-2147483648", "-20000", "-1", "0"):
        compare(image, ["rewrites", start, "40000"])
    for mode in ("first", "second"):
        compare(image, [mode, "0", "20000"])
        compare(image, [mode, "-5", "20000"], trap=b"arithmetic")

    # Loops left at `bound != i` whose bound turns constant late: after three
    # calls, and after enough of them for the default settings to compile the
    # loop. Both matter: a loop can fail with one of the settings alone.
    image = build("late-bounds")
    for mode in ("product", "quotient", "element", "store", "down"):
        for warm in ("3", "3000"):
            compare(image, [mode, "3", warm, "261"], trap=b"trap")
        # The check that fails is one of native code.
        stats = run(image, [mode, "3", "3000", "261"], 2, ["--tier-stats"])[2]
        if not re.search(rb"tier: native programs .*deoptimized: .*(checks|state traps) [1-9]", stats):
            raise AssertionError((mode, "the loop did not fail in native code", stats))

    # Alternate valid and invalid bytes. Check the slow fallback when
    # either the text or the two-field result is the last allocation.
    image = build("../tier/program-helpers")
    compare(image, ["utf8", "1200"])
    for cells in (304, 307, 308, 309, 311, 312, 400, 4095, 4096):
        compare(image, ["utf8", "1200"], ["--max-heap-cells", str(cells)])
