#!/usr/bin/env python3
"""Two spellings of one import statement build the same image.

The import statements replaced the retired `import:` expression, and the
commits that wrote them compared each statement's image with the image of
the expression it replaced. What stays to check is that the spellings the
statements allow for one import mean the same: each row builds a program
with `--no-source-map` once with each spelling, and the two images must be
byte for byte the same.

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

# (name, one spelling, the other, main body)
ROWS = [
    ("implicit-name", "import Std.Io.Console;", "import Std.Io.Console as Console;", 'Console.print_line("b");'),
    ("named-promote-order", "import Std.Core.Error as errors;\nimport * from Std.Core.Error;",
     "import * from Std.Core.Error;\nimport Std.Core.Error as errors;",
     "let kind: errors.ParseErrorKind = ParseErrorKind.Empty;"),
    ("listed-or-all", "import { Duration, of_seconds } from Std.Time.Duration;", "import * from Std.Time.Duration;",
     "let d: Duration = of_seconds(2);"),
    ("extensions-order", "import App.Words as words;\nimport extensions from App.Words;",
     "import extensions from App.Words;\nimport App.Words as words;",
     'console.print_line("ready".shout() + words.shout("set", marks: 2));'),
    ("selector-name", 'import "lib/stats.nir".Stats;', 'import "lib/stats.nir".Stats as Stats;',
     "let total = Stats.add(5, 6);"),
]

WORDS = """let Words = module (
    export extension const shout = func(text: string, marks: int = 1) -> string {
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
    header = "import Std.Program as program;\n"
    if "console" in body and "console" not in imports:
        header += "import Std.Io.Console as console;\n"
    source.write_text(header + imports + "\n" + MAIN.replace("BODY", body), encoding="utf-8")
    output = directory / f"{name}.nvr"
    run("build", "--no-source-map", source.name, "-o", output.name, cwd=directory)
    return output.read_bytes()


def main() -> int:
    failures = []
    with tempfile.TemporaryDirectory(prefix="neura-import-statements-") as temporary:
        directory = Path(temporary)
        (directory / "app").mkdir()
        (directory / "app" / "words.nra").write_text(WORDS, encoding="utf-8")
        (directory / "stats.nra").write_text(STATS, encoding="utf-8")
        (directory / "lib").mkdir()
        run("emit-ir", "stats.nra", "-o", "lib/stats.nir", cwd=directory)
        for name, first, second, body in ROWS:
            old = image(directory, f"{name}-first", first, body)
            new = image(directory, f"{name}-second", second, body)
            if old != new:
                failures.append(f"{name}: the images differ ({len(old)} and {len(new)} bytes)")
            else:
                print(f"{name}: {len(old)} bytes, the same")
    for failure in failures:
        print(failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
