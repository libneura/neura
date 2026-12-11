#!/usr/bin/env python3
"""Check the equality swap position by position, on any two trees.

    check-equality-swap.py OLD_SITES NEW_SITES --old REV --new REV [--root DIR]

OLD_SITES is `equality-swap.py --sites` run with the compiler built before
the change on the tree REV --old (the tree the swap ran on); NEW_SITES is the
same command run with the compiler built after the change on the tree REV
--new (after the swap, its hand commit and the change). Both list every
equality operator the compilers lowered, with its operand types, and every
operator the lexer found. A file's operators are compared at the same place
of its text: a position of --old is carried to --new through the difference
of the two texts (unchanged lines move by whole lines; a changed line is
aligned character by character), and an operator whose place the two texts
do not share (new tests, rewritten expressions) is not compared.

It checks, at every shared place:
  1. the old compiler's class `==`/`!=` (identity then, `nil` aside) are
     exactly the new compiler's class `===`/`!==` (identity now);
  2. the old compiler's class `===`/`!==` (`equals` then, presence tests of
     optional references included) are exactly the new compiler's class
     `==`/`!=`;
  3. every other operator the old compiler typed keeps its text, except a
     `===`/`!==` on a value or a type parameter, which E0597's fix rewrites
     to `==`/`!=` or to `.equals()` (its operator then has no shared place);
  4. no new class site stands where the old compiler typed none.
A place the old compiler could not type (the swap tool's stops) is listed
with what the new compiler types there, for the hand list, and is not a
failure. The exit status is 0 when nothing fails.
"""

from __future__ import annotations

import argparse
import collections
import difflib
import importlib.util
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def load_swap():
    spec = importlib.util.spec_from_file_location("equality_swap", Path(__file__).with_name("equality-swap.py"))
    module = importlib.util.module_from_spec(spec)
    sys.modules["equality_swap"] = module
    spec.loader.exec_module(module)
    return module


swap = load_swap()


def read_sites(path: Path):
    sites, tokens = {}, {}
    for line in path.read_text(encoding="utf-8").splitlines():
        item = json.loads(line)
        if "token" in item:
            tokens[(item["token"], item["offset"])] = item
        else:
            item["typings"] = [tuple(t) for t in item["typings"]]
            sites[(item["file"], item["offset"])] = item
    return sites, tokens


def show(root: Path, rev: str, file: str, cache: dict) -> bytes | None:
    key = (rev, file)
    if key not in cache:
        done = subprocess.run(["git", "show", f"{rev}:{file}"], cwd=root, capture_output=True)
        cache[key] = done.stdout if done.returncode == 0 else None
    return cache[key]


class Mapper:
    """Carries byte offsets of one text to the other where both share the text around them."""

    def __init__(self, old: bytes, new: bytes):
        self.new = new
        self.old_lines = old.splitlines(keepends=True)
        self.new_lines = new.splitlines(keepends=True)
        self.old_starts = self.starts(self.old_lines)
        self.new_starts = self.starts(self.new_lines)
        self.line_map: dict[int, int] = {}
        self.changed: dict[int, int] = {}
        matcher = difflib.SequenceMatcher(None, self.old_lines, self.new_lines, autojunk=False)
        for tag, i1, i2, j1, j2 in matcher.get_opcodes():
            if tag == "equal":
                for k in range(i2 - i1):
                    self.line_map[i1 + k] = j1 + k
            elif tag == "replace" and i2 - i1 == j2 - j1:
                for k in range(i2 - i1):
                    self.changed[i1 + k] = j1 + k

    @staticmethod
    def starts(lines: list[bytes]) -> list[int]:
        out, at = [], 0
        for line in lines:
            out.append(at)
            at += len(line)
        return out

    def line_of(self, offset: int) -> int:
        lo, hi = 0, len(self.old_starts) - 1
        while lo < hi:
            mid = (lo + hi + 1) // 2
            if self.old_starts[mid] <= offset:
                lo = mid
            else:
                hi = mid - 1
        return lo

    def map(self, offset: int) -> int | None:
        if not self.old_lines:
            return None
        line = self.line_of(offset)
        column = offset - self.old_starts[line]
        if line in self.line_map:
            return self.new_starts[self.line_map[line]] + column
        if line in self.changed:
            target = self.changed[line]
            old, new = self.old_lines[line], self.new_lines[target]
            matcher = difflib.SequenceMatcher(None, old, new, autojunk=False)
            for tag, a1, a2, b1, b2 in matcher.get_opcodes():
                if tag == "equal" and a1 <= column < a2:
                    return self.new_starts[target] + b1 + (column - a1)
        return None

    def map_operator(self, offset: int) -> int | None:
        """The start of the operator at `offset` in the other text. The swap
        changes an operator's length, so the character alignment can leave
        its first character without a partner or pair it with a later one:
        the place is carried from the text before it, then moved to the start
        of the operator there."""
        target = self.map(offset)
        if target is None:
            for back in range(1, 16):
                if offset - back < 0:
                    break
                before = self.map(offset - back)
                if before is not None:
                    target = before + 1
                    while target < len(self.new) and self.new[target:target + 1] in (b" ", b"\t"):
                        target += 1
                    break
        if target is None:
            return None
        while target > 0 and self.new[target - 1:target] in (b"=", b"!"):
            target -= 1
        return target if self.new[target:target + 1] in (b"=", b"!") else None


def new_class(site: dict) -> str | None:
    """'identity', 'equals' or 'nil' for a class site of the new compiler, else None."""
    for path, left, right in site["typings"]:
        if path == "law":
            return None
        if swap.compared(left, right) != "class":
            return None
        return "nil" if path == "nil" else "identity" if path in ("identity",) else "equals" if path == "equals" \
            else "optional"
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("old_sites", type=Path)
    parser.add_argument("new_sites", type=Path)
    parser.add_argument("--old", required=True)
    parser.add_argument("--new", required=True)
    parser.add_argument("--root", type=Path, default=ROOT)
    options = parser.parse_args()
    root = options.root.resolve()
    old_sites, _ = read_sites(options.old_sites)
    new_sites, _ = read_sites(options.new_sites)
    cache: dict = {}
    mappers: dict[str, Mapper | None] = {}
    failures, hands, notes = [], [], collections.Counter()
    claimed: set[tuple[str, int]] = set()

    def mapper(file: str) -> Mapper | None:
        if file not in mappers:
            old, new = show(root, options.old, file, cache), show(root, options.new, file, cache)
            mappers[file] = Mapper(old, new) if old is not None and new is not None else None
        return mappers[file]

    def text_at(rev: str, file: str, offset: int, length: int) -> str:
        data = show(root, rev, file, cache) or b""
        return data[offset:offset + length].decode("utf-8", errors="replace")

    for (file, offset), site in sorted(old_sites.items()):
        written = text_at(options.old, file, offset, site["length"])
        if written not in swap.SWAP:
            notes["generated (old)"] += 1
            continue
        where = f"{file}:{site['line']}"
        verdicts = {swap.classify(path, written, left, right) for path, left, right in site["typings"]}
        category = sorted(verdicts)[0][0] if len({c for c, _ in verdicts}) == 1 else "stop"
        m = mapper(file)
        target = m.map_operator(offset) if m else None
        new = new_sites.get((file, target)) if target is not None else None
        new_written = text_at(options.new, file, target, 3).rstrip() if target is not None else None
        if new_written is not None:
            new_written = next((op for op in ("===", "!==", "==", "!=") if new_written.startswith(op)), None)
        if target is not None:
            claimed.add((file, target))
        if category == "stop":
            hands.append(f"{where}: old typing stopped; new: {new_written} "
                         f"{new_class(new) if new else 'untyped'}")
            continue
        if category == "swap":
            notes["swapped"] += 1
            if new is None:
                failures.append(f"{where}: old class '{written}' has no new site at the shared place")
                continue
            expected = swap.SWAP[written]
            kind = new_class(new)
            if new_written != expected or kind is None:
                failures.append(f"{where}: old class '{written}' is now '{new_written}' typed {new['typings']}")
            elif written in ("==", "!=") and kind not in ("identity", "optional"):
                failures.append(f"{where}: old class identity '{written}' is now '{new_written}' as {kind}")
            elif written in ("===", "!==") and kind not in ("equals", "optional", "nil"):
                failures.append(f"{where}: old class equals '{written}' is now '{new_written}' as {kind}")
            continue
        if category == "fix":
            notes["fixed by E0597"] += 1
            if new is not None and (new_written not in ("==", "!=") or new_class(new)):
                failures.append(f"{where}: old '{written}' on a value is now '{new_written}' typed {new['typings']}")
            continue
        # keep
        notes["kept"] += 1
        if new is None:
            if target is None:
                failures.append(f"{where}: old '{written}' ({sorted(verdicts)[0][1]}) has no shared place")
            else:
                failures.append(f"{where}: old '{written}' ({sorted(verdicts)[0][1]}) is not lowered now")
            continue
        if new_written != written:
            failures.append(f"{where}: value site '{written}' changed to '{new_written}'")
        elif new_class(new) and new_class(new) != "nil" and sorted(verdicts)[0][1] != "a law's equation":
            failures.append(f"{where}: '{written}' kept its text but is now a class comparison {new['typings']}")

    for (file, offset), site in sorted(new_sites.items()):
        if (file, offset) in claimed or new_class(site) in (None, "nil"):
            continue
        m = mapper(file)
        if m is None:
            notes["new file"] += 1
            continue
        # A class site where the old compiler typed nothing: in shared text
        # it is a failure, in new text (a test of the change) it is not.
        old_data = show(root, options.old, file, cache) or b""
        new_data = show(root, options.new, file, cache) or b""
        line = new_data.count(b"\n", 0, offset)
        new_line = new_data.splitlines(keepends=True)[line] if line < len(new_data.splitlines()) else b""
        if new_line in old_data.splitlines(keepends=True):
            failures.append(f"{file}:{site['line']}: new class site in text the old tree has, untyped there")
        else:
            notes["new text"] += 1

    print("checked: " + ", ".join(f"{k} {v}" for k, v in sorted(notes.items())))
    print(f"failures: {len(failures)}; hand places: {len(hands)}")
    for line in failures:
        print("FAIL " + line)
    for line in hands:
        print("HAND " + line)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
