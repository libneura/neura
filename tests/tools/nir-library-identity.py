"""A .nir input is refused when a library file it names is not the installed one.

`neura build x.nir` rebuilds the library files the input names from the
installed library and links the input onto them, as importing it from source
does. The input's own identity for a library file must not unlock anything
(gap 11 of docs/design/MemorySafety031.md). The cases change one library file
name in a valid .nir to another of the same length, so the file still reads.
"""

from pathlib import Path
import subprocess
import sys
import tempfile

PROGRAM = """import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("library identity");
        return program.ExitCode.Ok;
    };
);
"""

NAMED = "std/io/console.nra"

# A library whose f takes a Flag? and the same library whose f takes a Flag,
# for two artifacts built against different versions of one file.
LIBRARY = """export let Lib = module (
    export let Flag = class (export let on: bool = true;);
    export let f = func(x: Flag%s) -> bool => true;
);
"""
USER = """import "lib.nir".Lib as lib;
export let Other = module (
    export let g = func() -> bool => lib.f(nil);
);
"""
LINKED = """import Std.Io.Console as console;
import Std.Program as program;
import "lib.nir".Lib as lib;
import "other.nir".Other as other;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(if (other.g() && lib.f(new lib.Flag())) "linked" else "wrong");
        return program.ExitCode.Ok;
    };
);
"""

HELPER = """export let Helper = module (
    export let Sized = interface (let sides = func() -> int;);
    export let Tools = class (
        export static const inspect = func(item: Sized) -> bool => true;
    );
);
"""
HANDS_ON = """%s
let Shape = class implements helper.Sized (
    export let sides = func() -> int => 3;
    export let init = func() {
        let seen = helper.Tools.inspect(instance);
    };
);
"""


def run(neura, *args):
    return subprocess.run([neura, *args, "--error-format=short"] if args[0] != "run" else [neura, *args],
                          capture_output=True, text=True)


def main():
    neura = sys.argv[1]
    stdlib = Path(sys.argv[2])
    failures = []
    with tempfile.TemporaryDirectory() as scratch:
        scratch = Path(scratch)
        (scratch / "app.nra").write_text(PROGRAM)
        built = run(neura, "emit-ir", str(scratch / "app.nra"), "-o", str(scratch / "app.nir"))
        if built.returncode != 0:
            sys.exit("emit-ir failed:\n" + built.stderr)
        original = (scratch / "app.nir").read_bytes()
        if NAMED.encode() not in original:
            sys.exit("app.nir does not name " + NAMED)

        # Accepted: the unmodified file builds and runs.
        built = run(neura, "build", str(scratch / "app.nir"), "-o", str(scratch / "app.nvr"))
        if built.returncode != 0:
            failures.append("the unmodified .nir was refused:\n" + built.stderr)
        else:
            ran = run(neura, "run", str(scratch / "app.nvr"))
            if ran.returncode != 0 or ran.stdout != "library identity\n":
                failures.append("the accepted .nir ran wrongly: %r" % ran.stdout)

        # An installed file of the same length that the .nir does not name: the
        # identity is a real installed file, so only comparing its definitions
        # can refuse it.
        others = sorted(
            "std/" + path.relative_to(stdlib / "std").as_posix()
            for path in (stdlib / "std").rglob("*.nra")
            if len("std/" + path.relative_to(stdlib / "std").as_posix()) == len(NAMED)
            and "std/" + path.relative_to(stdlib / "std").as_posix() != NAMED
            and ("std/" + path.relative_to(stdlib / "std").as_posix()).encode() not in original)
        if not others:
            sys.exit("no installed library file has a path as long as " + NAMED)

        cases = (
            ("an identity outside std/", "xtd/io/console.nra", "E0706"),
            ("an identity that is not an installed file", "std/io/consolx.nra", "E0707"),
            ("another installed file", others[0], "E0707"),
        )
        for label, replacement, code in cases:
            forged = scratch / "forged.nir"
            forged.write_bytes(original.replace(NAMED.encode(), replacement.encode()))
            for command, extra in (("build", ["-o", str(scratch / "forged.nvr")]), ("emit-ir", [])):
                result = run(neura, command, str(forged), *extra)
                shown = "%s of %s (%s)" % (command, label, replacement)
                if result.returncode != 1:
                    failures.append("%s: status %d, expected 1\n%s" % (shown, result.returncode, result.stderr))
                elif "error[%s]" % code not in result.stderr:
                    failures.append("%s: expected error[%s], got:\n%s"
                                    % (shown, code, result.stderr))
        if (scratch / "forged.nvr").exists():
            failures.append("a refused .nir still produced an image")

        # A class type is never absent from NeuraIR 1.21 on, and a reader of
        # an older file reads the class types of the file's own code as
        # optionals. The class types this file names are those of the library
        # files it embeds, which are rebuilt from the installed library, so
        # the same file marked 1.15, the last version 0.3.0 released (1.16 to
        # 1.20 were never released), reads as the same program and builds.
        older = scratch / "older.nir"
        older.write_bytes(original[:6] + bytes([15, 0]) + original[8:])
        current = scratch / "current.nir"
        current.write_bytes(original)
        listings = [run(neura, "emit-ir", "--no-optimize", str(path)) for path in (current, older)]
        if any(listing.returncode != 0 for listing in listings):
            failures.append("emit-ir of the 1.24 file or its 1.15 copy failed\n%s%s"
                            % (listings[0].stderr, listings[1].stderr))
        elif listings[1].stdout != listings[0].stdout:
            failures.append("a 1.15 copy whose own code names no class type read as another program")
        result = run(neura, "build", str(older), "-o", str(scratch / "older.nvr"))
        if result.returncode != 0:
            failures.append("build of a 1.15 copy: status %d\n%s" % (result.returncode, result.stderr))

        # An artifact built against f(x: Flag?) linked beside a library whose f
        # takes a Flag: the two definitions of lib.nra disagree (E0707).
        linked = scratch / "linked"
        linked.mkdir()
        (linked / "lib.nra").write_text(LIBRARY % "?")
        (linked / "other.nra").write_text(USER)
        (linked / "main.nra").write_text(LINKED)
        for source in ("lib", "other"):
            built = run(neura, "emit-ir", str(linked / (source + ".nra")), "-o", str(linked / (source + ".nir")))
            if built.returncode != 0:
                sys.exit("emit-ir of %s failed:\n%s" % (source, built.stderr))
        agreed = run(neura, "build", str(linked / "main.nra"), "-o", str(linked / "agreed.nvr"))
        ran = run(neura, "run", str(linked / "agreed.nvr")) if agreed.returncode == 0 else agreed
        if ran.returncode != 0 or ran.stdout != "linked\n":
            failures.append("artifacts built from one lib.nra were not linked: %r\n%s" % (ran.stdout, ran.stderr))
        (linked / "lib.nra").write_text(LIBRARY % "")
        built = run(neura, "emit-ir", str(linked / "lib.nra"), "-o", str(linked / "lib.nir"))
        if built.returncode != 0:
            sys.exit("emit-ir of the changed lib failed:\n" + built.stderr)
        result = run(neura, "build", str(linked / "main.nra"), "-o", str(linked / "mixed.nvr"))
        if result.returncode != 1 or "error[E0707]" not in result.stderr:
            failures.append("a Flag? and a Flag signature of lib.nra were linked: status %d\n%s"
                            % (result.returncode, result.stderr))

        # E0594: a constructor that passes `instance` to a callee in an
        # imported .nir artifact, whose body the check does not read, is
        # refused; the same callee from source, whose body only reads it, is
        # accepted.
        hand = scratch / "hand"
        hand.mkdir()
        (hand / "helper.nra").write_text(HELPER)
        (hand / "from-source.nra").write_text(HANDS_ON % HELPER.replace("export let Helper", "let helper"))
        (hand / "from-nir.nra").write_text(HANDS_ON % "import \"helper.nir\".Helper as helper;")
        built = run(neura, "emit-ir", str(hand / "helper.nra"), "-o", str(hand / "helper.nir"))
        if built.returncode != 0:
            sys.exit("emit-ir of the helper failed:\n" + built.stderr)
        accepted = run(neura, "check", str(hand / "from-source.nra"))
        if accepted.returncode != 0:
            failures.append("a callee from source that only reads instance was refused:\n" + accepted.stderr)
        refused = run(neura, "check", str(hand / "from-nir.nra"))
        if refused.returncode != 1 or "error[E0594]" not in refused.stderr or "imported .nir artifact" not in refused.stderr:
            failures.append("a callee in an imported .nir was trusted with instance: status %d\n%s"
                            % (refused.returncode, refused.stderr))

    if failures:
        sys.exit("\n".join(failures))
    print("nir-library-identity: ok")


main()
