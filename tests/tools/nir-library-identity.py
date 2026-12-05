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

PROGRAM = """let console = import:Std.Io.Console;
let program = import:Std.Program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("library identity");
        return program.ExitCode.Ok;
    };
);
"""

NAMED = "std/io/console.nra"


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

    if failures:
        sys.exit("\n".join(failures))
    print("nir-library-identity: ok")


main()
