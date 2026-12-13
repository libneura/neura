#!/usr/bin/env python3
"""Check that the Neura sources the project ships are formatted.

`neura fmt --check` must change nothing in the standard library (stdlib/),
the examples (examples/) and the project templates (templates/). Test inputs
under tests/ are not checked: their expectations pin lines and columns, and
some are malformed on purpose.

    python3 scripts/check-format.py --neura build/neura [--root <repository>]
"""

import argparse
import pathlib
import subprocess
import sys

DIRECTORIES = ("stdlib", "examples", "templates")
BATCH = 100  # keeps a command line under the Windows length limit


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--neura", required=True, help="the neura executable")
    parser.add_argument("--root", default=pathlib.Path(__file__).resolve().parent.parent, type=pathlib.Path)
    arguments = parser.parse_args()

    files = sorted(
        str(path.relative_to(arguments.root))
        for directory in DIRECTORIES
        for path in (arguments.root / directory).rglob("*.nra")
    )
    if not files:
        print("no Neura source found under " + ", ".join(DIRECTORIES), file=sys.stderr)
        return 1
    failed = False
    for start in range(0, len(files), BATCH):
        result = subprocess.run(
            [arguments.neura, "fmt", "--check", *files[start : start + BATCH]],
            cwd=arguments.root, capture_output=True, text=True, encoding="utf-8",
        )
        if result.returncode != 0:
            failed = True
            sys.stderr.write(result.stdout + result.stderr)
    print(f"{len(files)} Neura sources checked in {', '.join(DIRECTORIES)}; " + ("some need `neura fmt --write`." if failed else "all are formatted."))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
