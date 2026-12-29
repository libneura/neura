#!/usr/bin/env python3
"""The order of Std.Collections.Sequence's effects when a callback changes the source.

order.nra runs one pipeline over a list and prints every call of a callback.
This driver runs it for every stage, every way to end a pipeline, every
source and every place of the change, and compares the output and the trap with a model of the
order that docs/lang/Stdlib.md section 9.12 gives: nothing runs before it is
asked for, each element passes through the whole pipeline before the next one,
and a list source checks for a change whenever it is asked, before an element
and at the end. The model is a pair of functions for each operation, has_next
and next, written without regard to speed.

long.nra ends pipelines of 300 stages within 340 frames and of 20 within 30: one that long
takes a frame for each stage, however it ends.
"""

import argparse
import concurrent.futures
import os
import pathlib
import subprocess
import sys
import tempfile

STAGES = ("none", "changed-before", "take-0", "filter", "take", "take-chunked", "chunked", "windowed", "flat-map",
          "skip", "take-while", "take-while-chunked", "skip-while", "sorted", "reversed", "distinct", "chain", "enumerate",
          "zip", "filter-skip")
ENDS = ("for-each", "any", "find", "first", "count", "take-2", "iterator", "mapped-count", "to-set",
        "last", "sum")
# A list, or an iterator that prints every question the pipeline asks it, itself
# or through two functions.
SOURCES = ("list", "asked", "functions")
# 0 to 4: the callback in front of the stage changes the lists at that element.
# From 10 on: the callback behind the stage does, for-each's or mapped-count's,
# at the element 10 less.
PLACES = (0, 1, 2, 3, 4, 9, 10, 12, 13, 14, 17, 18, 19, 22)

# How many map stages long.nra starts with, and how often the stage follows. A question to one of the last four
# takes two frames, so there is one of them.
LONG_STAGES = {"map": (0, 300), "peek": (0, 300), "filter": (0, 300), "take": (0, 300), "skip": (0, 300),
               "enumerate": (0, 150), "chunked": (0, 150), "windowed": (0, 150),
               "take-while": (299, 1), "skip-while": (299, 1), "distinct": (299, 1), "flat-map": (299, 1)}
# A map stage follows each of these.
SHORT_STAGES = {"enumerate": (0, 10), "chunked": (0, 10), "windowed": (0, 10)}
LONG_ENDS = {"to-list": "[3, 1, 2]", "count": "3", "to-set": "3", "sorted": "[1, 2]", "reversed": "[2, 1]",
             "last": "2", "sum": "6"}


class Modified(Exception):
    """The list source found that the list had changed."""


class Items:
    def __init__(self, values):
        self.values = list(values)
        self.version = 0

    def change(self, how, value):
        if how == 0:
            self.values.append(value)
        elif self.values:
            self.values.pop(0)
        self.version += 1


def listed(items):
    version = items.version
    position = 0

    def more():
        if items.version != version:
            raise Modified
        return position < len(items.values)

    def pull():
        nonlocal position
        position += 1
        return items.values[position - 1]

    return more, pull


def asked(lines):
    position = 0

    def more():
        lines.append(f"has {position}")
        return position < 5

    def pull():
        nonlocal position
        lines.append(f"next {position}")
        position += 1
        return position - 1

    return more, pull


def mapped(source, function):
    more, pull = source
    return more, lambda: function(pull())


def buffered(refill):
    """refill returns the next elements, or an empty list at the end."""
    waiting = []

    def more():
        if not waiting:
            waiting.extend(refill())
        return bool(waiting)

    return more, lambda: waiting.pop(0)


def take(source, count):
    more, pull = source
    left = count

    def next_one():
        nonlocal left
        left -= 1
        return pull()

    return (lambda: left > 0 and more()), next_one


def skip(source, count):
    more, pull = source
    skipped = False

    def ready():
        nonlocal skipped
        if not skipped:
            skipped = True
            for _ in range(count):
                if not more():
                    break
                pull()
        return more()

    def next_one():
        # The stage asks again before it takes an element.
        ready()
        return pull()

    return ready, next_one


def filtered(source, keep):
    more, pull = source

    def refill():
        while more():
            value = pull()
            if keep(value):
                return [value]
        return []

    return buffered(refill)


def flat_mapped(source, function):
    more, pull = source

    def refill():
        while more():
            values = list(function(pull()))
            if values:
                return values
        return []

    return buffered(refill)


def take_while(source, test):
    more, pull = source
    done = False

    def refill():
        nonlocal done
        if not done and more():
            value = pull()
            if test(value):
                return [value]
        done = True
        return []

    return buffered(refill)


def skip_while(source, test):
    started = False

    def keep(value):
        nonlocal started
        started = started or not test(value)
        return started

    return filtered(source, keep)


def loaded(source, arrange):
    more, pull = source
    done = False

    def refill():
        nonlocal done
        if done:
            return []
        done = True
        values = []
        while more():
            values.append(pull())
        return arrange(values)

    return buffered(refill)


def chunked(source, size):
    more, pull = source

    def refill():
        if not more():
            return []
        chunk = []
        while len(chunk) < size and more():
            chunk.append(pull())
        return [chunk]

    return buffered(refill)


def windowed(source, size):
    more, pull = source
    window = []

    def refill():
        if len(window) == size:
            if not more():
                return []
            window.pop(0)
            window.append(pull())
        while len(window) < size:
            if not more():
                return []
            window.append(pull())
        return [list(window)]

    return buffered(refill)


def distinct(source):
    seen = set()

    def new(value):
        if value in seen:
            return False
        seen.add(value)
        return True

    return filtered(source, new)


def chain(first, second):
    return (lambda: first[0]() or second[0]()), (lambda: first[1]() if first[0]() else second[1]())


def enumerated(source):
    more, pull = source
    position = 0

    def next_one():
        nonlocal position
        value = pull()
        position += 1
        return position - 1, value

    return more, next_one


def zipped(first, second):
    return (lambda: first[0]() and second[0]()), (lambda: (first[1](), second[1]()))


def shown(value):
    return "nil" if value is None else str(value)


def expected(stage, end, at, how, source):
    """The lines the program prints and whether it traps for the change."""
    lines = []
    items = Items([0, 1, 2, 3, 4])
    shared = Items([7, 8, 9])

    def change():
        items.change(how, 5)
        shared.change(how, 6)

    def see(value):
        lines.append(f"see {value}")
        if value == at:
            change()
        return value

    s = listed(items) if source == "list" else asked(lines)
    if stage == "take-0":
        s = take(s, 0)
    if stage in ("changed-before", "take-0"):
        items.change(0, 9)
    s = mapped(s, see)
    if stage == "filter":
        s = filtered(s, lambda v: v % 2 == 0)
    elif stage == "filter-skip":
        s = skip(filtered(s, lambda v: v % 2 == 0), 4)
    elif stage == "take":
        s = take(s, at + 1)
    elif stage == "take-chunked":
        s = mapped(chunked(take(s, 3), 2), lambda v: v[0])
    elif stage == "chunked":
        s = mapped(chunked(s, 2), lambda v: v[0])
    elif stage == "windowed":
        s = mapped(windowed(s, 2), lambda v: v[0])
    elif stage == "flat-map":
        s = flat_mapped(s, lambda v: shared.values)
    elif stage == "skip":
        s = skip(s, 2)
    elif stage == "take-while":
        s = take_while(s, lambda v: v < 3)
    elif stage == "take-while-chunked":
        s = mapped(chunked(take_while(s, lambda v: v < 3), 2), lambda v: v[0])
    elif stage == "skip-while":
        s = skip_while(s, lambda v: v < 2)
    elif stage == "sorted":
        s = loaded(s, sorted)
    elif stage == "reversed":
        s = loaded(s, lambda values: values[::-1])
    elif stage == "distinct":
        s = distinct(mapped(s, lambda v: v // 2))
    elif stage == "chain":
        s = chain(s, listed(Items([10, 11, 12])))
    elif stage == "enumerate":
        s = mapped(enumerated(s), lambda v: v[0] * 10 + v[1])
    elif stage == "zip":
        s = mapped(zipped(s, listed(Items([10, 11, 12]))), lambda v: v[0] * 100 + v[1])

    def out(value):
        lines.append(f"out {value}")
        if value == at - 10:
            change()
        return value

    if end == "take-2":
        s = take(s, 2)
    elif end == "mapped-count":
        s = mapped(s, out)
    more, pull = s

    def search(test):
        while more():
            value = pull()
            if test(value):
                return value
        return None

    def test_any(value):
        lines.append(f"test {value}")
        return value == at

    def test_find(value):
        change()
        return value == 0

    try:
        if end == "for-each":
            while more():
                value = pull()
                lines.append(f"each {value}")
                if value == at - 10:
                    change()
        elif end == "any":
            lines.append("any " + ("true" if search(test_any) is not None else "false"))
        elif end == "find":
            lines.append("find " + shown(search(test_find)))
        elif end == "first":
            lines.append("first " + shown(pull() if more() else None))
        elif end == "last":
            value = None
            while more():
                value = pull()
            lines.append("last " + shown(value))
        elif end == "sum":
            total = 0
            while more():
                # Its iterator's next asks again.
                more()
                total += pull()
            lines.append(f"sum {total}")
        elif end in ("count", "take-2", "mapped-count", "to-set"):
            values = []
            while more():
                values.append(pull())
            lines.append(f"list {values}" if end == "take-2" else f"set {len(set(values))}" if end == "to-set"
                         else f"count {len(values)}")
        else:
            while more() and more():
                # The iterator's next asks again.
                more()
                lines.append(f"next {pull()}")
        lines.append("done")
    except Modified:
        return lines, True
    return lines, False


def long_pipelines(neura, directory):
    """The long pipelines that do not end with their result, and how many ran."""
    image = pathlib.Path(directory) / "long.nvr"
    subprocess.run([neura, "build", str(pathlib.Path(__file__).resolve().parent / "long.nra"), "-o", str(image)],
                   check=True, timeout=300)
    cases = [(stage, end, 340, counts) for stage, counts in LONG_STAGES.items()
             for end in (LONG_ENDS if stage == "map" else ("to-list",))]
    cases += [(stage, "to-list", 30, counts) for stage, counts in SHORT_STAGES.items()]
    failures = []
    for stage, end, frames, counts in cases:
        done = subprocess.run([neura, "run", "--max-frames", str(frames), str(image), "--", stage, end,
                               *map(str, counts)], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, encoding="utf-8", timeout=120)
        if (done.returncode, done.stdout, done.stderr) != (0, LONG_ENDS[end] + "\n", ""):
            failures.append(f"long pipeline {stage} {counts} {end}: got {done.stdout!r}, status {done.returncode} {done.stderr}")
    return failures, len(cases)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", required=True)
    neura = str(pathlib.Path(parser.parse_args().neura).resolve())
    program = pathlib.Path(__file__).resolve().parent / "order.nra"
    cases = [(stage, end, at, how, source) for stage in STAGES for end in ENDS for at in PLACES for how in (0, 1)
             for source in SOURCES if at < 10 or end in ("for-each", "mapped-count")]
    with tempfile.TemporaryDirectory(prefix="neura-sequence-order-") as directory:
        image = pathlib.Path(directory) / "order.nvr"
        subprocess.run([neura, "build", str(program), "-o", str(image)], check=True, timeout=300)

        def run(case):
            done = subprocess.run([neura, "run", str(image), "--", *map(str, case)], stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True, encoding="utf-8", timeout=120)
            return case, done

        failures = []
        traps = 0
        with concurrent.futures.ThreadPoolExecutor(min(4, os.cpu_count() or 1)) as pool:
            for case, done in pool.map(run, cases):
                lines, modified = expected(*case)
                traps += modified
                trapped = done.returncode != 0 and "collection modified during iteration" in done.stderr
                right = trapped if modified else done.returncode == 0 and done.stderr == ""
                if done.stdout.splitlines() != lines or not right:
                    failures.append(f"{' '.join(map(str, case))}:\n  expected {lines}, "
                                    f"{'a trap for the change' if modified else 'no trap'}\n"
                                    f"  got      {done.stdout.splitlines()}, status {done.returncode} {done.stderr}")
        long_failures, long_cases = long_pipelines(neura, directory)
    if long_failures:
        print("\n".join(long_failures), file=sys.stderr)
        return 1
    if failures:
        print("\n".join(failures[:10]), file=sys.stderr)
        print(f"{len(failures)} of {len(cases)} cases differ from the model", file=sys.stderr)
        return 1
    # The cases must keep reaching both outcomes.
    if not 0 < traps < len(cases):
        print(f"{traps} of {len(cases)} cases trap", file=sys.stderr)
        return 1
    print(f"{len(cases)} cases, {traps} of them with a trap for the change; "
          f"{long_cases} long pipelines")
    return 0


if __name__ == "__main__":
    sys.exit(main())
