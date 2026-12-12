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
`==` on a type parameter bounded by a class or an interface is listed for
a hand, with status 1; `===` there becomes `==` by a class bound. The
marker is the whole first line, after a byte order mark; a line that looks
like it and is not stops the run. Each line keeps its ending. A file of the
program that is not given and would change meaning is listed, status 1.
Every file is written or none (check --fix too).

Each swapped program is also run before and after, through the 0.3.0 text
read by this compiler's swapped meaning: the output of the migrated file
is the output the 0.3.0 file was written to give.

Usage: equality-swap-command.py <neura>
"""

import os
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

# A not-given file: keys.nra is imported by main.nra, has comparisons that
# change meaning and is not marked.
PART_KEYS = """let Keys = module (
    export let Key = class (export id: int) ( );
    export let same = func(a: Key, b: Key) -> bool => a == b;
    export let other = func(a: Key, b: Key) -> bool => a != b;
);
"""
PART_APP = """import Keys as keys;
const both = func(a: keys.Key, b: keys.Key) -> bool => a == b && keys.same(a, b);
"""

# Type parameters bounded by a class and by an interface: `==` and `!=`
# compared references in 0.3.0 and call `equals` now (a hand); `===` and
# `!==` called `equals` and are E0597 now: by a class bound they become
# `==` and `!=`, by an interface bound alone `check --fix` writes
# `a.equals(b)`.
TYPE_BOUNDS = """let I = interface ( let id = func -> int; );
let Key = class (export n: int) implements I (
    export let id = func -> int => n;
);
const a1 = func<T: Key>(a: T, b: T) -> bool => a == b;
const a2 = func<T: Key>(a: T, b: T) -> bool => a !== b;
const a3 = func<T: I>(a: T, b: T) -> bool => a != b;
const a4 = func<T: I>(a: T, b: T) -> bool => a === b;
"""
IDENTITY_BOUNDS = TYPE_BOUNDS.replace("a !== b;", "a != b;", 1)
HAND_KEY = ("hand {}:5:50 '==' on a type parameter bounded by the class 'Key' compared references before 0.3.1 "
            "and calls 'equals' now; to keep identity, hold the operands as 'Key' ('const left: Key = a;') and "
            "compare them with '==='\n")
HAND_I = ("hand {}:7:48 '!=' on a type parameter bounded by the interface 'I' compared a class argument's "
          "references before 0.3.1 and calls its 'equals' now; to keep identity, hold the operands as 'I' "
          "('const left: I = a;') and compare them with '!=='\n")

# The advice of the two hands, followed: identity where `equals` says equal.
BOUNDS_RUN = """import Std.Io.Console as console;
import Std.Program as program;

let I = interface ( let id = func -> int; );
let Key = class (export n: int) implements I (
    export override let equals = func(other: class) -> bool => true;
    export let id = func -> int => n;
);
const by_class = func<T: Key>(a: T, b: T) -> bool {
    const left: Key = a;
    const right: Key = b;
    return left === right;
};
const by_interface = func<T: I>(a: T, b: T) -> bool {
    const left: I = a;
    const right: I = b;
    return left !== right;
};

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let a = new Key(1);
        let b = new Key(2);
        console.print_line($"{by_class(a, b)} {by_class(a, a)} {by_interface(a, b)} {by_interface(a, a)}");
        return program.ExitCode.Ok;
    };
);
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
    check("\nhand " in hand.stdout and "bounded.nra:2:" in hand.stdout, "hand listing:\n" + hand.stdout)
    check(bounded.read_text() == MARKER + BOUNDED.replace("b: Key) -> bool => a == b", "b: Key) -> bool => a === b"),
          "hand file:\n" + bounded.read_text())

    # A program that does not check swaps nothing; an error that the reading
    # of 0.3.0 does not cause says nothing of the marker.
    broken = root / "broken.nra"
    broken.write_text(BROKEN)
    stopped = neura("check", "--swap-equality", "broken.nra", cwd=root)
    check(stopped.returncode == 1 and "E0403" in stopped.stderr, "a program that does not check:\n" + stopped.stderr)
    check("migrated by hand" not in stopped.stderr and "equality 0.3.1" not in stopped.stderr,
          "an error of its own names no marker:\n" + stopped.stderr)
    check(broken.read_text() == BROKEN, "nothing is written when the program does not check")

    # `==` on an unbounded type parameter, written for 0.3.1: read as 0.3.0
    # it is E0413, which names the marker.
    generic = root / "generic.nra"
    generic.write_text("const same = func<T>(a: T, b: T) -> bool => a == b;\n")
    stopped = neura("check", "--swap-equality", "generic.nra", cwd=root)
    check(stopped.returncode == 1 and "E0413" in stopped.stderr and "migrated by hand needs that line first" in
          stopped.stderr, "E0413 of the 0.3.0 reading:\n" + stopped.stderr)

    # Line endings: each line keeps its own, and the marker takes the ending
    # of the file's first line (LF when the file has none). Byte for byte.
    def swapped_bytes(name: str, data: bytes) -> tuple[subprocess.CompletedProcess, bytes]:
        target = root / name
        target.write_bytes(data)
        done = neura("check", "--swap-equality", name, cwd=root)
        return done, target.read_bytes()

    old_bytes, new_bytes = OLD.encode(), NEW.encode()
    done, result = swapped_bytes("crlf.nra", old_bytes.replace(b"\n", b"\r\n"))
    check(done.returncode == 0 and result == new_bytes.replace(b"\n", b"\r\n"),
          "CR LF file:\n" + done.stderr + repr(result[:80]))
    again = neura("check", "--swap-equality", "crlf.nra", cwd=root)
    check(again.returncode == 0 and "marked " in again.stdout and (root / "crlf.nra").read_bytes() == result,
          "CR LF file, second run:\n" + again.stdout + again.stderr)
    first, rest = old_bytes.split(b"\n", 1)
    done, result = swapped_bytes("mixed.nra", first + b"\n" + rest.replace(b"\n", b"\r\n"))
    new_first, new_rest = new_bytes.split(b"\n", 2)[1], new_bytes.split(b"\n", 2)[2]
    check(done.returncode == 0 and result == MARKER.encode() + new_first + b"\n" + new_rest.replace(b"\n", b"\r\n"),
          "mixed endings:\n" + done.stderr + repr(result[:80]))
    done, result = swapped_bytes("mixed2.nra", first + b"\r\n" + rest)
    check(done.returncode == 0 and result == MARKER.encode().replace(b"\n", b"\r\n") + new_first + b"\r\n" + new_rest,
          "mixed endings, CR LF first:\n" + done.stderr + repr(result[:80]))
    done, result = swapped_bytes("cr.nra", BOUNDED.replace("\n", "\r").encode())
    check(done.returncode == 1 and result == (MARKER + BOUNDED.replace("\n", "\r").replace(
        "b: Key) -> bool => a == b", "b: Key) -> bool => a === b")).encode(), "lone CR:\n" + done.stderr + repr(result))

    # A byte order mark stays first; the marker goes after it, and a file
    # that begins with it and the marker is marked.
    bom = b"\xef\xbb\xbf"
    done, result = swapped_bytes("bom.nra", bom + old_bytes)
    check(done.returncode == 0 and result == bom + new_bytes, "byte order mark:\n" + done.stderr + repr(result[:40]))
    again = neura("check", "--swap-equality", "bom.nra", cwd=root)
    check(again.returncode == 0 and "marked " in again.stdout and (root / "bom.nra").read_bytes() == result,
          "byte order mark, second run:\n" + again.stdout + again.stderr)
    built = neura("build", "bom.nra", "-o", "bom.nvr", cwd=root)
    run = neura("run", "bom.nvr", cwd=root)
    check(built.returncode == 0 and run.stdout == OUTPUT, "byte order mark program:\n" + built.stderr + run.stdout)

    # The marker is the whole first line: trailing blanks and either line
    # ending allowed. A line that looks like it and is not stops the run,
    # with its line and the reason, and nothing is written.
    for name, head in (("blanks.nra", MARKER.replace("\n", " \t\n")), ("marker-crlf.nra", MARKER.replace("\n", "\r\n"))):
        (root / name).write_text(head + OLD.replace("{a == b}", "{a === b}"), newline="")
        kept = neura("check", "--swap-equality", name, cwd=root)
        check(kept.returncode == 0 and "marked " in kept.stdout and "swapped 0 operators" in kept.stderr,
              name + ":\n" + kept.stdout + kept.stderr)
    for name, head, line, reason in (
            ("indented.nra", "  " + MARKER, 1, "it is indented; the marker starts its line"),
            ("version.nra", MARKER.replace("0.3.1", "0.3.10"), 1, "it is not exactly '// neura: equality 0.3.1'"),
            ("second.nra", "// Copyright\n" + MARKER, 2, "the marker is the file's first line")):
        (root / name).write_text(head + OLD)
        stopped = neura("check", "--swap-equality", name, cwd=root)
        check(stopped.returncode == 1 and f"/{name} line {line} looks like the line '// neura: equality 0.3.1' and is "
              f"not: {reason}\n" in stopped.stdout and "swap " not in stopped.stdout,
              name + ":\n" + stopped.stdout + stopped.stderr)
        check((root / name).read_text() == head + OLD, name + " is not written")

    # Type parameters with a bound: the true hand text for each operator
    # and bound, and status 0 when no hand is left.
    bounds = root / "bounds.nra"
    bounds.write_text(TYPE_BOUNDS)
    listed = neura("check", "--swap-equality", "bounds.nra", cwd=root)
    # The command names a file as a diagnostic does, with '/' on every host.
    path = bounds.resolve().as_posix()
    check(listed.returncode == 1 and listed.stdout == f"swap {path}:6:50 !== -> !=\n" + HAND_KEY.format(path) +
          HAND_I.format(path), "bounded type parameters:\n" + listed.stdout + listed.stderr)
    check(bounds.read_text() == MARKER + TYPE_BOUNDS.replace("a !== b;", "a != b;"), "bounds text:\n" + bounds.read_text())
    no_hand = root / "no-hand.nra"
    no_hand.write_text(TYPE_BOUNDS.replace("a == b;", "a === b;").replace("a != b;", "a !== b;"))
    done = neura("check", "--swap-equality", "no-hand.nra", cwd=root)
    check(done.returncode == 0 and "hand " not in done.stdout, "no hand left:\n" + done.stdout + done.stderr)
    (root / "bounds-run.nra").write_text(BOUNDS_RUN)
    built = neura("build", "bounds-run.nra", "-o", "bounds-run.nvr", cwd=root)
    run = neura("run", "bounds-run.nvr", cwd=root)
    check(built.returncode == 0 and run.stdout == "false true true false\n", "the advice compiles and compares "
          "identity:\n" + built.stderr + run.stdout)

    # Part of a program: an imported user file that is not given, not
    # marked, and has comparisons that change meaning is listed, status 1,
    # in a dry run and a real one; the file given is still swapped.
    project = root / "not-given"
    project.mkdir()
    (project / "keys.nra").write_text(PART_KEYS)
    (project / "main.nra").write_text(PART_APP)
    for dry in (True, False):
        done = neura("check", "--swap-equality", *(["--dry-run"] if dry else []), "main.nra", cwd=project)
        check(done.returncode == 1 and f"not given {(project / 'keys.nra').resolve().as_posix()}: 2 comparisons change meaning "
              "unless it is swapped too\n" in done.stdout and "1 file of the program not given would change meaning"
              in done.stderr, f"not given (dry {dry}):\n" + done.stdout + done.stderr)
        check((project / "keys.nra").read_text() == PART_KEYS, "a file not given is not written")
    check((project / "main.nra").read_text() == MARKER + PART_APP.replace("a == b", "a === b"),
          "the file given is swapped:\n" + (project / "main.nra").read_text())
    closed = neura("check", "--swap-equality", "keys.nra", cwd=project)
    check(closed.returncode == 0 and "not given" not in closed.stdout, "a closed set:\n" + closed.stdout + closed.stderr)

    # Every file is written or none: a read-only file, or a file in a
    # read-only directory, stops the write before any file changes, and no
    # swap is printed as done. check --fix writes the same way.
    if os.name == "nt":
        print("skip read-only writes: Windows has no POSIX file modes")
    else:
        locked = root / "locked"
        locked.mkdir()
        (locked / "a.nra").write_text(BOUNDED.replace("Key", "KeyA"))
        (locked / "b.nra").write_text(BOUNDED.replace("Key", "KeyB"))
        os.chmod(locked / "b.nra", 0o444)
        done = neura("check", "--swap-equality", "a.nra", "b.nra", cwd=locked)
        check(done.returncode == 1 and "did not write" in done.stderr and "b.nra: it is read-only; no file was changed"
              in done.stderr and "swap " not in done.stdout, "read-only file:\n" + done.stdout + done.stderr)
        check((locked / "a.nra").read_text() == BOUNDED.replace("Key", "KeyA") and sorted(
            p.name for p in locked.iterdir()) == ["a.nra", "b.nra"], "nothing written, no file left behind")
        (locked / "c.nra").write_text("const t = func(n: int) -> bool => n === 3;\n")
        (locked / "d.nra").write_text("const u = func(n: int) -> bool => n === 4;\n")
        os.chmod(locked / "d.nra", 0o444)
        fixed = neura("check", "--fix", "c.nra", "d.nra", cwd=locked)
        check(fixed.returncode == 1 and "d.nra: it is read-only; no file was changed" in fixed.stderr and
              (locked / "c.nra").read_text().endswith("n === 3;\n"), "check --fix, read-only file:\n" + fixed.stderr)
        os.chmod(locked / "b.nra", 0o644)
        os.chmod(locked / "d.nra", 0o644)
        os.chmod(locked, 0o555)
        try:
            done = neura("check", "--swap-equality", "a.nra", cwd=locked)
            check(done.returncode == 1 and "cannot create a file beside it" in done.stderr and "swap " not in done.stdout
                  and (locked / "a.nra").read_text() == BOUNDED.replace("Key", "KeyA"),
                  "read-only directory:\n" + done.stdout + done.stderr)
        finally:
            os.chmod(locked, 0o755)
        # A file's permissions are kept.
        os.chmod(locked / "a.nra", 0o600)
        done = neura("check", "--swap-equality", "a.nra", cwd=locked)
        check(done.returncode == 1 and (locked / "a.nra").stat().st_mode & 0o777 == 0o600 and
              (locked / "a.nra").read_text().startswith(MARKER), "permissions kept:\n" + done.stderr)

    # Option rules.
    mixed = neura("check", "--swap-equality", "--fix", "main.nra", cwd=root)
    check(mixed.returncode != 0 and "--swap-equality" in mixed.stderr, "--swap-equality with --fix: " + mixed.stderr)
    alone = neura("check", "--dry-run", "main.nra", cwd=root)
    check(alone.returncode != 0 and "--dry-run applies only with --fix or --swap-equality" in alone.stderr,
          "--dry-run alone: " + alone.stderr)

if failures:
    sys.exit(1)
print("ok equality-swap-command")
