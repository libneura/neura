#!/usr/bin/env python3
"""Multiple declarations and multiple assignment at scale (docs/lang/
CoreLanguage.md, Multiple declarations and Multiple assignment).

Generates each program here, so no large input is checked in, and checks:

  * that `neura check` accepts a declaration of n names, a multiple
    assignment of n locals, of n elements of a list, of n fields of one
    object and of a field of each of n objects (each checked for nil), and
    rejects n distinct places followed by a repeated one (E0598), at n =
    2,000 and 8,000, and that the larger takes less than eight times as
    long as the smaller: linear work takes about four times as long, and
    comparing each place with every other about sixteen. Each size runs
    twice and its faster run counts. The 8,000 places (4,000 fields and
    objects, whose programs pass the image size limit at 8,000 even without
    the statement) are also built without the optimizer and run, to the
    expected output, which holds a checksum of every place's value, and 200
    are built with it. (The
    optimizer's common-subexpression pass takes time that grows faster than
    the square of the count when many definitions are followed by as many
    stores, the shape one long multiple assignment lowers to; stores written
    one per statement do not grow so. It is not run on the large ones.);
  * that n retired listed destructurings (E0224 at each) are rewritten by
    `neura check --fix`, after which the file checks clean, with the same
    growth bound, and runs to the output the retired form meant: a
    checksum of every name's value and the names' types, whose order
    alternates, so a fix that swapped them would compile but print
    otherwise;
  * that a value, a place and a type nested ten levels past the syntax
    limit in either form end with E0809, and nested just within it with an
    ordinary exit status (E0810 where lowering's own nesting ends first),
    from `neura check` and `neura fmt --check`; and that 10,000 file-level
    declarations of two names, each initialized from the next, end with
    E0810;
  * that every prefix of a program holding each form, cut at each token,
    ends `neura check` and `neura fmt --check` with an ordinary exit status:
    never a crash or a hang.

Usage: multiple-assignment-scale.py <neura>
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

NEURA = Path(sys.argv[1]).resolve()
TIMEOUT = 300 * int(os.environ.get("NEURA_TEST_TIMEOUT_SCALE", "1"))
BASE_ENV = dict(os.environ) if os.name == "nt" else {"PATH": "/usr/bin:/bin"}
SMALL, LARGE = 2000, 8000
HEAD = "import Std.Io.Console as console;\nimport Std.Program as program;\n"


def run(*arguments: object, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run([str(NEURA), *map(str, arguments)], capture_output=True, encoding="utf-8",
                          timeout=TIMEOUT, cwd=cwd, env={**BASE_ENV, "NEURA_GPU": "off"})


def entry(body: str, before: str = "") -> str:
    return (HEAD + before + "let Main = module:program.Entry (\n"
            "    export override let main = func(args: string[]) -> program.ExitCode {\n"
            + body + "        return program.ExitCode.Ok;\n    };\n);\n")


def checksum(places: list[str]) -> str:
    """Statements that print the first and last place and a checksum of every
    place, each weighed by its position (checksum_of gives the value), fifty
    places to a statement."""
    lines = ["        let sum: int64 = 0;\n"]
    terms = [f"({place} as int64) * {i + 1}" for i, place in enumerate(places)]
    lines.extend(f"        sum += {' + '.join(terms[at:at + 50])};\n" for at in range(0, len(terms), 50))
    lines.append(f"        console.print_line($\"{{{places[0]}}} {{{places[-1]}}} {{sum}}\");\n")
    return "".join(lines)


def checksum_of(values: list[int]) -> str:
    return f"{values[0]} {values[-1]} {sum(value * (i + 1) for i, value in enumerate(values))}\n"


def declaration(n: int) -> str:
    names = ", ".join(f"v{i}" for i in range(n))
    values = ", ".join(str(i) for i in range(n))
    return entry(f"        let {names} = {values};\n" + checksum([f"v{i}" for i in range(n)]))


def locals_swap(n: int) -> str:
    body = "".join(f"        let v{i} = {i};\n" for i in range(n))
    places = ", ".join(f"v{i}" for i in range(n))
    values = ", ".join(f"v{n - 1 - i}" for i in range(n))
    return entry(body + f"        {places} = {values};\n" + checksum([f"v{i}" for i in range(n)]))


def elements(n: int) -> str:
    places = ", ".join(f"xs[{i}]" for i in range(n))
    values = ", ".join(f"xs[{n - 1 - i}]" for i in range(n))
    return entry(f"        let xs: int[list] = new;\n        for (let i = 0; i < {n}; i++) {{\n            xs.append(i);\n"
                 f"        }}\n        {places} = {values};\n        let sum: int64 = 0;\n"
                 f"        for (let i = 0; i < {n}; i++) {{\n            sum += (xs[i] as int64) * ((i + 1) as int64);\n"
                 f"        }}\n        console.print_line($\"{{xs[0]}} {{xs[{n - 1}]}} {{sum}}\");\n")


def fields(n: int) -> str:
    declared = "".join(f"    export let f{i}: int = {i};\n" for i in range(n))
    places = ", ".join(f"r.f{i}" for i in range(n))
    values = ", ".join(f"r.f{n - 1 - i}" for i in range(n))
    return entry(f"        let r: Record = new;\n        {places} = {values};\n" +
                 checksum([f"r.f{i}" for i in range(n)]),
                 "let Record = class (\n" + declared + ");\n")


def objects(n: int) -> str:
    made = "".join(f"        let o{i}: Record = new;\n" for i in range(n))
    places = ", ".join(f"o{i}.v" for i in range(n))
    values = ", ".join(str(n - 1 - i) for i in range(n))
    return entry(made + f"        {places} = {values};\n" + checksum([f"o{i}.v" for i in range(n)]),
                 "let Record = class (\n    export let v: int = 0;\n);\n")


def repeated(n: int) -> str:
    body = "".join(f"        let v{i} = {i};\n" for i in range(n))
    places = ", ".join(f"v{i}" for i in range(n))
    values = ", ".join("0" for _ in range(n + 1))
    return entry(body + f"        {places}, v0 = {values};\n")


def retired_types(i: int) -> tuple[str, str]:
    """The annotation of the i-th retired destructuring: the order of the two
    types alternates, so a fix that swapped them would still compile."""
    return ("int32", "int64") if i % 2 == 0 else ("int64", "int32")


def retired(n: int) -> str:
    """n retired listed destructurings, then a checksum of every name's value
    and the type of each name of the first two and the last."""
    lines = []
    for i in range(n):
        first, second = retired_types(i)
        lines.append(f"        let (a{i}, b{i}): ({first}, {second}) = {i}, {i + 100_000};\n")
    lines.append("        let sum: int64 = 0;\n")
    lines.extend(f"        sum += (a{i} as int64) * 3 + (b{i} as int64);\n" for i in range(n))
    shown = " ".join(f"{{typeof(a{i}).name}} {{typeof(b{i}).name}}" for i in (0, 1, n - 1))
    lines.append(f"        console.print_line($\"{{sum}} {shown}\");\n")
    return entry("".join(lines))


def retired_output(n: int) -> str:
    """The output of retired(n) under the meaning the listed form had before
    it was retired: each name takes its own value, with its annotated type."""
    total = sum(3 * i + i + 100_000 for i in range(n))
    shown = " ".join(" ".join(retired_types(i)) for i in (0, 1, n - 1))
    return f"{total} {shown}\n"


def timed(problems: list[str], name: str, make, check, after=None) -> None:
    durations = {}
    with tempfile.TemporaryDirectory() as scratch:
        for n in (SMALL, LARGE):
            best = None
            for _ in range(2):
                source = Path(scratch) / f"{name}-{n}.nra"
                source.write_text(make(n), encoding="utf-8")
                start = time.perf_counter()
                problem = check(source, n)
                elapsed = time.perf_counter() - start
                if not problem and after:
                    problem = after(source, n)
                if problem:
                    problems.append(f"{name} at {n}: {problem}")
                    return
                best = elapsed if best is None else min(best, elapsed)
            durations[n] = best
    ratio = durations[LARGE] / max(durations[SMALL], 1e-3)
    print(f"{name}: {durations[SMALL]:.2f}s at {SMALL}, {durations[LARGE]:.2f}s at {LARGE}, ratio {ratio:.1f}")
    if ratio >= 8:
        problems.append(f"{name}: {LARGE} sites take {ratio:.1f} times as long as {SMALL}")


def accepts(source: Path, n: int) -> str | None:
    result = run("check", source)
    return None if result.returncode == 0 else f"check failed: {result.stderr[-2000:]}"


def rejects_e0598(source: Path, n: int) -> str | None:
    result = run("check", source)
    if result.returncode != 1 or result.stderr.count("error[E0598]") != 1:
        return f"expected one E0598, got status {result.returncode}: {result.stderr[-2000:]}"
    return None


def fixes_e0224(source: Path, n: int) -> str | None:
    first = run("check", source)
    if first.returncode != 1 or "error[E0224]" not in first.stderr:
        return f"expected E0224: {first.stderr[-2000:]}"
    fixed = run("check", "--fix", source)
    after = run("check", source)
    if after.returncode != 0:
        return f"the fixed file does not check ({fixed.returncode}): {after.stderr[-2000:]}"
    if "let (" in source.read_text(encoding="utf-8"):
        return "a listed destructuring is left after the fix"
    return None


def fixed_e0224_runs(source: Path, n: int) -> str | None:
    """The fixed program prints what the retired one meant (not timed)."""
    image = source.with_suffix(".nvr")
    built = run("build", "--no-optimize", source, "-o", image)
    if built.returncode != 0:
        return f"the fixed file does not build: {built.stderr[-2000:]}"
    result = run("run", image)
    if result.returncode != 0 or result.stdout != retired_output(n):
        return f"the fixed file prints {result.stdout!r}, not {retired_output(n)!r}"
    return None


def runs(problems: list[str], name: str, source_text: str, expected: str, *flags: str) -> None:
    with tempfile.TemporaryDirectory() as scratch:
        source = Path(scratch) / f"{name}.nra"
        source.write_text(source_text, encoding="utf-8")
        image = Path(scratch) / f"{name}.nvr"
        built = run("build", *flags, source, "-o", image)
        if built.returncode != 0:
            problems.append(f"{name}: build failed: {built.stderr[-2000:]}")
            return
        result = run("run", image)
        if result.returncode != 0 or result.stdout != expected:
            problems.append(f"{name}: run gave {result.returncode} {result.stdout!r}, expected {expected!r}")


def nested(problems: list[str]) -> None:
    def shapes(depth: int) -> dict[str, str]:
        return {
            "value": entry(f"        let a = 0;\n        let b = 0;\n        a, b = 1, {'(' * depth}2{')' * depth};\n"),
            "place": entry(f"        let a = 0;\n        let b = 0;\n        a, {'(' * depth}b{')' * depth} = 1, 2;\n"),
            "declared value": entry(f"        let a, b = 1, {'(' * depth}2{')' * depth};\n"),
            "declared type": entry(f"        let a: {'(' * depth}int{',)' * depth}, b = 1, 2;\n"),
        }
    with tempfile.TemporaryDirectory() as scratch:
        source = Path(scratch) / "nested.nra"
        for depth, past in ((4096 + 10, True), (4000, False)):
            for name, text in shapes(depth).items():
                source.write_text(text, encoding="utf-8")
                for command in (["check"], ["fmt", "--check"]):
                    result = run(*command, source)
                    wrong = result.returncode not in (0, 1) or "internal" in result.stderr.lower()
                    if command == ["check"] and past and "E0809" not in result.stderr:
                        wrong = True
                    if wrong:
                        problems.append(f"{name} nested {depth} deep, {' '.join(command)}: status "
                                        f"{result.returncode}: {result.stderr[-1000:]}")
        chain = "".join(f"let a{i}, b{i} = a{i + 1}, 0;\n" for i in range(10_000)) + "let a10000, b10000 = 1, 0;\n"
        source.write_text(entry("", chain), encoding="utf-8")
        result = run("check", source)
        if result.returncode != 1 or "E0810" not in result.stderr:
            problems.append(f"a chain of 10,000 declarations: status {result.returncode}: {result.stderr[-1000:]}")


# The retired listed form is spelled with two blanks after `let`, which
# scripts/migrate.py does not rewrite, so that its prefixes stay covered.
PREFIX_PROGRAM = """let Point = class (
    export let x: int = 0;
);
let width, height: int = 640, 480;
let f = func(xs: int[list], p: Point) -> int {
    last a, b: int;
    let  (c, d) = 1, 2;
    a, b = xs[0], p.x;
    xs[a], p.x, _ = b, c, d;
    return a + b;
};
"""


def prefixes(problems: list[str]) -> None:
    cuts = [match.end() for match in re.finditer(r"\w+|[^\w\s]", PREFIX_PROGRAM)]
    with tempfile.TemporaryDirectory() as scratch:
        source = Path(scratch) / "prefix.nra"
        for cut in [0, *cuts]:
            source.write_text(PREFIX_PROGRAM[:cut], encoding="utf-8")
            for command in (["check"], ["fmt", "--check"]):
                try:
                    result = run(*command, source)
                except subprocess.TimeoutExpired:
                    problems.append(f"prefix of {cut} characters, {' '.join(command)}: timed out")
                    continue
                if result.returncode not in (0, 1) or "internal" in result.stderr.lower():
                    problems.append(f"prefix of {cut} characters, {' '.join(command)}: status {result.returncode}: "
                                    f"{result.stderr[-1000:]}")
    print(f"prefixes: {len(cuts) + 1} cuts")


def main() -> int:
    problems: list[str] = []
    timed(problems, "declaration", declaration, accepts)
    timed(problems, "locals", locals_swap, accepts)
    timed(problems, "elements", elements, accepts)
    timed(problems, "fields", fields, accepts)
    timed(problems, "objects", objects, accepts)
    timed(problems, "repeated", repeated, rejects_e0598)
    timed(problems, "retired", retired, fixes_e0224, fixed_e0224_runs)
    for n, flags in ((LARGE, ("--no-optimize",)), (200, ())):
        ascending, descending = list(range(n)), list(reversed(range(n)))
        runs(problems, "declaration-run", declaration(n), checksum_of(ascending), *flags)
        runs(problems, "locals-run", locals_swap(n), checksum_of(descending), *flags)
        runs(problems, "elements-run", elements(n), checksum_of(descending), *flags)
        # A program that declares 8,000 fields or objects and reads each in
        # the checksum makes an image past the 256 MB limit even without the
        # statement, so these two run at half the count.
        half = n // 2 if n == LARGE else n
        halved = list(reversed(range(half)))
        runs(problems, "fields-run", fields(half), checksum_of(halved), *flags)
        runs(problems, "objects-run", objects(half), checksum_of(halved), *flags)
    nested(problems)
    prefixes(problems)
    for problem in problems:
        print("FAIL:", problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
