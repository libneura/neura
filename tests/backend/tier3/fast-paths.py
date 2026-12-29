"""Compare the native shortcuts with the original image at Tier 0.

Usage: fast-paths.py <neura> [--byte-loops | --sums | --overflowing-sums | --subscripts | --allocations |
                              --appends | --constructions | --regions] [--check-paths]

--byte-loops compares the loops that native code takes several elements of at a
time, --sums the sums it groups, --overflowing-sums those that overflow or that
a mask keeps from it, --subscripts those whose subscripts it has to check
first, --allocations the objects and lists that it allocates and grows under
each collector, --appends the loops that append to a list, --constructions the
recursions that build objects, and --regions its storage regions; without one
of them, the script compares every other shortcut.
"""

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
PARTS = ("--byte-loops", "--sums", "--overflowing-sums", "--subscripts", "--allocations", "--appends", "--constructions", "--regions")
PART = next((part for part in PARTS if part in sys.argv), None)
ALPHABET = "abcdefghijklmnopqrstuvwxyz"
TIMEOUT = 90 * int(os.getenv("NEURA_TEST_TIMEOUT_SCALE", "1"))


def run(image, args, tier, options=(), **env):
    command = [NEURA, "run", "--runtime=off", "--stats", f"--tier={tier}", *options, image, "--", *args]
    result = subprocess.run(command, env={**ENV, **env}, capture_output=True, timeout=TIMEOUT)
    if b"stats: steps" not in result.stderr or (result.returncode and b"trap:" not in result.stderr):
        raise RuntimeError((command, result))
    return result.returncode, result.stdout, result.stderr


# Native code that tracks its stores for the automatic collector is code of its own.
VERIFIED = (((), {}), ((), {"NEURA_TIER3_AFTER": "1", "NEURA_TIER3_VERIFY": "1"}),
            ((), {"NEURA_TIER3_AFTER": "1", "NEURA_TIER3_VERIFY": "code"}),
            (("--gc=auto",), {"NEURA_TIER3_AFTER": "1", "NEURA_TIER3_VERIFY": "1"}))


def compare(image, args, options=(), trap=None, modes=VERIFIED):
    expected = run(image, args, 0, options)
    if trap is not None and (not expected[0] or trap not in expected[2]):
        raise AssertionError((image, args, trap, expected))
    if not options and trap is None and expected[0]:
        raise AssertionError((image, args, expected))
    for collector, settings in modes:
        observed = run(image, args, 2, (*options, *collector), **settings)
        if observed != expected:
            raise AssertionError((image, args, options, collector, settings, expected, observed))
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

    # The settings of a program that has native code only when that is made at once.
    early = (((), {"NEURA_TIER3_AFTER": "1"}), (("--gc=auto",), {"NEURA_TIER3_AFTER": "1"}))

    if PART == "--subscripts":
        image = build("grouped-sums")
        for kind in ("backwards", "inclusive", "doubled", "shifted", "descending", "detour", "rejoins", "climbs", "running",
                     "stepping", "carried", "rising", "mirrored", "escaping"):
            args = [kind, "21", "-1", "0"]
            compare(image, args)
            if "--check-paths" in sys.argv:
                dump = run(image, args, 2, NEURA_TIER_DUMP="1", NEURA_TIER3_AFTER="1")[2]
                if (b"strided reduction" in dump) == (kind == "escaping"):
                    raise AssertionError((kind, "strided reduction"))
                if (b"from a constant" in dump) != (kind not in ("rising", "mirrored", "escaping")):
                    raise AssertionError((kind, "the start of the index"))
        # Subscripts that leave the list, or 32 bits, in the middle of a group,
        # in the first turn or in the last one, and some that just fit.
        for kind, starts, trap in (("shifted", (420,), None), ("shifted", (421, 430, -1), b"bounds"),
                                   ("descending", (20, 440), None), ("descending", (10, 19, 441), b"bounds"),
                                   ("doubled", (400,), None), ("doubled", (401, 419, -1), b"bounds"),
                                   ("inclusive", (20,), None), ("inclusive", (21, 220), b"bounds"),
                                   ("running", (0,), None), ("running", (1, 220), b"bounds"),
                                   ("stepping", (60, 420), None), ("stepping", (33, 59, 421), b"bounds"),
                                   ("mirrored", (0, 420), None), ("mirrored", (421, -1), b"bounds"),
                                   ("detour", (2 ** 31 - 21,), None), ("detour", (2 ** 31 - 5, 2 ** 31 - 12, 2 ** 31 - 20), b"arithmetic"),
                                   ("rejoins", (2 ** 31 - 20,), None), ("rejoins", (2 ** 31 - 19, 2 ** 31 - 12, 2 ** 31 - 1), b"arithmetic"),
                                   ("climbs", (2 ** 31 - 442,), None), ("climbs", (2 ** 31 - 441, 2 ** 31 - 200, 2 ** 31 - 9), b"arithmetic"),
                                   ("escaping", (2 ** 31 // 5, 2 ** 31 // 12), b"arithmetic")):
            for start in starts:
                compare(image, [kind, "21", "-2", str(start)], trap=trap)
        # The groups take every turn but one. That one leaves the list, or the
        # last turn of the last group does already.
        for kind, fits, left, grouped in (("shifted", 600, 601, 602), ("doubled", 576, 578, 579), ("running", 0, 1, 26)):
            compare(image, [kind, "25", "-2", str(fits)])
            for start in (left, grouped):
                compare(image, [kind, "25", "-2", str(start)], trap=b"bounds")
        # Native code from the start holds other values in registers.
        for kind, start, trap in (("crowded", 0, None), ("crowded", 22, b"bounds"), ("crowded", 220, b"bounds"),
                                  ("packed", 0, None), ("packed", 1, b"bounds"), ("packed", 220, b"bounds"),
                                  ("rising", 0, None), ("rising", 1, b"bounds"), ("rising", 220, b"bounds")):
            compare(image, [kind, "21", "-2", str(start)], trap=trap, modes=(((), {}), *early))
        sys.exit()

    if PART == "--sums":
        image = build("grouped-sums")
        scalar = ("pairs", "indexed", "chained", "divided", "both")
        for kind in ("products", "swapped", "rows", "column", "scaled", "factor", "masked", "gapped", "narrow",
                     "narrow_masked", "narrow_row", "widened", "fixed", "skips", "triangle", "tail", *scalar):
            args = [kind, "41" if kind == "skips" else "21", "-1", "0"]
            steps = compare(image, args)
            if "--check-paths" in sys.argv:
                dump = run(image, args, 2, NEURA_TIER_DUMP="1", NEURA_TIER3_AFTER="1")[2]
                if (b"strided reduction" in dump) == (kind in scalar):
                    raise AssertionError((kind, "strided reduction"))
                if (b"from a constant" in dump) != (kind not in (*scalar, "fixed", "tail")):
                    raise AssertionError((kind, "the start of the index"))
        for kind in ("products", "narrow_row"):
            # No turn, one or some are left after the last group.
            for side in (8, 17, 18, 24, 25):
                steps = compare(image, [kind, str(side), "-1", "0"])
            # Consecutive budgets end in every turn of a group.
            for limit in range(steps * 3 // 4, steps * 3 // 4 + 90, 9):
                compare(image, [kind, "25", "-1", "0"], ["--max-steps", str(limit)], trap=b"step limit")
        sys.exit()

    if PART == "--overflowing-sums":
        # Sums that have native code before a number overflows. Each position
        # is another turn of a group, for the product and for the addition.
        image = build("grouped-sums")
        most = 2 ** 63 - 1
        for kind, numbers in (("products", (most, 2 ** 62 - 1)), ("scaled", (most, 2 ** 61)), ("factor", (most, most // 5)),
                              ("column", (most,)), ("narrow", (2 ** 31 - 1, 2 ** 28 - 1)), ("masked", (most,)),
                              ("narrow_row", (2 ** 31 - 1,)), ("fixed", (most,)), ("divided", (-100,))):
            for number in numbers:
                for position in range(11, 19) if kind == "products" else (12, 17):
                    # The column goes down the list, the others along a row.
                    row = 0 if kind in ("fixed", "divided") else 20
                    at = position * 21 + 20 if kind == "column" else row * 21 + position
                    compare(image, [kind, "21", str(at), str(number)], trap=b"arithmetic")
        # Large sums that the mask keeps small.
        for position in (6, 7, 15):
            compare(image, ["masked", "21", str(420 + position), str(2 ** 60 - 2 ** 21)])
        # The mask makes a large sum of a negative one, which a later turn of
        # the same group or of the next one pushes over the top: a trap that
        # the sum without the mask would not see. Or it cuts off what would
        # overflow without it: no trap.
        image = build("masked-sums")
        # The program is short, so it has native code only when that is made
        # at once. The verifier has every turn write its frame, and then no
        # turns are grouped.
        for kind, bits in (("row", 31), ("high", 31), ("product", 31), ("wide", 63), ("wide_product", 63), ("gap", 63),
                           ("unsigned_row", 32), ("wide_unsigned", 63)):
            most = 2 ** bits - 1
            args = [kind, "1", "1", "1", "1"]
            if "--check-paths" in sys.argv:
                dump = run(image, args, 2, NEURA_TIER_DUMP="1", NEURA_TIER3_AFTER="1")[2]
                if b"strided reduction" not in dump:
                    raise AssertionError((kind, "strided reduction"))
            if kind == "high":
                pairs = ((-1000, 1005, b"arithmetic"), (-1000, 900, None))
            elif "unsigned" in kind:
                pairs = ((most - 100, most - 70000, None), (most - 100, most - 10, b"arithmetic" if bits == 32 else None))
            else:
                pairs = ((-70000, most - 10, b"arithmetic"), (most - 100, most - 2 ** 21, None))
            for position in range(16, 24):
                for distance in (1, 8):
                    for first, second, trap in pairs:
                        compare(image, [kind, str(position), str(distance), str(first), str(second)], trap=trap, modes=early)
            for limit in range(2000, 2030, 3):
                compare(image, args, ["--max-steps", str(limit)], trap=b"step limit", modes=early)
        sys.exit()

    for name in ("budget-dispatch", "budget-reentry") if PART is None else ():
        image = build(name)
        compare(image, [])
        compare(image, ["trap"], trap=b"steps per call")
        if not re.search(rb"steps in native code [1-9]", run(image, [], 2, ["--tier-stats"])[2]):
            raise AssertionError(f"{name} did not execute outside the call budget in native code")

    text = "abcà♢éФζ" * 1000
    stride = ["24577", "0", "3", "24576"]
    byte_loops = (
        ("byte-reduction", [text], b"byte reduction"),
        ("byte-reduction-dependent", [text], None),
        ("byte-reduction-history", [text], None),
        ("byte-search", [text + ":end"], b"byte search"),
        ("byte-search-dependent", [text + "xy:end"], None),
        ("strided-fill", stride, b"strided fill"),
        ("strided-dependent", stride, None),
        ("strided-dot", ["19", "-1", "ok"], b"strided reduction"),
    )
    others = (
        ("recurrence", ["0"], b"scalar suffix table"),
        ("recurrence-dependent", ["0"], None),
        ("recursive-read", ["300"], b"read-only recursion"),
        ("recursive-register", [], b"read-only recursion"),
        ("recursive-inputs", [], b"read-only recursion"),
        ("recursive-fields", [], b"read-only recursion"),
        ("recursive-write", [], None),
        ("zero-fields", [], b"zero constructor"),
    )
    constructing = (
        ("recursive-build", [], b"allocating recursion"),
    )
    for name, args, feature in {"--byte-loops": byte_loops, "--constructions": constructing, None: others}.get(PART, ()):
        image = build(name)
        steps = compare(image, args)
        for limit in (steps // 2, steps - 1, steps):
            compare(image, args, ["--max-steps", str(limit)])
        if "--check-paths" in sys.argv:
            # Made at once, so that code of a loop that runs briefly is there.
            dump = run(image, args, 2, NEURA_TIER_DUMP="1", NEURA_TIER_PROOFS="inline",
                       **({"NEURA_TIER3_AFTER": "1"} if PART == "--byte-loops" else {}))[2]
            for marker in (b"scalar suffix table", b"read-only recursion", b"allocating recursion", b"zero constructor",
                           b"byte reduction", b"byte search", b"strided fill", b"strided reduction"):
                # Its objects are also made with their zeros.
                both = name == "recursive-build" and marker == b"zero constructor"
                if (marker in dump) != (feature == marker or both):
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
        # One turn, or a few, are left after the last group.
        if name in ("byte-reduction-dependent", "byte-reduction-history"):
            for length in (9, 10, 17, 25):
                compare(image, [(ALPHABET * 2)[:length]])
        if name == "byte-search-dependent":
            for length in (32, 46, 47, 61):
                compare(image, [(ALPHABET * 3)[:length]])
                compare(image, [(ALPHABET * 3)[:length] + ":"])
        if name == "byte-search":
            for length in (0, 1, 15, 16, 30, 31, 32, 33, 45, 63, 1024):
                compare(image, ["x" * length + ":y:" + "z" * 40])
            # Without the byte, whatever is left after the last group.
            for length in (0, 1, 15, *range(16, 50), 63, 1024):
                compare(image, ["x" * length])
            for offset in (-1, 1):
                compare(image, args, ["--max-steps", str(steps // 2 + offset)])
        if name == "byte-search":
            # The branch is on bits of the byte, or of a 64-bit value.
            image = build("bit-search")
            for bits, others in ((1, 6), (6, 9), (128, 127)):
                for kind, fill, hit in ((f"some {bits}", bits & -bits, others), (f"none {bits}", others, bits & -bits)):
                    for at in (0, 15, 16, 77, 191, 199, 200):
                        compare(image, [kind, "200", str(fill), str(at), str(hit), "400"])
            for at in (77, 200):
                compare(image, ["value", "200", "3", str(at), "0", "400"])
            compare(image, ["descend", "1", "3000"])
        if name == "strided-fill":
            # Consecutive budgets stop at the test, write and increment.
            for limit in (84001, 84002, 84003):
                compare(image, args, ["--max-steps", str(limit)], trap=b"step limit")
            for count in (0, 1, 8, 9, 17):
                compare(image, ["128", "2", "5", str(5 * count)])
            compare(image, ["8192", "0", "0", "8191"], ["--max-steps", "41000"], trap=b"step limit")
            compare(image, ["8192", "8191", "-1", "8191"], trap=b"bounds")
            compare(image, ["8192", "0", "1", "8192"], trap=b"bounds")
            # The end is far outside: the first element outside traps.
            for step, bound in ((1, 9000), (3, 20000), (5, 2147483647)):
                compare(image, ["8192", "0", str(step), str(bound)], trap=b"bounds")
            compare(image, ["8192", "1", "2147483647", "8191"])
        if name == "strided-dot":
            # At this size the loop gets native code only when that is made at
            # once, and the verifier has no turns grouped.
            early = (*VERIFIED, ((), {"NEURA_TIER3_AFTER": "1"}))
            compare(image, args, modes=early)
            for side in (0, 1, 4, 5, 8, 9, 16, 17):
                compare(image, [str(side), "-1", "ok"], modes=early)
            for mode in ("mul", "add"):
                for position in (1, 3, 7, 8, 16):
                    compare(image, ["19", str(position), mode], trap=b"arithmetic", modes=early)
            for offset in (-1, 1):
                compare(image, args, ["--max-steps", str(steps // 2 + offset)], trap=b"step limit", modes=early)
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

    if PART == "--byte-loops":
        # The same loops as functions called often, whose code is inlined.
        image = build("grouped-loops")
        for mode, feature in (("reduce", b"byte reduction"), ("history", None), ("find", b"byte search"), ("trail", None),
                              ("clear", b"strided fill"), ("fill", b"strided fill"), ("mark", b"strided fill"),
                              ("narrow", b"strided fill")):
            compare(image, [mode, "200", "150", "4000"])
            if "--check-paths" in sys.argv:
                dump = run(image, [mode, "200", "150", "4000"], 2, NEURA_TIER_DUMP="1", NEURA_TIER_PROOFS="inline")[2]
                for marker in (b"byte reduction", b"byte search", b"strided fill", b"strided reduction"):
                    if (marker in dump) != (feature == marker):
                        raise AssertionError((mode, marker, feature))
        sys.exit()

    if PART == "--allocations":
        # Allocations that collect while a chain is alive go to the runtime. The
        # zeros they leave out are marked as written there too.
        image = build("zero-fields")
        for gc in ("--gc=serial", "--gc=concurrent"):
            steps = compare(image, ["3000"], [gc])
            for cells in (9000, 18500, 21000):
                compare(image, ["3000"], [gc, "--max-heap-cells", str(cells)],
                        trap=b"heap limit" if cells == 9000 else None)
            compare(image, ["3000"], [gc, "--max-steps", str(steps - 20011)], trap=b"step limit")
            stats = run(image, ["3000"], 2, [gc, "--tier-stats"])[2]
            slow = re.search(rb"allocations fast (\d+), slow (\d+)", stats)
            if "--check-paths" in sys.argv and (not slow or not int(slow[1]) or not int(slow[2])):
                raise AssertionError((gc, "zero-fields allocates on both ways", stats))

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
                dump = run(image, args, 2, [gc], NEURA_TIER_DUMP="1", NEURA_TIER_PROOFS="inline")[2]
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
                dump = run(image, args, 2, [gc], NEURA_TIER_DUMP="1", NEURA_TIER_PROOFS="inline")[2]
                if b"append room " not in dump:
                    raise AssertionError((args, gc, "reference append room"))
        sys.exit()

    if PART == "--appends":
        # Two lists that grow in one loop, or one name for two lists, keep no
        # room. If they did, the heap's limit would be seen too late.
        image = build("append-no-room")
        for gc in ("--gc=serial", "--gc=concurrent"):
            args = ["100"]
            compare(image, args, [gc])
            for cells in range(60, 1500, 90):
                compare(image, args, [gc, "--max-heap-cells", str(cells)],
                        modes=(((), {"NEURA_TIER3_AFTER": "1"}),))
            if "--check-paths" in sys.argv:
                dump = run(image, args, 2, [gc], NEURA_TIER_DUMP="1", NEURA_TIER_PROOFS="inline")[2]
                rooms = set(re.findall(rb"append room (f\d+) head \d+", dump))
                if rooms != {b"f4"}:  # The list that `numbers` makes.
                    raise AssertionError((args, gc, "append room of two lists", sorted(rooms)))

        # A loop that appends to two lists may move the elements of either.
        image = build("append-targets")
        for gc in ("--gc=serial", "--gc=concurrent"):
            for size in ("60", "257"):
                compare(image, [size], [gc])

        # Nothing in front of the loop, and element reads, writes and guards
        # around the append. All of its loops keep the room but the one that
        # allocates, whose objects take cells the bound does not know of.
        image = build("append-kept-room")
        for gc in ("--gc=serial", "--gc=concurrent"):
            args = ["256"]
            steps = compare(image, args, [gc])
            for part in (3, 5, 7, 11):
                compare(image, args, [gc, "--max-steps", str(steps * part // 13)], trap=b"step limit")
            for cells in (3, 200, 262, 263, 264, 600, 1200, 1800, 2100, 2350, 2700):
                compare(image, args, [gc, "--max-heap-cells", str(cells)], trap=b"heap limit")
            for cells in ("3000", "3101", "3402"):
                if compare(image, args, [gc, "--max-heap-cells", cells]) != steps:
                    raise AssertionError((args, gc, cells, "kept room changed steps"))
            if "--check-paths" in sys.argv:
                # A line comes with the code that a run enters. Code made at
                # the usual time is entered at other loops than code made at
                # once, so all loops show in the two runs together. The usual
                # run always makes code for the loops named here. Each has to
                # keep its room, and where it makes code for more, most do.
                usual = {b"f1 30", b"f1 45", b"f1 63", b"f4 5", b"f6 5", b"f7 5", b"f7 7", b"f7 18"}
                heads = set()
                for after in ({}, {"NEURA_TIER3_AFTER": "1"}):
                    dump = run(image, args, 2, [gc], NEURA_TIER_DUMP="1", NEURA_TIER_PROOFS="inline", **after)[2]
                    heads |= {b" ".join(found) for found in re.findall(rb"append room (f\d+) head (\d+)", dump)}
                    rooms = {head.split()[0] for head in heads}
                    enough = len(rooms) >= 5 and len(heads) >= 11
                    if not usual <= heads or not (enough or (not after and heads == usual)) or b"f8" in rooms:
                        raise AssertionError((args, gc, after, "kept append room", sorted(heads)))
        sys.exit()

    if PART == "--constructions":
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
        sys.exit()

    if PART == "--regions":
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
        sys.exit()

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
