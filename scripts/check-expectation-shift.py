#!/usr/bin/env python3
"""Check that re-blessed expectations moved only with the source they quote.

A change of spelling (a retired form rewritten by `neura check --fix`) moves
columns, and sometimes lines, after each edit, so the expectations that print
source positions are re-blessed in the same commit. This script compares each
expectation changed between two Git revisions with the source changes that
the same commit made, and accepts a changed line only when it is explained
by them:

1. a quoted source line (`12 | text`) whose text is the source line at the
   new revision, at the line the old one moved to, where the old text was
   the source line at the old revision (a line trimmed to the terminal
   width, with `...`, is a window of it);
2. a line whose only change is its positions: each `<file>.nra:LINE:COLUMN`
   of the old line, moved as the source edits before it moved that point,
   gives the new line;
3. a marker line under a quoted line (`^^^`, `---`, `~~~`, `+++` and their
   labels), whose markers moved as the quoted line's edits before them
   moved those columns.

Anything else, a changed message, a line added or removed, is reported.

This shows that each expectation is consistent with the source edits, not
that the edits are right: a wrong rewrite in a test that is rejected is
quoted back into its expectation and accepted. What the other checks of a
migration show is in scripts/check-migration-images.py --help.

Each kind of expectation is a class with the file names it covers and its
check, so that a kind with positions in another form is added as a class
(`KINDS`). Today: the UI expectations (`.stderr`, rules 1 to 3).

Usage: check-expectation-shift.py BASE (TIP | --worktree) [--paths PREFIX...] [--jobs N]

`--jobs N` checks the expectations in N processes; each expectation's verdict
depends only on it and the sources, so the report is the same as with one.

`--worktree` compares BASE with the files in the working tree, before they
are committed, as scripts/migrate.py does.

The exit status is 0 when every changed expectation is explained and 1
otherwise.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import functools
import multiprocessing
import difflib
import re
import subprocess
import sys
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parent.parent

POSITION = re.compile(r"(?P<file>[^\s:()'\"`]+\.nra):(?P<line>\d+):(?P<column>\d+)")
QUOTED = re.compile(r"^(?P<number>\s*\d+) \| ?(?P<text>.*)$")
GUTTER = re.compile(r"^(?P<pad>\s*)\|(?P<rest>.*)$")
LOCATION = re.compile(r"^\s*(?:-->|:::)\s+(?P<file>\S+\.nra):\d+:\d+")
MARKERS = re.compile(r"[\^~+\-]+")


class LineShift:
    """How one line's columns moved: the character edits from old to new."""

    def __init__(self, old: str, new: str):
        self.old = old
        self.new = new
        self.opcodes = difflib.SequenceMatcher(None, old, new, autojunk=False).get_opcodes()

    def column(self, column: int) -> int | None:
        """The new 1-based column of old column `column`, or None inside an edit."""
        index = column - 1
        if index >= len(self.old):
            return len(self.new) + 1 + (index - len(self.old))
        for tag, i1, i2, j1, _j2 in self.opcodes:
            if i1 <= index < i2:
                if tag == "equal":
                    return j1 + (index - i1) + 1
                if tag == "delete":
                    # A deletion may be aligned anywhere it can slide right
                    # over text equal to its own start (" new" or "new "
                    # before "with"): a column before its rightmost place
                    # is kept text, and its rightmost start is where it was.
                    slide = 0
                    while i2 + slide < len(self.old) and self.old[i1 + slide] == self.old[i2 + slide]:
                        slide += 1
                    if index < i1 + slide:
                        return j1 + (index - i1) + 1
                    return j1 + slide + 1 if index == i1 + slide else None
                return j1 + 1 if index == i1 else None
        return None


class SourceShift:
    """How a source file's lines and columns moved from old to new."""

    def __init__(self, old: str, new: str):
        self.old_lines = old.split("\n")
        self.new_lines = new.split("\n")
        # Columns count bytes, as the lexer does.
        old_bytes = [line.encode("utf-8").decode("latin-1") for line in self.old_lines]
        new_bytes = [line.encode("utf-8").decode("latin-1") for line in self.new_lines]
        self.lines: dict[int, int] = {}
        self.shifts: dict[int, LineShift] = {}
        matcher = difflib.SequenceMatcher(None, self.old_lines, self.new_lines, autojunk=False)
        for tag, i1, i2, j1, j2 in matcher.get_opcodes():
            if tag == "equal" or (tag == "replace" and i2 - i1 == j2 - j1):
                for k in range(i2 - i1):
                    self.lines[i1 + k + 1] = j1 + k + 1
                    if tag == "replace":
                        self.shifts[i1 + k + 1] = LineShift(old_bytes[i1 + k], new_bytes[j1 + k])

    def position(self, line: int, column: int) -> tuple[int, int] | None:
        new_line = self.lines.get(line)
        if new_line is None:
            return None
        shift = self.shifts.get(line)
        if shift is None:
            return new_line, column
        new_column = shift.column(column)
        return None if new_column is None else (new_line, new_column)

    def old_line(self, line: int) -> str | None:
        return self.old_lines[line - 1] if 1 <= line <= len(self.old_lines) else None

    def new_line(self, line: int) -> str | None:
        return self.new_lines[line - 1] if 1 <= line <= len(self.new_lines) else None


def window(quoted: str, line: str | None) -> bool:
    """Whether a quoted source text shows `line`, whole or trimmed with `...`."""
    if line is None:
        return False
    if quoted == line or quoted == line.rstrip():
        return True
    if "..." not in quoted:
        return False
    return all(part in line for part in quoted.split("...") if part.strip())


def same_edit(old_text: str, new_text: str, old_source: str | None, new_source: str | None) -> bool:
    """Whether `new_text` is `old_text` with the one edit that makes
    `new_source` of `old_source`, at the same column, the text before it
    the same as the source's."""
    if old_source is None or new_source is None or old_source == new_source:
        return False
    prefix = 0
    while prefix < min(len(old_source), len(new_source)) and old_source[prefix] == new_source[prefix]:
        prefix += 1
    suffix = 0
    while (suffix < min(len(old_source), len(new_source)) - prefix
           and old_source[-1 - suffix] == new_source[-1 - suffix]):
        suffix += 1
    removed = old_source[prefix:len(old_source) - suffix]
    added = new_source[prefix:len(new_source) - suffix]
    return (old_text[:prefix] == old_source[:prefix] and old_text[prefix:prefix + len(removed)] == removed
            and new_text == old_text[:prefix] + added + old_text[prefix + len(removed):])


def moved_markers(old: str, new: str, shift: LineShift) -> bool:
    """Whether marker line `new` is marker line `old` with its markers moved by `shift`."""
    expected: list[str] = []
    width = 0
    position = 0
    # The text after the gutter's '|' begins with the blank before the quoted
    # text, so a marker's index there is the 1-based column it marks.
    for match in MARKERS.finditer(old):
        start = shift.column(match.start())
        end = shift.column(match.end())
        if start is None or end is None or end <= start:
            return False
        between = old[position:match.start()]
        if between.strip():
            # A label before this marker run keeps its distance from the end
            # of the previous run.
            expected.append(between)
            width += len(between)
        if start < width:
            return False
        expected.append(" " * (start - width))
        expected.append(match.group(0)[0] * (end - start))
        width = end
        position = match.end()
    expected.append(old[position:])
    return "".join(expected).rstrip() == new.rstrip()


class Expectation:
    """A kind of expectation file that holds source positions."""

    suffixes: tuple[str, ...] = ()

    def covers(self, path: str) -> bool:
        return path.endswith(self.suffixes)

    def check(self, path: str, old: str, new: str, shifts: dict[str, SourceShift]) -> list[str]:
        raise NotImplementedError


def moved_positions(old: str, new: str, shifts: dict[str, SourceShift]) -> bool:
    """Rule 2: `new` is `old` with every source position moved."""
    failed = False

    def move(match: re.Match) -> str:
        nonlocal failed
        shift = shifts.get(match.group("file"))
        if shift is None:
            return match.group(0)
        moved = shift.position(int(match.group("line")), int(match.group("column")))
        if moved is None:
            failed = True
            return match.group(0)
        return f"{match.group('file')}:{moved[0]}:{moved[1]}"

    result = POSITION.sub(move, old)
    return not failed and result == new


class UiStderr(Expectation):
    """The rendered diagnostics of a UI test (scripts/ui-test.py)."""

    suffixes = (".stderr",)

    def check(self, path: str, old: str, new: str, shifts: dict[str, SourceShift]) -> list[str]:
        problems = []
        old_lines = old.split("\n")
        new_lines = new.split("\n")
        matcher = difflib.SequenceMatcher(None, old_lines, new_lines, autojunk=False)
        # The file of the current snippet and the last quoted pair, followed
        # through the old text.
        context: list[tuple[str | None, tuple[str, str] | None]] = []
        current = None
        quoted = None
        for line in old_lines:
            location = LOCATION.match(line)
            if location:
                current = location.group("file")
            context.append((current, quoted))
            match = QUOTED.match(line)
            quoted = (match.group("text"), None) if match else (quoted if GUTTER.match(line) else None)
        for tag, i1, i2, j1, j2 in matcher.get_opcodes():
            if tag == "equal":
                # An unchanged line must not have needed to move: a position
                # after an edit, or markers under a quoted line that changed.
                for k in range(i2 - i1):
                    line = old_lines[i1 + k]
                    gutter = GUTTER.match(line)
                    pair = self.previous_pair(old_lines, new_lines, i1 + k, j1 + k) if gutter else None
                    stale = not moved_positions(line, line, shifts) or (
                        pair is not None and pair[0] != pair[1] and MARKERS.search(gutter.group("rest"))
                        and not moved_markers(gutter.group("rest"), gutter.group("rest"), LineShift(*pair)))
                    if stale:
                        problems.append(f"{path}:{i1 + k + 1}: unchanged, but the source edits move it:\n  {line}")
                continue
            if tag != "replace" or i2 - i1 != j2 - j1:
                problems.append(f"{path}:{i1 + 1}: lines added or removed")
                continue
            last_pair = None
            for k in range(i2 - i1):
                before, after = old_lines[i1 + k], new_lines[j1 + k]
                file, _ = context[i1 + k]
                shift = shifts.get(file) if file else None
                old_quoted, new_quoted = QUOTED.match(before), QUOTED.match(after)
                if old_quoted and new_quoted:
                    last_pair = (old_quoted.group("text"), new_quoted.group("text"))
                    if shift and self.quoted(old_quoted, new_quoted, shift):
                        continue
                elif moved_positions(before, after, shifts):
                    continue
                else:
                    old_gutter, new_gutter = GUTTER.match(before), GUTTER.match(after)
                    pair = last_pair or self.previous_pair(old_lines, new_lines, i1 + k, j1 + k)
                    if old_gutter and new_gutter and pair and moved_markers(
                            old_gutter.group("rest"), new_gutter.group("rest"), LineShift(*pair)):
                        continue
                problems.append(f"{path}:{i1 + k + 1}: not explained by the source edits:\n"
                                f"  - {before}\n  + {after}")
        return problems

    @staticmethod
    def quoted(old: re.Match, new: re.Match, shift: SourceShift) -> bool:
        number = int(old.group("number"))
        moved = shift.lines.get(number)
        if moved is None or int(new.group("number")) != moved:
            return False
        old_text, new_text = old.group("text"), new.group("text")
        old_source, new_source = shift.old_line(number), shift.new_line(moved)
        if window(old_text, old_source) and window(new_text, new_source):
            return True
        # A suggestion quotes its line with the fix applied, so it is not
        # the source line; it moved when the source line's own edit, at the
        # same place, makes the new quoted text of the old.
        return same_edit(old_text, new_text, old_source, new_source)

    @staticmethod
    def previous_pair(old_lines, new_lines, i, j):
        """The quoted lines just above a marker line, unchanged or not."""
        while i > 0 and j > 0:
            i -= 1
            j -= 1
            old_quoted, new_quoted = QUOTED.match(old_lines[i]), QUOTED.match(new_lines[j])
            if old_quoted and new_quoted:
                return old_quoted.group("text"), new_quoted.group("text")
            if not GUTTER.match(old_lines[i]):
                return None
        return None


KINDS: list[Expectation] = [UiStderr()]


@functools.lru_cache(maxsize=None)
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


@functools.lru_cache(maxsize=None)
def source_shift(source: str, base: str, tip: str | None) -> SourceShift | None:
    """How one source moved from BASE to TIP, read once per process."""
    old, new = show(base, source), show(tip, source)
    return None if old is None or new is None else SourceShift(old, new)


def shifts_for(expectation: str, sources: list[str], base: str, tip: str | None) -> dict[str, SourceShift]:
    """The source shifts by the names an expectation uses: `$DIR/name.nra`
    for files beside it or in its `.files` directory, `$ROOT/path` for the
    repository's."""
    directory = PurePosixPath(expectation).parent
    stem = PurePosixPath(expectation).stem
    result = {}
    for source in sources:
        shift = source_shift(source, base, tip)
        if shift is None:
            continue
        result[f"$ROOT/{source}"] = shift
        path = PurePosixPath(source)
        for root in (directory, directory / f"{stem}.files"):
            try:
                result[f"$DIR/{path.relative_to(root).as_posix()}"] = shift
            except ValueError:
                pass
    return result


def check_one(path: str, sources: tuple[str, ...], base: str, tip: str | None) -> tuple[int, list[str]]:
    """(1 when `path` is a checked expectation, else 0; its problems)."""
    kind = next((kind for kind in KINDS if kind.covers(path)), None)
    if kind is None:
        return 0, []
    old, new = show(base, path), show(tip, path)
    if old is None or new is None:
        return 0, [f"{path}: added or removed"]
    return 1, kind.check(path, old, new, shifts_for(path, list(sources), base, tip))


def run(base: str, tip: str | None, prefixes: list[str], jobs: int = 1) -> tuple[int, list[str]]:
    """(the expectations checked, the problems in path order)."""
    files = changed(base, tip, prefixes)
    # An expectation quotes sources outside its prefixes too: a library
    # file as `$ROOT/stdlib/...`.
    sources = tuple(path for path in changed(base, tip, []) if path.endswith(".nra"))
    check = functools.partial(check_one, sources=sources, base=base, tip=tip)
    # The workers are forked, so they see this module as it is loaded; where
    # fork is not offered (Windows) the expectations are checked here.
    if jobs > 1 and "fork" in multiprocessing.get_all_start_methods():
        with concurrent.futures.ProcessPoolExecutor(max_workers=jobs,
                                                    mp_context=multiprocessing.get_context("fork")) as pool:
            results = list(pool.map(check, files, chunksize=1))
    else:
        results = [check(path) for path in files]
    return sum(count for count, _ in results), [problem for _, found in results for problem in found]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("base")
    parser.add_argument("tip", nargs="?")
    parser.add_argument("--worktree", action="store_true")
    parser.add_argument("--paths", nargs="*", default=[])
    parser.add_argument("--jobs", type=int, default=1)
    options = parser.parse_args()
    if (options.tip is None) != options.worktree:
        parser.error("give TIP or --worktree")
    checked, problems = run(options.base, options.tip, options.paths, options.jobs)
    for problem in problems:
        print(problem)
    print(f"Checked {checked} changed expectations; {len(problems)} problems.")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
