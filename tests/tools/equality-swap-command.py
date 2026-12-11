#!/usr/bin/env python3
"""`neura check --swap-equality` (docs/lang/Neura0.3.1.md, Equality).

The one-shot migration of a 0.3.0 file: every comparison of class or
interface references, optionals of them included, has its operator swapped
(`==` and `===`, `!=` and `!==`), so that it keeps its meaning, and the file
gets the marker line. Values, `nil` tests with `==` and laws keep their
text; `x === nil` on a reference becomes `x == nil`, the same test. The
program is typed with the equality of 0.3.0 in its files without the marker,
so an owner compared with `==` (E0466 now) is swapped too, and a value
compared with `===` (E0597 now) is left to `check --fix`. A file with the
marker is 0.3.1 code: it is left as it is, a second run swaps nothing, and a
project migrated in part, a marked file importing an unmarked one or the
reverse, finishes. A program that does not check with that typing stops the
run, as a file swapped by hand without the marker does where 0.3.0 rejects
it; then nothing is written. `--dry-run` lists the swaps and writes nothing.
`==` on a type parameter bounded by a class is listed for a hand, with
status 1.

Each swapped program is also run before and after, through the 0.3.0 text
read by this compiler's swapped meaning: the output of the migrated file
is the output the 0.3.0 file was written to give.

Usage: equality-swap-command.py <neura>
"""

from pathlib import Path
import subprocess
import sys
import tempfile

NEURA = Path(sys.argv[1]).resolve()
MARKER = "// neura: equality 0.3.1\n"

# Written for 0.3.0: `==` on Key is identity and `===` calls `equals`.
OLD = """import Std.Io.Console as console;
import Std.Program as program;

let Key = class (export id: int) (
    export override let equals = func(other: class) -> bool => other is Key && (other as Key).id == id;
);

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let a = new Key(1);
        let b = new Key(1);
        let none: Key? = nil;
        let some: Key? = b;
        let n = 3;
        console.print_line($"{a == b} {a === b} {a != b} {a !== b}");
        console.print_line($"{none === nil} {some !== nil} {none == nil} {some === a} {some == a}");
        console.print_line($"{n == 3} {n != 4}");
        return program.ExitCode.Ok;
    };
);
"""

# The same program as 0.3.1 reads it, written by hand: the expected result.
NEW = MARKER + """import Std.Io.Console as console;
import Std.Program as program;

let Key = class (export id: int) (
    export override let equals = func(other: class) -> bool => other is Key && (other as Key).id == id;
);

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let a = new Key(1);
        let b = new Key(1);
        let none: Key? = nil;
        let some: Key? = b;
        let n = 3;
        console.print_line($"{a === b} {a == b} {a !== b} {a != b}");
        console.print_line($"{none == nil} {some != nil} {none == nil} {some == a} {some === a}");
        console.print_line($"{n == 3} {n != 4}");
        return program.ExitCode.Ok;
    };
);
"""

# 0.3.0's identity, in the order of the first line: false true true false.
OUTPUT = "false true true false\ntrue true true true false\ntrue true\n"

BOUNDED = """let Key = class (export id: int) ( );
const same = func<T: Key>(a: T, b: T) -> bool => a == b;
const both = func(a: Key, b: Key) -> bool => a == b;
"""

BROKEN = """let Key = class (export id: int) ( );
const same = func(a: Key, b: Key) -> bool => a == b;
const wrong = func(a: int) -> bool => a;
"""

# Owners compared with `==`: identity in 0.3.0, E0466 in 0.3.1 until swapped.
OWNERS = """import * from Std.Core.Pointer;
let Point = class (export let x: int64 = 0; );
const same = func(first: UniquePointer<Point>, second: UniquePointer<Point>) -> bool => first == second;
const other = func(first: UniquePointer<Point>?, second: UniquePointer<Point>) -> bool => first != second;
"""

# Swapped by hand and not marked: 0.3.0 reads `===` on owners as `equals`,
# which would copy an owner (E0466), so the run stops and names the marker.
BY_HAND = OWNERS.replace("first == second", "first === second").replace("first != second", "first !== second")

# A value compared with `===`: `equals` in 0.3.0, E0597 in 0.3.1, which
# `check --fix` rewrites; the class comparison beside it is swapped.
VALUES = """let Key = class (export id: int) ( );
const both = func(a: Key, b: Key, n: int) -> bool => a == b && n === 3;
"""

# Two files: keys.nra declares Keys, main.nra imports it.
KEYS_OLD = """let Keys = module (
    export let Key = class (export id: int) (
        export override let equals = func(other: class) -> bool => other is Key && (other as Key).id == id;
    );
    export let same = func(a: Key, b: Key) -> bool => a == b;
    export let equal = func(a: Key, b: Key) -> bool => a === b;
);
"""
KEYS_NEW = MARKER + KEYS_OLD.replace("a == b;", "a @@ b;").replace("a === b;", "a == b;").replace("a @@ b;", "a === b;")
APP_OLD = """import Std.Io.Console as console;
import Std.Program as program;
import Keys as keys;

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let a = new keys.Key(1);
        let b = new keys.Key(1);
        console.print_line($"{keys.same(a, b)} {keys.equal(a, b)} {a == b} {a === b}");
        return program.ExitCode.Ok;
    };
);
"""
APP_NEW = MARKER + APP_OLD.replace("{a == b} {a === b}", "{a === b} {a == b}")
APP_OUTPUT = "false true false true\n"

failures = 0


def check(condition: bool, what: str) -> None:
    global failures
    if not condition:
        failures += 1
        print("FAIL", what)


def neura(*args: str, cwd: Path) -> subprocess.CompletedProcess:
    return subprocess.run([str(NEURA), *args], cwd=cwd, capture_output=True, text=True, timeout=600)


with tempfile.TemporaryDirectory() as temporary:
    root = Path(temporary)
    main = root / "main.nra"

    # A dry run lists the eight swaps and writes nothing.
    main.write_text(OLD)
    dry = neura("check", "--swap-equality", "--dry-run", "main.nra", cwd=root)
    check(dry.returncode == 0, "dry run status: " + dry.stderr)
    check(dry.stdout.count("\nswap ") + dry.stdout.startswith("swap ") == 8, "dry run lists eight swaps:\n" + dry.stdout)
    check("would swap 8 operators in 1 files" in dry.stderr, "dry run summary: " + dry.stderr)
    check(main.read_text() == OLD, "a dry run writes nothing")

    # The swap: exactly the hand-written result, which prints what 0.3.0 did.
    done = neura("check", "--swap-equality", "main.nra", cwd=root)
    check(done.returncode == 0, "swap status: " + done.stderr)
    check(main.read_text() == NEW, "swapped text:\n" + main.read_text())
    built = neura("build", "main.nra", "-o", "main.nvr", cwd=root)
    check(built.returncode == 0, "build: " + built.stderr)
    run = neura("run", "main.nvr", cwd=root)
    check(run.returncode == 0 and run.stdout == OUTPUT, "swapped program output:\n" + run.stdout + run.stderr)

    # A second run finds the marker: 0.3.1 code, left as it is.
    again = neura("check", "--swap-equality", "main.nra", cwd=root)
    check(again.returncode == 0, "second run status: " + again.stderr)
    check("marked " in again.stdout and "swapped 0 operators in 0 files" in again.stderr,
          "second run:\n" + again.stdout + again.stderr)
    check(main.read_text() == NEW, "a second run writes nothing")

    # Owners compared with `==` are swapped to `===`, which checks now.
    owners = root / "owners.nra"
    owners.write_text(OWNERS)
    swapped = neura("check", "--swap-equality", "owners.nra", cwd=root)
    check(swapped.returncode == 0, "owner swap status: " + swapped.stderr)
    check(owners.read_text() == MARKER + BY_HAND, "owner swap text:\n" + owners.read_text())
    checked = neura("check", "owners.nra", cwd=root)
    check(checked.returncode == 0, "swapped owners check: " + checked.stderr)

    # The same file swapped by hand without the marker stops the run.
    by_hand = root / "by-hand.nra"
    by_hand.write_text(BY_HAND)
    refused = neura("check", "--swap-equality", "by-hand.nra", cwd=root)
    check(refused.returncode != 0 and "E0466" in refused.stderr and "migrated by hand needs that line first" in refused.stderr,
          "a file swapped by hand:\n" + refused.stderr)
    check(by_hand.read_text() == BY_HAND, "nothing is written for a file swapped by hand")

    # A value `===` is left to `check --fix` (E0597).
    values = root / "values.nra"
    values.write_text(VALUES)
    swapped = neura("check", "--swap-equality", "values.nra", cwd=root)
    check(swapped.returncode == 0, "value swap status: " + swapped.stderr)
    check(values.read_text() == MARKER + VALUES.replace("a == b", "a === b"), "value swap text:\n" + values.read_text())
    fixed = neura("check", "--fix", "values.nra", cwd=root)
    check(fixed.returncode == 0 and values.read_text() == MARKER + VALUES.replace("a == b", "a === b").replace(
        "n === 3", "n == 3"), "E0597 fix after the swap:\n" + fixed.stderr + values.read_text())

    # A project migrated in part, both ways round: the marked file is left
    # as it is, the other is swapped, and the program prints what 0.3.0 did.
    for marked, (keys_text, app_text) in (("keys", (KEYS_NEW, APP_OLD)), ("main", (KEYS_OLD, APP_NEW))):
        project = root / ("part-" + marked)
        project.mkdir()
        (project / "keys.nra").write_text(keys_text)
        (project / "main.nra").write_text(app_text)
        part = neura("check", "--swap-equality", "main.nra", "keys.nra", cwd=project)
        check(part.returncode == 0, f"part {marked} status: " + part.stderr)
        check(f"/{marked}.nra is 0.3.1 code" in part.stdout, f"part {marked} names its marked file:\n" + part.stdout)
        check((project / "keys.nra").read_text() == KEYS_NEW and (project / "main.nra").read_text() == APP_NEW,
              f"part {marked} texts:\n" + (project / "keys.nra").read_text() + (project / "main.nra").read_text())
        built = neura("build", "main.nra", "-o", "main.nvr", cwd=project)
        run = neura("run", "main.nvr", cwd=project)
        check(built.returncode == 0 and run.stdout == APP_OUTPUT, f"part {marked} output:\n" + built.stderr +
              run.stdout + run.stderr)

    # A type parameter bounded by a class is listed for a hand; the rest of
    # the file is swapped, with status 1.
    bounded = root / "bounded.nra"
    bounded.write_text(BOUNDED)
    hand = neura("check", "--swap-equality", "bounded.nra", cwd=root)
    check(hand.returncode == 1, "hand status")
    check(hand.stdout.startswith("hand ") and "bounded.nra:2:" in hand.stdout, "hand listing:\n" + hand.stdout)
    check(bounded.read_text() == MARKER + BOUNDED.replace("b: Key) -> bool => a == b", "b: Key) -> bool => a === b"),
          "hand file:\n" + bounded.read_text())

    # A program that does not check swaps nothing.
    broken = root / "broken.nra"
    broken.write_text(BROKEN)
    stopped = neura("check", "--swap-equality", "broken.nra", cwd=root)
    check(stopped.returncode == 1 and "E0403" in stopped.stderr, "a program that does not check:\n" + stopped.stderr)
    check(broken.read_text() == BROKEN, "nothing is written when the program does not check")

    # Option rules.
    mixed = neura("check", "--swap-equality", "--fix", "main.nra", cwd=root)
    check(mixed.returncode != 0 and "--swap-equality" in mixed.stderr, "--swap-equality with --fix: " + mixed.stderr)
    alone = neura("check", "--dry-run", "main.nra", cwd=root)
    check(alone.returncode != 0 and "--dry-run applies only with --fix or --swap-equality" in alone.stderr,
          "--dry-run alone: " + alone.stderr)

if failures:
    sys.exit(1)
print("ok equality-swap-command")
