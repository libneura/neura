#!/usr/bin/env python3
"""Check that a commit rewrote only retired '#' tag sigils, to '.'.

`--migration BASE TIP` compares each Neura source the commit changed: the
same length, no byte changed but '#' to '.', and equal to what
`neura check --fix --syntax-only --fix-only=E0272` makes of the base text.
"""

import argparse
from pathlib import Path
import subprocess
import sys


ROOT = Path(__file__).resolve().parent.parent


def convert(neura: Path, name: str, source: bytes) -> bytes | None:
    result = subprocess.run(
        [str(neura), "check", "--fix", "--syntax-only", "--fix-only=E0272", "--stdin-filepath", name],
        input=source, capture_output=True, cwd=ROOT, timeout=20,
    )
    if result.returncode != 0:
        sys.stderr.buffer.write(result.stderr)
        return None
    return result.stdout


def check_migration(neura: Path, base: str, tip: str) -> int:
    files = subprocess.check_output(
        ["git", "diff", "--name-only", "-z", base, tip, "--", "stdlib", "examples", "templates", "tests"],
        cwd=ROOT,
    )
    sources = [entry.decode("utf-8") for entry in files.split(b"\0") if entry.endswith(b".nra")]
    problems = 0
    for name in sources:
        source = subprocess.check_output(["git", "show", f"{base}:{name}"], cwd=ROOT)
        migrated = subprocess.check_output(["git", "show", f"{tip}:{name}"], cwd=ROOT)
        if (len(source) != len(migrated) or
            any(old != new and (old, new) != (ord('#'), ord('.')) for old, new in zip(source, migrated)) or
            convert(neura, name, source) != migrated):
            print(f"{name}: migration differs from a sigil-only dot conversion", file=sys.stderr)
            problems += 1
    print(f"Checked {len(sources)} migrated Neura sources; {problems} problems.")
    return int(problems != 0)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", required=True, type=Path)
    parser.add_argument("--migration", nargs=2, metavar=("BASE", "TIP"), required=True,
                        help="verify the source bytes of a migration between two Git revisions")
    options = parser.parse_args()
    return check_migration(options.neura.resolve(), *options.migration)


if __name__ == "__main__":
    sys.exit(main())
