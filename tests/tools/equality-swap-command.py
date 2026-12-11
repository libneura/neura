#!/usr/bin/env python3
"""`neura check --swap-equality` (docs/lang/Neura0.3.1.md, Equality).

The one-shot migration of a 0.3.0 file: every comparison of class or
interface references, optionals of them included, has its operator swapped
(`==` and `===`, `!=` and `!==`), so that it keeps its meaning, and the file
gets the marker line. Values, `nil` tests with `==` and laws keep their
text; `x === nil` on a reference becomes `x == nil`, the same test. A file
with the marker that still has a comparison to swap stops the run, and so
does a program that does not check; then nothing is written. `--dry-run`
lists the swaps and writes nothing. `==` on a type parameter bounded by a
class is listed for a hand, with status 1.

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
const wrong = func(a: int) -> bool => a === 1;
"""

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

    # A second run is refused and writes nothing.
    again = neura("check", "--swap-equality", "main.nra", cwd=root)
    check(again.returncode == 1, "second run status")
    check("refused" in again.stdout and "swapped already" in again.stdout, "second run reason:\n" + again.stdout)
    check(main.read_text() == NEW, "a refused run writes nothing")

    # A type parameter bounded by a class is listed for a hand; the rest of
    # the file is swapped, with status 1.
    bounded = root / "bounded.nra"
    bounded.write_text(BOUNDED)
    hand = neura("check", "--swap-equality", "bounded.nra", cwd=root)
    check(hand.returncode == 1, "hand status")
    check(hand.stdout.startswith("hand ") and "bounded.nra:2:" in hand.stdout, "hand listing:\n" + hand.stdout)
    check(bounded.read_text() == MARKER + BOUNDED.replace("b: Key) -> bool => a == b", "b: Key) -> bool => a === b"),
          "hand file:\n" + bounded.read_text())

    # A program that does not check swaps nothing (E0597 comes first).
    broken = root / "broken.nra"
    broken.write_text(BROKEN)
    stopped = neura("check", "--swap-equality", "broken.nra", cwd=root)
    check(stopped.returncode == 1 and "E0597" in stopped.stderr, "a program that does not check:\n" + stopped.stderr)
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
