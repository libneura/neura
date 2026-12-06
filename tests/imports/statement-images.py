#!/usr/bin/env python3
"""Each import statement builds the image of the `import:` declaration it replaces.

One program per row of the rewrite table (docs/lang/Modules.md, Imports):
the program is built with `--no-source-map` once with the expression form
and once with the statement form, and the two images must be byte for byte
the same. The C header row is in tests/c-import/c-import.cmake, which has
the header, the library and libclang.

Usage: statement-images.py <neura>
"""

from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()

MAIN = """
let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        BODY
        return program.ExitCode.Ok;
    };
);
"""

# (name, expression form, statement form, main body)
ROWS = [
    ("alias", "let console = import:Std.Io.Console;", "import Std.Io.Console as console;",
     'console.print_line("a");'),
    ("last-segment", "let Console = import:Std.Io.Console;", "import Std.Io.Console;",
     'Console.print_line("b");'),
    ("discard", "let _ = import:Settings;", "import Settings as _;", "let n = 1;"),
    ("promote", "let.promote _ = import:Std.Time.Duration;", "import * from Std.Time.Duration;",
     "let d: Duration = of_seconds(2);"),
    ("promote-prefix", "let.promote _ = import:Std.Time.*;", "import * from Std.Time.*;",
     "let d: Duration = of_seconds(3);"),
    ("named-promote", "let.promote errors = import:Std.Core.Error;",
     "import Std.Core.Error as errors;\nimport * from Std.Core.Error;",
     "let kind: errors.ParseErrorKind = ParseErrorKind.Empty;"),
    ("named-promote-after", "let.promote errors = import:Std.Core.Error;",
     "import * from Std.Core.Error;\nimport Std.Core.Error as errors;",
     "let kind: errors.ParseErrorKind = ParseErrorKind.Syntax;"),
    ("extensions", "let.extensions words = import:App.Words;",
     "import App.Words as words;\nimport extensions from App.Words;",
     'console.print_line("ready".shout() + words.shout("set", marks: 2));'),
    ("artifact", 'let stats = import:"lib/stats.nir";', 'import "lib/stats.nir" as stats;',
     "let total = stats.add(1, 2);"),
    ("artifact-selector", 'let helpers = import:"lib/stats.nir".Stats;',
     'import "lib/stats.nir".Stats as helpers;', "let total = helpers.add(3, 4);"),
    ("artifact-selector-name", 'let Stats = import:"lib/stats.nir".Stats;', 'import "lib/stats.nir".Stats;',
     "let total = Stats.add(5, 6);"),
]

SETTINGS = """let Settings = module (
    export let level = 3;
);
"""

WORDS = """let Words = module (
    export extension let shout = func(text: string, marks: int = 1) -> string {
        return text + "!";
    };
);
"""

STATS = """let Stats = module (
    export let add = func(a: int32, b: int32) -> int32 => a + b;
);
"""


def run(*arguments, cwd):
    result = subprocess.run([str(compiler), *arguments], cwd=cwd, capture_output=True, encoding="utf-8",
                            timeout=300)
    if result.returncode != 0:
        raise SystemExit(f"neura {' '.join(arguments)} failed:\n{result.stdout}{result.stderr}")


def image(directory: Path, name: str, imports: str, body: str) -> bytes:
    source = directory / f"{name}.nra"
    header = "let program = import:Std.Program;\n"
    if "console" in body and "console" not in imports:
        header += "let console = import:Std.Io.Console;\n"
    source.write_text(header + imports + "\n" + MAIN.replace("BODY", body), encoding="utf-8")
    output = directory / f"{name}.nvr"
    run("build", "--no-source-map", source.name, "-o", output.name, cwd=directory)
    return output.read_bytes()


def main() -> int:
    failures = []
    with tempfile.TemporaryDirectory(prefix="neura-import-statements-") as temporary:
        directory = Path(temporary)
        (directory / "settings.nra").write_text(SETTINGS, encoding="utf-8")
        (directory / "app").mkdir()
        (directory / "app" / "words.nra").write_text(WORDS, encoding="utf-8")
        (directory / "stats.nra").write_text(STATS, encoding="utf-8")
        (directory / "lib").mkdir()
        run("emit-ir", "stats.nra", "-o", "lib/stats.nir", cwd=directory)
        for name, expression, statement, body in ROWS:
            old = image(directory, f"{name}-expression", expression, body)
            new = image(directory, f"{name}-statement", statement, body)
            if old != new:
                failures.append(f"{name}: the images differ ({len(old)} and {len(new)} bytes)")
            else:
                print(f"{name}: {len(old)} bytes, the same")
    for failure in failures:
        print(failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
