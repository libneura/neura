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


def address_sanitizer():
    programs = (NEURA, NEURA.with_name("neura-run" + NEURA.suffix))
    return any(b"__asan_init" in program.read_bytes() for program in programs if program.exists())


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

    for name, args, feature in (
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
            dump = run(image, args, 2, NEURA_TIER_DUMP="1", NEURA_TIER_PROOFS="inline")[2]
            for marker in (b"scalar suffix table", b"read-only recursion", b"allocating recursion"):
                if (marker in dump) != (feature == marker):
                    raise AssertionError((name, marker, feature))
            if (b"read-only reuse" in dump) != (name == "recursive-fields"):
                raise AssertionError((name, "read-only reuse"))
            if name in ("recursive-register", "recursive-inputs"):
                if (b"recursive register argument" in dump) != (name == "recursive-register"):
                    raise AssertionError((name, "recursive register argument"))
        if name == "recurrence":
            compare(image, ["1"], trap=b"arithmetic")
        if name == "recursive-read":
            compare(image, ["-1"], trap=b"arithmetic")
            for frames in (25, 255, 256, 257):
                compare(image, args, ["--max-frames", str(frames)])
        if name == "recursive-register":
            # A probe that always fails gives the right answer slowly.
            # Its calls are then counted as calls with native frames.
            if "--check-paths" in sys.argv:
                stats = run(image, args, 2, ["--tier-stats"], NEURA_TIER_PROOFS="inline")[2]
                inside = re.search(rb"from callee cells (\d+)", stats)
                outside = re.search(rb"with native frames (\d+)", stats)
                if int(inside[1]) <= (int(outside[1]) if outside else 0):
                    raise AssertionError((name, "the recursive calls left the probe", stats))
            # Entry, main and 251 invocations of sum_down, including the base
            # case: deep enough that a probe with room for too many frames
            # goes past the limit, whatever few frames its bound leaves spare.
            compare(image, args, ["--max-frames", "252"], trap=b"frame depth limit")
            for frames in (253, 254):
                if compare(image, args, ["--max-frames", str(frames)]) != steps:
                    raise AssertionError((name, frames, "frame limit changed steps"))
        if name in ("recursive-inputs", "recursive-fields", "recursive-build"):
            compare(image, ["overflow"], trap=b"arithmetic")
            compare(image, args, ["--max-frames", "30"])

    # Three calls make more objects than the room is estimated for, so many
    # constructions begin that do not fit and have to stop at the last object
    # there is room for: exactly there with a heap limit around the peak.
    image = build("recursive-branches")
    if "--check-paths" in sys.argv and b"allocating recursion" not in run(
            image, [], 2, NEURA_TIER_DUMP="1", NEURA_TIER_PROOFS="inline")[2]:
        raise AssertionError("recursive-branches does not build privately")
    for gc in ("--gc=serial", "--gc=concurrent"):
        steps = compare(image, [], [gc])
        compare(image, [], [gc, "--max-steps", str(steps * 3 // 5)], trap=b"step limit")
        peak = int(re.search(rb"peak heap cells (\d+)", run(image, [], 0, [gc])[2])[1])
        for cells in (2000, peak - 5, peak - 4, peak - 1, peak, peak + 1):
            compare(image, [], [gc, "--max-heap-cells", str(cells)])
        compare(image, [], [gc, "--max-heap-cells", "300"], trap=b"heap limit")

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
                dump = run(image, args, 2, [gc], NEURA_TIER_DUMP="1", NEURA_TIER_PROOFS="inline")[2]
                if b"allocating recursion" not in dump:
                    raise AssertionError((args, gc, "allocating recursion"))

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

    # Storage regions in native code: every way they are entered, made and
    # released, then a trap with some open, and each limit in the middle.
    image = build("region-paths")
    for depth in ("8", "9", "60"):
        steps = compare(image, ["100", depth, "-1"])
    compare(image, ["100", "9", "99"], trap=b"bounds")
    for limit in range(steps // 2, steps // 2 + 80, 11):
        compare(image, ["100", "60", "-1"], ["--max-steps", str(limit)])
    for cells in (3, 4, 9, 20, 38, 39, 182, 183):
        compare(image, ["100", "60", "-1"], ["--max-stack-cells", str(cells)])
    for frames in (14, 61, 62):
        compare(image, ["100", "60", "-1"], ["--max-frames", str(frames)])
    if "--check-paths" in sys.argv:
        compare(image, ["3000", "9", "-1"])
        stats = run(image, ["3000", "9", "-1"], 2, ["--tier-stats"])[2]
        made = int(re.search(rb"region operations (\d+)", stats)[1])
        # About sixty operations a turn, less those before the code is
        # native. An AddressSanitizer build has no native allocation
        # (Heap::native_allocation) and none of them. The program file says
        # which it is, not the heap: a heap that lost it by mistake fails.
        if made if address_sanitizer() else made < 50000:
            raise AssertionError(("region-paths", "region operations in native code", stats))
