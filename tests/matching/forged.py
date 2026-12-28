#!/usr/bin/env python3
"""A match with no `_` arm, given a value no arm matches, traps with a reason.

`pick` matches an `int8` with one literal arm for each of its 256 values, so
the compiler accepts it without `_`. The test forges the `.nir` module: it
rewrites the literal text `100` to `101` at each place it occurs, one place
at a time. Rewriting the arm `100` leaves 100 matched by no arm, and the
program, given 100, must then trap with `no match arm matches the value` at
every tier, with native code on and off, optimized and not, instead of
running an arm. A forged module that the linker refuses (a library body) or
that still prints 100 (another literal) is skipped, and at least one forged
module must trap.

A match on an enum without `_` tests the tag of each arm's variant, the last
arm's included. The second program matches a payload enum `E` whose variant
`A` holds a `uint32` and whose variant `S` holds another payload enum
`Shape`: their payload words share one slot. The test rewrites the tag `2`
that the arm `E.A` compares with to `9`. A forged module in which an `E.A`
value then reaches no arm must trap with the same reason, instead of running
the last arm, which would read the `uint32` as the tag of a `Shape`.

The verifier also requires each payload projection to sit in a region that
a test of its variant's tag selects, so a forged module in which an arm
projects a payload under a test of another tag is refused (E0706) before it
runs. Each of the enum programs must have at least one such refusal, and no
forged module may print anything but the clean output or the trap.

Each constant that a rewrite above showed to matter (the image trapped, or
the verifier refused a projection) is then respelled at the same place with
its value kept: `0` as `00` and `-0`, `1` as `01`, `2` as `02`, `100` as
`0100`. A NeuraIR constant is read by its value, never by its spelling
(src/ir-optimization/integer_folding.hpp, integer_constant), so each
respelled module must build, optimized and not, and print in every mode
exactly what the clean module prints. Two more cases find such places: the
`0` constants of the fast program, and the tags of a match on a `Box?`
(`nil`, a guarded `Some(x)` and `Some(x)`). A `Box?` is one word after
specialization; a forged tag there must trap or be refused, never let the
absent value reach a present arm.

The last program matches classes: a Square reaches a match whose first arm
is `c: Circle` and whose last, `t: Shape`, matches every Shape and needs no
test. Its image is forged instead of its module: each class test is made a
test of another class. A Square that reaches the Circle arm must then trap
on the arm's class cast (`invalid class cast`) at every tier, as the cast is
checked at run time; a cast forged to another class is refused by the
assembler, whose image check types each cast's result.

A forged arm index is accepted artifact behaviour: the general program's
module has each `1` rewritten to `9`, and where the stored index of the arm
that matched becomes 9 the last arm runs and traps on reading its binding,
which no test stored (`read of an uninitialized frame slot`, at that read),
with the same text in every mode, optimized and not.

Usage: forged.py <neura>
"""
from __future__ import annotations

import concurrent.futures
import platform
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ARMS = "".join(f"    {i} => v as int,\n" for i in range(-128, 128))
PROGRAM = f'''import Std.Io.Console as console;
import Std.Program as program;

const pick = func(v: int8) -> int => match (v) {{
{ARMS}}};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let value = (args.length + 99 + 1) as int8;
        console.print_line(pick(value).to_string());
        return program.ExitCode.Ok;
    }};
);
'''
ENUM_PROGRAM = '''import Std.Io.Console as console;
import Std.Program as program;
const Color = enum (Red, Green, Blue);
const Shape = enum (Circle(int), Square(string));
const E = enum (B(Color), S(Shape), A(uint32));
const name = func(c: Color) -> string => match (c) {
    Color.Red => "red",
    Color.Green => "green",
    Color.Blue => "blue",
};
const shape = func(s: Shape) -> string => match (s) {
    Shape.Circle(r) => "circle",
    Shape.Square(side) => "square [" + side + "]",
};
const show = func(e: E) -> string => match (e) {
    E.A(n) => "a " + n.to_string(),
    E.B(c) => name(c),
    E.S(s) => shape(s),
};
export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(show(E.A((args.length + 7) as uint32)));
        return program.ExitCode.Ok;
    };
);
'''

# Two more: a match whose arms test every variant of a payload enum, and the
# same with a guarded arm, which lowers to the general match. Rewriting the
# tag 1 makes the arm E.B project a payload under a test of another tag.
FAST_PROGRAM = '''import Std.Io.Console as console;
import Std.Program as program;

const E = enum (A(int), B(string), C(int));

const pick = func(e: E) -> string => match (e) {
    E.A(n) => "a" + n.to_string(),
    E.B(s) => "b" + s,
    E.C(b) => "c" + b.to_string(),
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        const e = if (args.length == 0) E.B("hello") else E.A(3);
        console.println("{}", pick(e));
        return program.ExitCode.Ok;
    };
);
'''
GENERAL_PROGRAM = '''import Std.Io.Console as console;
import Std.Program as program;

const E = enum (A(int), B(string), C(int));

const pick = func(e: E) -> string => match (e) {
    E.A(n) if n > 100 => "big",
    E.A(n) => "a" + n.to_string(),
    E.B(s) => "b" + s,
    E.C(b) => "c" + b.to_string(),
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        const e = if (args.length == 0) E.C(5) else E.A(3);
        console.println("{}", pick(e));
        return program.ExitCode.Ok;
    };
);
'''

# A match on an optional class reference, one word after specialization.
OPTIONAL_PROGRAM = '''import Std.Io.Console as console;
import Std.Program as program;
import * from Std.Core.Optional;
let Box = class ( export let size: int = 2; );
const pick = func(b: Box?, n: int) -> string => match (b) {
    nil => "none",
    Optional.Some(x) if x.size > n => "big " + x.size.to_string(),
    Optional.Some(x) => "box " + x.size.to_string(),
};
export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        const none: Box? = nil;
        const box: Box? = new Box();
        console.println("{} {} {}", pick(none, 1), pick(box, 1), pick(box, args.length + 5));
        return program.ExitCode.Ok;
    };
);
'''

# What a forged optional program may do: trap, or print `none` for the
# absent Box (its first call); never let it reach a present arm. A forged
# constant that is not a tag (`pick(box, 1)`, the arm index) may change the
# rest of the line.
def absent_stays_absent(result: subprocess.CompletedProcess) -> bool:
    return result.returncode != 0 and not result.stdout or result.stdout.split()[:1] == ["none"]


# Each program, the literal text rewritten, its replacement, what the
# program prints when the rewrite leaves every value an arm, whether the
# verifier must refuse a projection outside a test of its tag, and what a
# changed image may do (None: trap with REASON).
CASES = [
    ("literals", PROGRAM, b"100", b"101", "100\n", False, None),
    ("enum", ENUM_PROGRAM, b"2", b"9", "a 7\n", True, None),
    ("fast", FAST_PROGRAM, b"1", b"9", "bhello\n", True, None),
    ("general", GENERAL_PROGRAM, b"1", b"2", "c5\n", True, None),
    # `args.length == 0` becomes `== 9`, which picks E.A(3): any output.
    ("fast-zero", FAST_PROGRAM, b"0", b"9", "bhello\n", False, lambda result: True),
    ("optional-zero", OPTIONAL_PROGRAM, b"0", b"9", "none big 2 box 2\n", False, absent_stays_absent),
    ("optional-one", OPTIONAL_PROGRAM, b"1", b"9", "none big 2 box 2\n", False, absent_stays_absent),
]
# Other spellings of each rewritten constant's value.
RESPELLINGS = {b"0": [b"00", b"-0"], b"1": [b"01"], b"2": [b"02"], b"100": [b"0100"]}
# The verifier's refusal of a payload projected outside a test of its tag,
# and the variant of each program that the forged test leaves projected.
PROJECTION = "enum projection of"
VARIANTS = {"enum": "A", "fast": "B", "general": "B", "fast-zero": "A"}

# A class pattern: a Square reaches `show`, whose first arm is Circle and
# whose second, `t: Shape`, matches every Shape without a test.
CLASS_PROGRAM = '''import Std.Io.Console as console;
import Std.Program as program;
let Shape = class ( export let sides: int = 0; );
let Circle = class : Shape ( export let radius: int = 5; );
let Square = class : Shape ( export let label: string = "sq"; );
const show = func(s: Shape) -> string => match (s) {
    c: Circle => "circle " + c.radius.to_string(),
    t: Shape => "shape " + t.sides.to_string(),
};
export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        const s: Shape = if (args.length == 0) new Square() else new Circle();
        console.println("{}", show(s));
        return program.ExitCode.Ok;
    };
);
'''
CAST_TRAP = "invalid class cast"

REASON = "no match arm matches the value"
MODES = [[], ["--tier=0"], ["--tier=1"], ["--tier=2"], ["--jit=off"]]
# Native code where the JIT is built.
if sys.platform == "linux" and platform.machine() in ("x86_64", "amd64"):
    MODES.append(["--jit=on"])


def run(neura: str, *arguments: str) -> subprocess.CompletedProcess:
    return subprocess.run([neura, *arguments], capture_output=True, text=True, timeout=300)


def forge_offset(neura: str, directory: Path, name: str, data: bytes, offset: int, before: bytes, after: bytes,
                 clean: str, check=None) -> tuple[int, int, list[str]]:
    """Builds and runs the module forged at `offset`: (images trapped or
    changed, modules refused by the projection rule, problems). Without
    `check`, a changed image must trap with REASON in every mode; with it,
    `check(result)` says what each run may do."""
    forged = directory / f"{name}-{offset}-{after.decode()}.nir"
    forged.write_bytes(data[:offset] + len(after).to_bytes(4, "little") + after + data[offset + 4 + len(before):])
    trapped = refused = 0
    problems: list[str] = []
    for flags in ([], ["--no-optimize"]):
        image = directory / f"{name}-{offset}{''.join(flags)}.nvr"
        result = run(neura, "build", *flags, str(forged), "-o", str(image))
        if result.returncode != 0:
            refused += f"{PROJECTION} %" in result.stderr and f" '{VARIANTS.get(name)}' " in result.stderr
            break
        first = run(neura, "run", str(image))
        if first.returncode == 0 and first.stdout == clean:
            break
        trapped += 1
        for mode in MODES:
            result = run(neura, "run", *mode, str(image))
            if not check(result) if check else result.returncode == 0 or REASON not in result.stderr or result.stdout:
                problems.append(f"{name} offset {offset} {flags} {mode}: exited {result.returncode}, "
                                f"printed {result.stdout!r}: {result.stderr[-300:]}")
    return trapped, refused, problems


def respell_offset(neura: str, directory: Path, name: str, data: bytes, offset: int, before: bytes, after: bytes,
                   clean: str) -> list[str]:
    """Builds and runs the module whose constant at `offset` is respelled
    with its value kept: it must build, optimized and not, and print the
    clean output in every mode. Returns the problems."""
    forged = directory / f"{name}-{offset}-{after.decode()}.nir"
    forged.write_bytes(data[:offset] + len(after).to_bytes(4, "little") + after + data[offset + 4 + len(before):])
    problems: list[str] = []
    for flags in ([], ["--no-optimize"]):
        image = forged.with_name(f"{forged.stem}{''.join(flags)}.nvr")
        result = run(neura, "build", *flags, str(forged), "-o", str(image))
        if result.returncode != 0:
            problems.append(f"{name} {before!r} respelled {after!r} at {offset} {flags}: refused: {result.stderr[-300:]}")
            continue
        for mode in [[]] + MODES:
            result = run(neura, "run", *mode, str(image))
            if result.returncode != 0 or result.stdout != clean:
                problems.append(f"{name} {before!r} respelled {after!r} at {offset} {flags} {mode}: exited "
                                f"{result.returncode}, printed {result.stdout!r}: {result.stderr[-300:]}")
    return problems


def forge_classes(neura: str, directory: Path) -> tuple[int, list[str]]:
    """Forges the image of CLASS_PROGRAM: each class test made a test of
    another class that the image casts to. The Square then reaches the
    Circle arm, and its cast must trap at every tier; a forged cast is
    refused by the assembler or traps too. Returns (traps, problems)."""
    source = directory / "classes.nra"
    source.write_text(CLASS_PROGRAM, encoding="utf-8")
    image = directory / "classes.nvr"
    listing = directory / "classes.nvra"
    for arguments in (["build", str(source), "-o", str(image)], ["disassemble", str(image), "-o", str(listing)]):
        if (result := run(neura, *arguments)).returncode != 0:
            return 0, [f"classes: {' '.join(arguments[:1])}: {result.stderr}"]
    text = listing.read_text(encoding="utf-8")
    tests = list(re.finditer(r"class-is immediate (\d+) ", text))
    casts = list(re.finditer(r"class-cast immediate (\d+) ", text))
    classes = sorted({int(item.group(1)) for item in tests + casts})
    traps = 0
    problems: list[str] = []
    for item in tests + casts:
        for other in classes:
            if other == int(item.group(1)):
                continue
            kind = item.group(0).split()[0]
            forged = directory / f"classes-{item.start()}-{other}.nvra"
            forged.write_text(text[:item.start()] + f"{kind} immediate {other} " + text[item.end():], encoding="utf-8")
            forged_image = forged.with_suffix(".nvr")
            if run(neura, "assemble", str(forged), "-o", str(forged_image)).returncode != 0:
                continue
            for mode in [[]] + MODES:
                result = run(neura, "run", *mode, str(forged_image))
                if result.returncode == 0 and result.stdout == "shape 0\n":
                    break
                if result.returncode == 0 or CAST_TRAP not in result.stderr or result.stdout:
                    problems.append(f"classes {kind} {other} {mode}: exited {result.returncode}, "
                                    f"printed {result.stdout!r}: {result.stderr[-300:]}")
                elif mode == []:
                    traps += 1
    if not traps:
        problems.append("classes: no forged image took a Square to the Circle arm")
    return traps, problems


# A forged arm index (accepted artifact behaviour, lead ruling 12-10): the
# general match stores the selected arm's index, and an index that names no
# arm and is not the "no arm" sentinel selects the last arm. GENERAL_PROGRAM
# given an argument picks `E.A(3)`, the second arm (index 1); forged to 9,
# the last arm reads its binding `b`, which no test stored, and the run
# traps on the uninitialized slot at that read, the same in every mode.
ARM_INDEX_TRAP = "read of an uninitialized frame slot"
# An optimized build's join takes `b` itself, so the read is at the join; an
# unoptimized one reads it for its to_string() first.
ARM_INDEX_AT = {"optimized": "general.nra:10:15", "unoptimized": "general.nra:10:21"}


def forge_arm_index(neura: str, directory: Path) -> tuple[int, list[str]]:
    """Forges each `1` of GENERAL_PROGRAM's module to `9`. A forged image
    that traps on an uninitialized slot must trap at the last arm's read of
    `b`, with the same text in every mode, optimized and not. Returns
    (traps, problems)."""
    source = directory / "general.nra"
    module = directory / "arm-index.nir"
    source.write_text(GENERAL_PROGRAM, encoding="utf-8")
    if (result := run(neura, "emit-ir", str(source), "-o", str(module))).returncode != 0:
        return 0, [f"arm-index: emit-ir: {result.stderr}"]
    data = module.read_bytes()
    literal = (1).to_bytes(4, "little") + b"1"

    def forge(offset: int) -> tuple[int, list[str]]:
        forged = directory / f"arm-index-{offset}.nir"
        forged.write_bytes(data[:offset] + (1).to_bytes(4, "little") + b"9" + data[offset + len(literal):])
        traps = 0
        problems: list[str] = []
        for flags in ([], ["--no-optimize"]):
            image = directory / f"arm-index-{offset}{''.join(flags)}.nvr"
            if run(neura, "build", *flags, str(forged), "-o", str(image)).returncode != 0:
                return 0, []
            first = run(neura, "run", str(image), "--", "x")
            if ARM_INDEX_TRAP not in first.stderr:
                return 0, []
            reason = first.stderr.strip().rsplit(": ", 3)[-3:]
            at = ARM_INDEX_AT["unoptimized" if flags else "optimized"]
            if not first.stderr.rstrip().endswith(at) or first.stdout or first.returncode == 0:
                problems.append(f"arm-index offset {offset} {flags}: exited {first.returncode}, "
                                f"printed {first.stdout!r}: {first.stderr[-300:]}")
            for mode in MODES:
                result = run(neura, "run", *mode, str(image), "--", "x")
                if result.returncode != first.returncode or result.stdout or \
                        result.stderr.strip().rsplit(": ", 3)[-3:] != reason:
                    problems.append(f"arm-index offset {offset} {flags} {mode}: exited {result.returncode}, "
                                    f"printed {result.stdout!r}: {result.stderr[-300:]}")
            traps += 1
        return traps, problems

    offsets = [match.start() for match in re.finditer(re.escape(literal), data)]
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        results = list(pool.map(forge, offsets))
    traps = sum(item[0] for item in results)
    problems = [problem for item in results for problem in item[1]]
    if not traps:
        problems.append("arm-index: no forged arm index reached the last arm")
    return traps, problems


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    neura = sys.argv[1]
    problems: list[str] = []
    trapped = refused = respelled = 0
    with tempfile.TemporaryDirectory() as scratch:
        directory = Path(scratch)
        for name, program, before, after, clean, projections, check in CASES:
            source = directory / f"{name}.nra"
            source.write_text(program, encoding="utf-8")
            module = directory / f"{name}.nir"
            result = run(neura, "emit-ir", str(source), "-o", str(module))
            if result.returncode != 0:
                print(f"FAIL: {name}: emit-ir: {result.stderr}")
                return 1
            data = module.read_bytes()
            # A text field is a u32 length and its bytes.
            literal = len(before).to_bytes(4, "little") + before
            offsets = [match.start() for match in re.finditer(re.escape(literal), data)]
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                results = list(pool.map(lambda offset: forge_offset(neura, directory, name, data, offset, before,
                                                                    after, clean, check), offsets))
            found = sum(item[0] for item in results)
            stopped = sum(item[1] for item in results)
            for item in results:
                problems.extend(item[2])
            if not found and not stopped:
                problems.append(f"{name}: no forged module was refused or brought a value that no arm matches")
            if projections and not stopped:
                problems.append(f"{name}: the verifier refused no projection outside a test of its tag")
            # The places whose constant mattered, respelled with its value.
            places = [offset for offset, item in zip(offsets, results) if item[0] or item[1]]
            jobs = [(offset, spelling) for offset in places for spelling in RESPELLINGS[before]]
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                for found_problems in pool.map(lambda job: respell_offset(neura, directory, name, data, job[0], before,
                                                                          job[1], clean), jobs):
                    problems.extend(found_problems)
            respelled += len(jobs)
            trapped += found
            refused += stopped
        traps, found_problems = forge_classes(neura, directory)
        problems.extend(found_problems)
        arm_traps, found_problems = forge_arm_index(neura, directory)
        problems.extend(found_problems)
    for problem in problems:
        print(f"FAIL: {problem}")
    print(f"{trapped} forged images trapped, {refused} forged modules refused, "
          f"{traps} forged class tests trapped, {arm_traps} forged arm indexes trapped alike in every mode, "
          f"{respelled} respelled constants kept their value")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
