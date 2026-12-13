#!/usr/bin/env python3
"""Check the listing comparison of scripts/check-migration-images.py on real builds.

Each case is a pair of commits in a throwaway repository that holds this
tree's standard library and one program, tests/program.nra:

- a meaning-changing edit in a generic function that nothing instantiates
  and in a function that nothing calls: the images are the same, the
  listings differ, and the difference is reported at both lines; listed
  with --expected, both lines pass, and one listed line leaves the other;
- a respelling that moves columns (blanks before `!x`) in the program's
  entry point and in a generic function: the images and the listings are
  the same, and the first site is in an image while the second is in the
  listing only;
- tags respelled from `.Name` to the group `.[Name]` on a called function, on
  a function that nothing calls and on a class: the listings are the same, and only the
  first tag is in an image;
- an edit in a called function, which changes the image: listed with
  --expected, only --expected-images accepts the image, and not when a
  second edit is outside the list;
- a string literal whose text reads like positions: a change there is a
  difference;
- an edit in a library module that the program does not import, which the
  whole-library program lists; a comment in an internal module, which the
  whole-library program lists through the module the script adds; and a
  comment in a library file left out of it, which fails.

Usage: migration-listings.py <neura>
"""

from __future__ import annotations

import importlib.util
import io
import os
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

NEURA = Path(sys.argv[1]).resolve()
ROOT = Path(__file__).resolve().parents[2]
CHECKER = ROOT / "scripts" / "check-migration-images.py"
GIT = ["git", "-c", "user.name=test", "-c", "user.email=test@localhost", "-c", "commit.gpgsign=false"]
TIMEOUT = 1200 * int(os.environ.get("NEURA_TEST_TIMEOUT_SCALE", "1"))

UNCALLED = """\
// Code that no image holds: a generic function that nothing instantiates and
// a function that nothing calls.
import Std.Io.Console as console;
import Std.Program as program;

const pick = func<T>(x: T, y: T, c: int) -> T {
    if (c == 0 || c == 1) { return x; }
    return y;
};
const unused = func(c: int) -> bool { for (let d in [0, 1]) { if (c == d) { return true; } } return false; };

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("hi");
        return program.ExitCode.Ok;
    };
);
"""

RESPELLED = """\
// A negation in the entry point and in a generic function that nothing
// instantiates.
import Std.Io.Console as console;
import Std.Program as program;

const either = func<T>(flag: bool, x: T, y: T) -> T {
    if (!flag) { return y; }
    return x;
};

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line((!false).to_string());
        return program.ExitCode.Ok;
    };
);
"""

TAGGED = """\
// Tags on a called function, on a function that nothing calls and on a
// class.
import Std.Io.Console as console;
import Std.Program as program;

.Pure
const total = func(n: int) -> int {
    if (n == 0) { return 0; }
    return n + total(n - 1);
};

.Pure
const unused = func(n: int) -> int => n + 1;

.Stable
let Point = class (
    export let x: int = 0;
);

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(total(3).to_string());
        return program.ExitCode.Ok;
    };
);
"""

POSITIONS_IN_TEXT = """\
// A string literal whose text reads like the positions a listing prints.
import Std.Io.Console as console;
import Std.Program as program;

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("made at @a.nra:1:2 and at \\"a.nra\\":3:4 span(\\"a.nra\\":1:2+3)");
        return program.ExitCode.Ok;
    };
);
"""

LIBRARY_EDIT = ("stdlib/std/collections/bit-set.nra", "one << (value % 32)", "one << (value % 31)")
INTERNAL = "stdlib/std/internal/kernels/math.nra"
UNLISTED = "stdlib/std/net/internal/sockets.nra"

failures = 0


def check(label: str, condition: bool, output: str = "") -> None:
    global failures
    if condition:
        print(f"PASS {label}")
    else:
        failures += 1
        print(f"FAIL {label}\n{output}")


def git(repository: Path, *arguments: str) -> str:
    return subprocess.run([*GIT, *arguments], cwd=repository, check=True, capture_output=True,
                          text=True).stdout.strip()


def commit(repository: Path, parent: str | None, files: dict[str, str], message: str) -> str:
    if parent:
        git(repository, "checkout", "-q", "--detach", parent)
    for name, text in files.items():
        path = repository / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    git(repository, "add", "-A")
    git(repository, "commit", "-q", "-m", message)
    return git(repository, "rev-parse", "HEAD")


def line_of(text: str, needle: str) -> int:
    return next(number for number, line in enumerate(text.splitlines(), 1) if needle in line)


def run(repository: Path, base: str, tip: str, *extra: str,
        modules: tuple[str, ...] = ("Std.Collections.BitSet",)) -> tuple[int, str]:
    result = subprocess.run([sys.executable, str(CHECKER), base, tip, "--neura", str(NEURA), "--root",
                             str(repository), "--jobs", "2", "--paths", "tests/", *extra, "--library-modules",
                             *modules], capture_output=True, text=True, timeout=TIMEOUT)
    return result.returncode, result.stdout + result.stderr


def checker_module():
    """The checker as a module, for the functions a host cannot exercise."""
    specification = importlib.util.spec_from_file_location("check_migration_images", CHECKER)
    module = importlib.util.module_from_spec(specification)
    sys.modules[specification.name] = module
    specification.loader.exec_module(module)
    return module


def main() -> int:
    # A listing writes '/' in its paths on every host; the tree's own path has
    # the host's separator. Both hosts' forms are checked on every host.
    relative = checker_module().relative
    check("paths: a tree written with the host's separator on Windows",
          relative("C:/work/tree/tests/program.nra", "C:\\work\\tree\\") == "tests/program.nra")
    check("paths: a tree written with '/'",
          relative("/work/tree/tests/program.nra", "/work/tree/") == "tests/program.nra")
    check("paths: a file outside the tree keeps its path",
          relative("C:/other/program.nra", "C:\\work\\tree\\") == "C:/other/program.nra")

    with tempfile.TemporaryDirectory(prefix="migration-listings-", dir=Path.cwd()) as scratch:
        repository = Path(scratch) / "repository"
        repository.mkdir()
        git(repository, "init", "-q")
        library = subprocess.run(["git", "archive", "--format=tar", "HEAD", "stdlib"], cwd=ROOT,
                                 capture_output=True, check=True).stdout
        with tarfile.open(fileobj=io.BytesIO(library)) as tar:
            tar.extractall(repository, filter="data")
        stdlib = commit(repository, None, {}, "library")

        # Uncalled code: the same images, different listings.
        # A for-each lowers with locals of its own ($items, $index), so the
        # edit of `unused` also removes symbols, and numbers after them shift.
        changed = UNCALLED.replace("(c == 0 || c == 1)", "(c == 7)") \
            .replace("{ for (let d in [0, 1]) { if (c == d) { return true; } } return false; }", "=> c == 9")
        generic, uncalled = line_of(changed, "c == 7"), line_of(changed, "c == 9")
        base = commit(repository, stdlib, {"tests/program.nra": UNCALLED}, "uncalled")
        tip = commit(repository, base, {"tests/program.nra": changed}, "uncalled, changed")
        status, output = run(repository, base, tip)
        check("uncalled code: the run fails", status == 1, output)
        check("uncalled code: the images are the same",
              "Images differ without a source map: 0; with a source map (positions aside): 0." in output, output)
        check("uncalled code: the listings differ", "Listings differ (positions aside): 1, 0 of them" in output,
              output)
        for line in (generic, uncalled):
            check(f"uncalled code: line {line} is reported", f"  tests/program.nra:{line}: " in output, output)
            check(f"uncalled code: line {line} is in no image",
                  f"site in no image (the listing comparison covers it): tests/program.nra:{line}\n" in output,
                  output)
        expected = Path(scratch) / "expected.txt"
        expected.write_text(f"# both sites\ntests/program.nra:{generic}\ntests/program.nra:{uncalled}\n",
                            encoding="utf-8")
        status, output = run(repository, base, tip, "--expected", str(expected))
        check("uncalled code: both sites expected", status == 0 and "1 of them only at expected sites" in output,
              output)
        expected.write_text(f"tests/program.nra:{generic}\n", encoding="utf-8")
        status, output = run(repository, base, tip, "--expected", str(expected))
        check("uncalled code: one site expected", status == 1 and f"  tests/program.nra:{uncalled}: " in output
              and f"  tests/program.nra:{generic}: " not in output, output)

        # A respelling that moves columns.
        respelled = RESPELLED.replace("(!flag)", "(  !flag)").replace("(!false)", "(  !false)")
        called, template = line_of(respelled, "(  !false)"), line_of(respelled, "if (  !flag)")
        base = commit(repository, stdlib, {"tests/program.nra": RESPELLED}, "respelling")
        tip = commit(repository, base, {"tests/program.nra": respelled}, "respelling, done")
        status, output = run(repository, base, tip)
        check("respelling: the run passes", status == 0, output)
        check("respelling: the listings are the same", "Listings differ (positions aside): 0," in output, output)
        check("respelling: the called site is in an image",
              "Sites: 2; in an image 1; in a listing only 1; in no listing 0." in output
              and f"tests/program.nra:{called}\n" not in output, output)
        check("respelling: the generic site is in the listing only",
              f"site in no image (the listing comparison covers it): tests/program.nra:{template}\n" in output,
              output)

        # Tags respelled from `.Name` to a group of one, `.[Name]` (the `#` sigil this case first respelled is
        # retired, E0272, so a program written with it no longer builds at the base).
        grouped = TAGGED.replace(".Pure", ".[Pure]").replace(".Stable", ".[Stable]")
        called, uncalled_tag = line_of(grouped, "const total") - 1, line_of(grouped, "const unused") - 1
        class_tag = line_of(grouped, ".[Stable]")
        base = commit(repository, stdlib, {"tests/program.nra": TAGGED}, "tags")
        tip = commit(repository, base, {"tests/program.nra": grouped}, "tags, respelled")
        status, output = run(repository, base, tip)
        check("tags: the run passes", status == 0, output)
        check("tags: the listings are the same", "Listings differ (positions aside): 0," in output, output)
        check("tags: the called function's tag is in an image",
              "Sites: 3; in an image 1; in a listing only 2; in no listing 0." in output
              and f"tests/program.nra:{called}\n" not in output, output)
        for line in (uncalled_tag, class_tag):
            check(f"tags: the tag on line {line} is in the listing only",
                  f"site in no image (the listing comparison covers it): tests/program.nra:{line}\n" in output, output)

        # A difference in an image: accepted with --expected-images where the
        # listing differs only at the expected sites.
        changed = TAGGED.replace("if (n == 0) { return 0; }", "if (n == 0) { return 1; }")
        site = line_of(changed, "return 1;")
        base = commit(repository, stdlib, {"tests/program.nra": TAGGED}, "image")
        tip = commit(repository, base, {"tests/program.nra": changed}, "image, changed")
        expected = Path(scratch) / "expected.txt"
        expected.write_text(f"tests/program.nra:{site}\n", encoding="utf-8")
        status, output = run(repository, base, tip, "--expected", str(expected))
        check("image: an expected site alone does not accept the image",
              status == 1 and "images without a source map differ" in output, output)
        status, output = run(repository, base, tip, "--expected", str(expected), "--expected-images")
        check("image: --expected-images accepts it", status == 0
              and "image differs, and its listing only at expected sites" in output
              and "images accepted for differing only there: 1." in output, output)
        both = changed.replace("n + total(n - 1)", "n + total(n - 1) * 2")
        tip = commit(repository, base, {"tests/program.nra": both}, "image, changed twice")
        status, output = run(repository, base, tip, "--expected", str(expected), "--expected-images")
        check("image: a second edit outside the list fails", status == 1
              and "images without a source map differ" in output
              and f"  tests/program.nra:{line_of(both, '* 2')}: " in output, output)

        # Text in a string literal that reads like positions is compared.
        base = commit(repository, stdlib, {"tests/program.nra": POSITIONS_IN_TEXT}, "text")
        moved = POSITIONS_IN_TEXT.replace("a.nra:1:2", "a.nra:7:9").replace(":3:4", ":5:6")
        tip = commit(repository, base, {"tests/program.nra": moved}, "text, changed")
        status, output = run(repository, base, tip)
        check("positions in text: the listings differ", status == 1
              and "Listings differ (positions aside): 1, 0 of them" in output
              and f"  tests/program.nra:{line_of(moved, 'made at')}: " in output, output)

        # The library: a public module the program does not import, an internal
        # module that no public one imports, and a file left out of the
        # whole-library program.
        path, old, new = LIBRARY_EDIT
        text = (repository / path).read_text(encoding="utf-8")
        check("library: the edited text exists", old in text, f"{old!r} is not in {path}")
        edited = text.replace(old, new, 1)
        internal = (repository / INTERNAL).read_text(encoding="utf-8")
        unlisted = (repository / UNLISTED).read_text(encoding="utf-8")
        base = commit(repository, stdlib, {"tests/program.nra": UNCALLED}, "library")
        tip = commit(repository, base, {path: edited, INTERNAL: "// A comment.\n" + internal,
                                        UNLISTED: "// A comment.\n" + unlisted}, "library, changed")
        status, output = run(repository, base, tip, modules=("Std.Collections.BitSet", "Std.Internal.Kernels.Math"))
        line = line_of(edited, new)
        check("library: the run fails", status == 1, output)
        check("library: the whole-library program reaches the module",
              f"migration-library-program.nra: listings differ" in output and f"  {path}:{line}: " in output, output)
        check("library: the internal module is listed, but not its comment",
              f"site in no listing (no check here covers it): {INTERNAL}:1\n" in output
              and f"library file that no listing holds: {INTERNAL}" not in output, output)
        check("library: a site in a file no listing holds fails",
              f"site in a library file that no listing holds: {UNLISTED}:1\n" in output, output)
    print(f"{failures} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
