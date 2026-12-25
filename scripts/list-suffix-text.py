#!/usr/bin/env python3
"""Rewrite the retired list suffix `T[list]` as `List<T>` in text the compiler does not read.

`neura check --fix` rewrites the suffix in Neura source (E0297), and
`scripts/migrate.py list-type` takes it through the repository. Some text
holds Neura types that neither reaches: the generators and tests that build
Neura source out of pieces, the C++ and JavaScript that name a type in a
comment or a string. This script rewrites each `[list]` on the lines it is
given, by text alone:

- the element runs back from `[list]` over array suffixes `[]` (`T[][list]`
  is `List<T[]>`), then over one balanced `(...)` or a name with its type
  arguments, `Map<K, V>`; `->` is an arrow, not a closing angle bracket, so
  `(func() -> int)[list]` is `List<(func() -> int)>`;
- the leftmost suffix is rewritten first, so `Map<string, int[list]>[list]`
  is `List<Map<string, List<int>>>`;
- a `[list]` with no element before it on its line (`let a = [list];`, a
  call `f(x)[list]`, an unbalanced bracket) is left as it is and counted.

Every rewrite removes one `[list]`, and between rewrites the search only
moves forward past the suffixes it leaves alone, so a line is finished
after at most one pass per suffix.

Usage: list-suffix-text.py FILE[:LINE,LINE...] ...   (no lines: every line)

It prints each suffix it left alone, with its file and line, and exits 1
when it left one.
"""

from __future__ import annotations

import pathlib
import re
import sys

SUFFIX = "[list]"
NAME = re.compile(r"[A-Za-z_$][\w.$]*$")


def element_start(text: str, end: int) -> int | None:
    """Where the element type that ends at `end` begins, or None."""
    i = end
    # Array suffixes of the element: `T[]` in `T[][list]`.
    while text.endswith("[]", 0, i):
        i -= 2
    if i > 0 and text[i - 1] in ")>":
        depth = 0
        k = i - 1
        while k >= 0:
            c = text[k]
            if c == ">" and k > 0 and text[k - 1] == "-":
                k -= 2
                continue
            if c in ")>]":
                depth += 1
            elif c in "(<[":
                depth -= 1
                if depth == 0:
                    break
            k -= 1
        if k < 0 or text[k] != {")": "(", ">": "<"}[text[i - 1]]:
            return None
        if text[k] == "(":
            # A parenthesized type: a tuple, or a function type in
            # parentheses. After a name it is a call, not a type.
            return None if k > 0 and re.match(r"[\w.$]", text[k - 1]) else k
        i = k
    match = NAME.search(text, 0, i)
    if match is None or match.end() != i:
        return None
    start = match.start()
    return start if start < end else None


def convert(text: str) -> tuple[str, int]:
    """The text with each suffix it can rewrite rewritten, and how many it left."""
    position = 0
    while (at := text.find(SUFFIX, position)) != -1:
        start = element_start(text, at)
        if start is None:
            position = at + len(SUFFIX)
            continue
        text = text[:start] + "List<" + text[start:at] + ">" + text[at + len(SUFFIX):]
        position = 0
    return text, text.count(SUFFIX)


def main(arguments: list[str]) -> int:
    left_alone = 0
    for argument in arguments:
        # The lines follow the last colon, and only when digits do: the colon
        # after a Windows drive letter is part of the path.
        path, _, numbers = argument.rpartition(":")
        if not path or not all(n.isdigit() for n in numbers.split(",")):
            path, numbers = argument, ""
        wanted = {int(n) for n in numbers.split(",")} if numbers else None
        file = pathlib.Path(path)
        lines = file.read_text(encoding="utf-8").split("\n")
        for number, line in enumerate(lines, 1):
            if (wanted is None or number in wanted) and SUFFIX in line:
                lines[number - 1], left = convert(line)
                if left:
                    left_alone += left
                    print(f"{path}:{number}: left {left} '[list]' alone: {line.strip()[:120]}")
        file.write_text("\n".join(lines), encoding="utf-8")
    return 1 if left_alone else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
