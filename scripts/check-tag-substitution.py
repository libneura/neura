#!/usr/bin/env python3
"""Check that a commit changed the tag sigil in printed text and nothing else.

When the compiler's messages stop printing a tag as `#Name` and print
`.Name`, every expectation that quotes such a message changes with them, and
the expectation-shift check rejects that by design. This script is the proof
for such a commit instead. For each file changed between two revisions under
the given paths:

1. no file is added or removed, and no line is added or removed;
2. every changed line is the old line with each `#` at a tag position
   written `.` (or `[.]`, a literal dot in a regular expression of a test),
   and nothing else changed. A tag position is what the `tags`
   category of scripts/migrate.py calls the retired spelling: a `#` before a
   capitalised name or a tag group `#[`.

A `#` in a changed line that is not at a tag position, such as `#1` or a
CSS colour, must stay as it was; each one is listed as a note, so that a
reader sees what the substitution left. An unchanged line that still holds
the spelling is counted, and listed with `--list-unchanged`: an expectation
of the E0272 tests, which print the user's `#` source, stays as it is.

Usage: check-tag-substitution.py BASE (TIP | --worktree) [--paths PREFIX...]
                                 [--list-unchanged]

`--paths` defaults to `tests`. `--worktree` compares BASE with the files in
the working tree. The exit status is 0 when every changed line is the
substitution and 1 otherwise.
"""

from __future__ import annotations

import argparse
import difflib
import importlib.util
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def tag_spelling() -> re.Pattern:
    """The `tags` category's spelling, from scripts/migrate.py."""
    spec = importlib.util.spec_from_file_location("migrate", ROOT / "scripts" / "migrate.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules.setdefault("migrate", module)  # its dataclasses look their module up
    spec.loader.exec_module(module)
    return re.compile(module.CATEGORIES["tags"].spelling)


SPELLING = tag_spelling()


def substitute(line: str) -> str:
    """`line` with each `#` at a tag position written `.`."""
    return SPELLING.sub(".", line)


def is_substitution(before: str, after: str) -> bool:
    """Whether `after` is `before` with every `#` at a tag position written
    `.`, or `[.]`, which is how a regular expression in a test writes a
    literal dot."""
    pieces = [re.escape(piece) for piece in SPELLING.split(before)]
    return re.fullmatch(r"(?:\.|\[\.\])".join(pieces), after, re.DOTALL) is not None


def other_hashes(line: str) -> list[int]:
    """The columns (from 1) of each `#` in `line` that is not at a tag position."""
    tagged = {match.start() for match in SPELLING.finditer(line)}
    return [index + 1 for index, char in enumerate(line) if char == "#" and index not in tagged]


def check_file(path: str, old: str, new: str) -> tuple[list[str], list[str], list[str]]:
    """The problems, the notes and the unchanged lines that hold the spelling."""
    old_lines = old.splitlines(keepends=True)
    new_lines = new.splitlines(keepends=True)
    if len(old_lines) != len(new_lines):
        matcher = difflib.SequenceMatcher(a=old_lines, b=new_lines, autojunk=False)
        where = next(((tag, i1, j1) for tag, i1, _, j1, _ in matcher.get_opcodes() if tag != "equal"), None)
        line = where[2] + 1 if where else len(new_lines)
        return [f"{path}:{line}: lines added or removed ({len(old_lines)} lines before, {len(new_lines)} after)"], [], []
    problems, notes, unchanged = [], [], []
    for number, (before, after) in enumerate(zip(old_lines, new_lines), start=1):
        if before == after:
            if SPELLING.search(before):
                unchanged.append(f"{path}:{number}: still holds the spelling: {before.strip()[:120]}")
            continue
        if not is_substitution(before, after):
            problems.append(f"{path}:{number}: not a substitution of the tag sigil:\n"
                            f"  before: {before.rstrip()}\n  after:  {after.rstrip()}")
            continue
        for column in other_hashes(after):
            notes.append(f"{path}:{number}:{column}: '#' not at a tag position, left: {after.strip()[:120]}")
    return problems, notes, unchanged


def show(revision: str | None, path: str) -> str | None:
    """A file at `revision`, or in the working tree for None."""
    if revision is None:
        try:
            return (ROOT / path).read_text(encoding="utf-8")
        except FileNotFoundError:
            return None
    result = subprocess.run(["git", "show", f"{revision}:{path}"], capture_output=True, cwd=ROOT)
    return result.stdout.decode("utf-8") if result.returncode == 0 else None


def changed(base: str, tip: str | None, prefixes: list[str]) -> list[str]:
    revisions = [base] if tip is None else [base, tip]
    output = subprocess.check_output(["git", "diff", "--name-only", "-z", *revisions, "--", *prefixes], cwd=ROOT)
    return sorted(entry.decode("utf-8") for entry in output.split(b"\0") if entry)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("base")
    parser.add_argument("tip", nargs="?")
    parser.add_argument("--worktree", action="store_true")
    parser.add_argument("--paths", nargs="*", default=["tests"])
    parser.add_argument("--list-unchanged", action="store_true")
    options = parser.parse_args()
    if (options.tip is None) != options.worktree:
        parser.error("give TIP or --worktree")
    problems, notes, unchanged = [], [], []
    files = changed(options.base, options.tip, options.paths)
    lines = 0
    for path in files:
        old, new = show(options.base, path), show(options.tip, path)
        if old is None or new is None:
            problems.append(f"{path}: added or removed")
            continue
        found = check_file(path, old, new)
        problems += found[0]
        notes += found[1]
        unchanged += found[2]
        lines += sum(1 for before, after in zip(old.splitlines(), new.splitlines()) if before != after)
    for line in problems + notes + (unchanged if options.list_unchanged else []):
        print(line)
    print(f"Checked {len(files)} changed files, {lines} changed lines; {len(problems)} problems, "
          f"{len(notes)} '#' left that are not at a tag position, "
          f"{len(unchanged)} unchanged lines still holding the spelling.")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
