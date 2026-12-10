#!/usr/bin/env python3
"""Check that a source migration leaves every program's image and lowered form unchanged.

A change of spelling only (a retired form rewritten by `neura check --fix`)
must build every program of the corpus to the same image and lower every
declaration it loads to the same NeuraIR. This script builds each tracked
`.nra` file under tests/, examples/ and templates/ (and stdlib/ with
--include-stdlib) at two Git revisions, each with its own compiler and its
own standard library, and compares:

1. the images built with `--no-source-map`: byte for byte;
2. the images built with the source map: every section but `SMAP` byte for
   byte, and in `SMAP` every record but its line and column (with
   --exact-source-map, `SMAP` byte for byte too; --ignore-section drops a
   section from the comparison, such as `NAME` for a rename of locals);
3. the NeuraIR listings, `neura emit-ir --no-optimize`, of each program and
   of a whole-library program that the script writes at each revision (one
   `import` of every public module of that revision's stdlib/, and of a
   module it adds to the scratch tree's library that imports every internal
   module), with source positions set aside (see Listings below).

It then reports, for each site the commit rewrote, whether an image holds
it (see Sites below).

What each check shows, and what it does not:

- Images (1, 2): the code that the corpus programs run is unchanged. An
  image holds only what its program reaches: a generic body that nothing
  instantiates and a function that nothing calls are not in any image, so
  this check cannot see an edit there.
- Listings (3): lowering gave the same operations, types and symbols for
  every declaration of every file a program or the whole-library program
  loads, including uninstantiated generic bodies and functions nothing
  calls. It does not see: a file that no listing loads (it prints the
  library files no listing holds, and a site in one is a failure, to be
  read by hand); a program that does not lower at either
  revision, such as a rejection test (counted, with its build); text that
  never reaches NeuraIR, such as a comment; what happens after lowering
  (specialization, optimization and conversion are covered by the image
  check only, for what the images hold); and source positions, which it
  sets aside on purpose.
- `check-expectation-shift.py` (run by migrate.py): a re-blessed `.stderr`
  changed only where the source it quotes changed. That shows the
  expectation is consistent with the edit, not that the edit is right: a
  wrong rewrite in a rejection test is quoted back and accepted.
- `migrate.py --verify`: the commit is the script's output, apart from the
  files changed by hand. It says nothing about meaning.

Listings. A listing line ends with its span, ` at "<file>":LINE:COLUMN`, and
attributes and tables print spans as `span("<file>":LINE:COLUMN+LENGTH)` and
`+LENGTH`; an anonymous class is named after where it is written
(`...@<file>.nra:LINE:COLUMN`). All of these are removed before the
comparison, with the scratch tree's directory, so that a moved line or
column is not a difference and a changed operation, type, name, symbol or
order is. Quoted program text, such as a string literal, is never changed,
even where it reads like a position. When two listings differ, the script explains the difference: it
renames each symbol `%N` and type `Name#N` after its owners, kind and name
(not its number, which an added symbol shifts), and compares each symbol
and each body under that name. A class written without a name is named
without its position there too, and is told from another of the same shape
in the same owner by its place among them. Every line that still differs is attributed
to the source line of its span (or of the nearest line above it in its body
that has one), at TIP, or at BASE moved to TIP by the commit's diff. A
category whose rewrite changes the lowered form names, with --expected, the
TIP sites (`path:line` per line; `#` starts a comment) where a difference is
expected: a difference attributed to a listed site is accepted, and any
other is a failure. With no list, every difference is a failure.
--expect-split-imports adds the sites of the import category itself: where
the commit wrote `let.promote name = import:M;` as `import M as name;` and
`import * from M;` (or `import extensions from M;`), the second statement is
one more import symbol, and the script takes those lines from the diff. So
that the added symbol does not rename the others, an import without a name
of its own is named after the module it imports, and a descriptor global,
which the compiler names after the number of symbols before it, is compared
without that number, as the linker reads it.
--expect-byte-casts adds the sites of the char-literal category's typed
fixes: where a hunk of the commit removed a character literal and added a
line that converts a byte literal, `b'A' as T` for an integer type T, the
listing holds a `convert` of the `uint8` literal where the old one had an
integer of type T (the image is the same), and the script takes those added
lines from the diff.
--expected-images accepts, besides, an image that differs in a program
whose listing differs only at --expected sites: a category whose rewrite
drops what the image records of a declaration, such as an attribute, names
those declarations' sites. Every other image must still be the same.

Sites. A site is a line of a `.nra` file that the commit changed, from `git
diff BASE TIP`. A site is in an image when the declaration around it (the
innermost function or initializer body of the TIP listing whose lines,
from its tags to its last operation, contain the site) holds the start of
a block that some image's source map records. The source map records only
where each block starts, so it alone cannot place a site on a tag or a
header line; the listing's declaration extents do. A function that the
optimizer inlined into every caller has no block of its own in an image,
so a site in it counts as in no image. The script lists the sites in no
image, in a body or on a declaration's line of a listing (only the listing
comparison covers them), and the sites in no listing at all (no check here
covers them, as for a comment in a file that nothing loads).

Each revision is extracted with `git archive` into the same scratch
directory, one after the other, so that nothing that depends on an absolute
path differs. The compiler finds its standard library beside itself
(`<tree>/build/neura` uses `<tree>/stdlib`), so each binary is staged, with
its `lib/neura`, as `build/neura` of its revision's tree: hard links where
the file system allows them, copies otherwise. When listings differ, BASE
is extracted again to list them once more for the explanation.

The script prints how many programs it built at both revisions and how many
it could not build at either, and fails when the two sets differ, when a
program exists at only one revision, when any pair of images differs, or
when any listing differs outside the --expected sites.

Usage:
  check-migration-images.py BASE TIP --neura BIN [--neura-base BIN]
      [--jobs N] [--shard K/N] [--exact-source-map] [--ignore-section TAG]
      [--include-stdlib] [--scratch DIR] [--paths PREFIX...]
      [--expected FILE] [--expected-images] [--expect-split-imports] [--expect-byte-casts]
      [--library-modules PREFIX...]
      [--no-library-program]

`--neura` is the compiler for TIP, and for BASE too unless --neura-base
names another. `--shard K/N` checks every N-th program from the K-th
(1-based), to split a long run; the whole-library program is in shard 1.
`--library-modules` keeps only the modules whose names start with one of
the prefixes in the whole-library program. The exit status is 0 when every
check passes and 1 otherwise.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import difflib
import gzip
import hashlib
import io
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CORPUS = ("tests/", "examples/", "templates/")
LIBRARY_PROGRAM = "migration-library-program.nra"
# The library module, added to the scratch tree only, that imports every
# internal module for the whole-library program.
LIBRARY_CHECK = "Std.MigrationLibraryCheck"
TIMEOUT = 300
# The whole-library program's listing is tens of megabytes.
LIBRARY_TIMEOUT = 1800
HEADER = struct.Struct("<4sHHIIQ")
DIRECTORY = struct.Struct("<4sIQQ")
QUOTED = r'"(?:[^"\\]|\\.)*"'
# A line's own span ends it (ir_print.cpp, print_span; non_nil_uses adds the
# length).
SPAN_AT = re.compile(r' at (' + QUOTED + r'):(\d+):\d+(?:\+\d+)?$')
SPAN_VALUE = re.compile(r'span\((' + QUOTED + r'):(\d+):\d+\+\d+\)')
ANONYMOUS = re.compile(r'@([^\s"@:/\\]+\.nra):\d+:\d+')
ANONYMOUS_ATTRIBUTE = ("class.anonymous([true, ", "class.anonymous([false, ")
SYMBOL = re.compile(r'^  %(\d+) (\S+) (' + QUOTED + r')')
OWNER = re.compile(r' owner=%(\d+)')
BODY = re.compile(r'^body %(\d+) \{$')
TABLE = re.compile(r'^([a-z_]+) \{$')
# A symbol's number: `%N`, and the `#N` that ends a type whose name is a
# symbol's (ir_print.cpp, print_type). A type's name may end in any character:
# a class written without a name is `class(a: int32)#N`.
REFERENCE = re.compile(r'(?<![\w%])%(\d+)|(?<=\S)#(\d+)')
# An import without a name of its own (a wildcard, a listed import, an
# extension set): the module it imports follows its name.
ANONYMOUS_IMPORT = "$import"
IMPORT_TARGET = re.compile(r' : [\w.$]+#(\d+)')
# A descriptor global is named after the number of symbols before it
# (lowering_ui.inc); the linker reads the name without the number
# (linker.cpp, ui_descriptor_name), and so does the comparison.
DESCRIPTOR = re.compile(r'^\$ui_descriptor\d+$')
DESCRIPTOR_QUOTED = re.compile(r'"\$ui_descriptor\d+"')
DESCRIPTOR_BYTES = re.compile(rb'\$ui_descriptor\d+')


class ImageError(Exception):
    """An image whose section directory cannot be read."""


def sections(data: bytes) -> dict[str, bytes]:
    """The sections of an NVR image by tag (docs/runtime/NVR.md, File header)."""
    if len(data) < HEADER.size:
        raise ImageError("shorter than the header")
    magic, _major, _minor, _profile, count, size = HEADER.unpack_from(data, 0)
    if magic != b"NEUR" or size != len(data):
        raise ImageError("not an NVR image")
    result = {}
    for index in range(count):
        at = HEADER.size + index * DIRECTORY.size
        if at + DIRECTORY.size > len(data):
            raise ImageError("truncated section directory")
        tag, _flags, offset, length = DIRECTORY.unpack_from(data, at)
        if offset + length > len(data):
            raise ImageError(f"section {tag!r} beyond the end")
        result[tag.decode("ascii", "replace")] = data[offset:offset + length]
    return result


def source_map_records(data: bytes) -> list[tuple[int, int, str, int, int]]:
    """The records of an `SMAP` section: `function:u32, block:u32, path:text,
    line:u32, column:u32`, a vector of them (docs/runtime/NVR.md, Imports and
    optional source maps)."""
    if len(data) < 4:
        raise ImageError("SMAP shorter than its count")
    (count,) = struct.unpack_from("<I", data, 0)
    at = 4
    records = []
    for _ in range(count):
        if at + 12 > len(data):
            raise ImageError("truncated SMAP record")
        function, block, length = struct.unpack_from("<III", data, at)
        at += 12
        path = data[at:at + length]
        at += length
        if at + 8 > len(data):
            raise ImageError("truncated SMAP record")
        line, column = struct.unpack_from("<II", data, at)
        at += 8
        records.append((function, block, path.decode("utf-8", "replace"), line, column))
    if at != len(data):
        raise ImageError("trailing bytes after the SMAP records")
    return records


def source_map_without_positions(data: bytes) -> bytes:
    """The `SMAP` section with every record's line and column removed."""
    out = bytearray(data[:4])
    for function, block, path, _line, _column in source_map_records(data):
        encoded = path.encode("utf-8")
        out += struct.pack("<III", function, block, len(encoded)) + encoded
    return bytes(out)


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def image_digests(data: bytes, exact_source_map: bool, ignored: set[str]) -> dict[str, str]:
    """What the comparison of two source-mapped images looks at."""
    result = {}
    for tag, body in sections(data).items():
        if tag in ignored:
            continue
        if tag == "SMAP" and not exact_source_map:
            body = source_map_without_positions(body)
        if tag == "NAME":
            # A descriptor global's number is the count of symbols before it,
            # which one more import raises. The name's length stays in the
            # record, so a count with more digits is still a difference.
            body = DESCRIPTOR_BYTES.sub(b"$ui_descriptor", body)
        result[tag] = digest(body)
    return result


def compare_digests(base: dict[str, str], tip: dict[str, str]) -> list[str]:
    """The sections that differ, by tag."""
    return sorted(tag for tag in set(base) | set(tip) if base.get(tag) != tip.get(tag))


# Listings ------------------------------------------------------------------

def unquote(text: str) -> str:
    """The text of a quoted string as print_quoted writes it (ir_print.cpp)."""
    escapes = {"n": "\n", "r": "\r", "t": "\t"}

    def one(match: re.Match) -> str:
        escaped = match.group(1)
        return chr(int(escaped[1:], 16)) if len(escaped) == 3 else escapes.get(escaped, escaped)

    return re.sub(r'\\(x[0-9a-f]{2}|.)', one, text[1:-1])


def without_positions(line: str, tree: str) -> str:
    """A listing line with its spans, anonymous-class positions and the scratch
    tree's directory removed.

    Quoted text is program text (a string literal, a literal's digits, an
    operator, a tag's argument, a host binding's name) and is never changed,
    except for the two quoted names that hold a position: a symbol's name (an
    anonymous class is named `class(...)@<file>.nra:LINE:COLUMN`, and a file
    after its path) and the name in a `class.anonymous` attribute. A span's
    own quoted path goes with its span: the line's own at its end, and an
    attribute's `span(...)`, whose opening quote no quoted text can hold
    unescaped."""
    line = SPAN_AT.sub("", line)
    line = SPAN_VALUE.sub("span()", line)
    parts = re.split("(" + QUOTED + ")", line)
    named = SYMBOL.match(line) is not None
    for index, part in enumerate(parts):
        if index % 2 == 0 or (index == 1 and named) or parts[index - 1].endswith(ANONYMOUS_ATTRIBUTE):
            part = ANONYMOUS.sub(r"@\1", part)
            parts[index] = strip_tree(part, tree)
    return "".join(parts)


def strip_tree(text: str, tree: str) -> str:
    """`text` without the tree's path wherever it occurs, compared as
    relative() compares it: with '/' between its parts, as a listing writes
    them on every host, and ignoring case on Windows."""
    if not tree:
        return text
    parts = re.split(r"[\\/]", tree)
    pattern = r"[\\/]".join(re.escape(part) for part in parts)
    return re.sub(pattern, "", text, flags=re.IGNORECASE if os.name == "nt" else 0)


def relative(path: str, tree: str) -> str:
    """A path of a listing relative to the tree, with '/' between its parts.

    A listing writes '/' in its paths on every host, and the tree's own path
    has the host's separator, so the two are compared with '/' in both. On
    Windows the comparison ignores case, as the file system does."""
    path = path.replace("\\", "/")
    tree = tree.replace("\\", "/")
    if tree and (path.startswith(tree) or (os.name == "nt" and path.lower().startswith(tree.lower()))):
        path = path[len(tree):]
    return path


def span_of(line: str, tree: str) -> tuple[str, int] | None:
    """The file (relative to the tree) and line of a listing line's own span."""
    match = SPAN_AT.search(line)
    if not match:
        return None
    return relative(unquote(match.group(1)), tree), int(match.group(2))


def listing_digest(lines, tree: str) -> str:
    """The digest of a listing with positions set aside."""
    hasher = hashlib.sha256()
    for line in lines:
        hasher.update(without_positions(line.rstrip("\n"), tree).encode("utf-8"))
        hasher.update(b"\n")
    return hasher.hexdigest()


class Listing:
    """A listing read into symbols and bodies, under names that do not depend
    on symbol numbers."""

    def __init__(self, lines, tree: str):
        self.tree = tree
        self.symbols: dict[int, str] = {}
        owners: dict[int, int] = {}
        described: dict[int, tuple[str, str]] = {}
        # An anonymous import and the symbol it imports.
        targets: dict[int, int] = {}
        self.bodies: dict[int, list[str]] = {}
        # The tables after the bodies (nil_results, non_nil_uses).
        self.tables: dict[str, list[str]] = {}
        current = None
        table = None
        for raw in lines:
            line = raw.rstrip("\n")
            if current is not None:
                if line == "}":
                    current = None
                else:
                    self.bodies[current].append(line)
                continue
            if table is not None:
                if line == "}":
                    table = None
                else:
                    self.tables[table].append(line)
                continue
            symbol = SYMBOL.match(line)
            if symbol:
                number = int(symbol.group(1))
                # A class without a name is named after where it is written;
                # the position is set aside here as it is in every line, and
                # the class keeps its place among the owner's classes of the
                # same shape.
                text = ANONYMOUS.sub(r"@\1", strip_tree(unquote(symbol.group(3)), tree))
                if symbol.group(2) == "global" and DESCRIPTOR.match(text):
                    text = "$ui_descriptor"
                    line = line[:symbol.start(3)] + DESCRIPTOR_QUOTED.sub('"$ui_descriptor"', symbol.group(3)) \
                        + line[symbol.end():]
                self.symbols[number] = line
                described[number] = (symbol.group(2), text)
                owner = OWNER.search(line[symbol.end():])
                if owner:
                    owners[number] = int(owner.group(1))
                target = IMPORT_TARGET.match(line[symbol.end():])
                if target and symbol.group(2) == "import" and text == ANONYMOUS_IMPORT:
                    targets[number] = int(target.group(1))
                continue
            body = BODY.match(line)
            if body:
                current = int(body.group(1))
                self.bodies[current] = []
                continue
            named = TABLE.match(line)
            if named and named.group(1) != "symbols":
                table = named.group(1)
                self.tables.setdefault(table, [])
        # A symbol's name: its owners' names, its kind and name, and its place
        # among the symbols of the same owner, kind and name. An anonymous
        # import is named after what it imports as well, so that one more
        # import in a file does not rename the file's other imports.
        siblings: dict[tuple, int] = {}
        ordinal: dict[int, int] = {}
        for number in sorted(described):
            if number in targets:
                continue
            key = (owners.get(number), *described[number])
            ordinal[number] = siblings.get(key, 0)
            siblings[key] = ordinal[number] + 1
        self.names: dict[int, str] = {}

        def name(number: int) -> str:
            if number in self.names:
                return self.names[number]
            chain = []
            seen = set()
            at = number
            while at is not None and at in described and at not in seen:
                seen.add(at)
                kind, text = described[at]
                chain.append(f"{kind} {text!r}" + (f" [{ordinal[at]}]" if ordinal.get(at) else ""))
                at = owners.get(at)
            self.names[number] = " / ".join(reversed(chain)) if chain else f"%{number}"
            return self.names[number]

        for number in sorted(described):
            if number not in targets:
                name(number)
        for number in sorted(targets):
            kind, text = described[number]
            imported = self.names.get(targets[number], f"%{targets[number]}")
            described[number] = (kind, f"{text} of {imported}")
            key = (owners.get(number), *described[number])
            ordinal[number] = siblings.get(key, 0)
            siblings[key] = ordinal[number] + 1
        for number in sorted(targets):
            name(number)

    def canonical(self, line: str) -> str:
        """A line with positions removed and every symbol number replaced by
        the symbol's name. Quoted text is left as it is."""
        line = without_positions(line, self.tree)
        parts = re.split("(" + QUOTED + ")", line)
        for index in range(0, len(parts), 2):
            parts[index] = REFERENCE.sub(
                lambda m: ("%{" + self.names.get(int(m.group(1)), m.group(1)) + "}") if m.group(1) is not None
                else ("#{" + self.names.get(int(m.group(2)), m.group(2)) + "}"), parts[index])
        return "".join(parts)

    def items(self) -> dict[str, tuple[list[str], list[tuple[str, int] | None]]]:
        """Each symbol, body and table by name, and the order of the symbols and
        of the bodies: its canonical lines and, per line, the span it is
        attributed to (its own, or the nearest above it in the body)."""
        result = {}
        symbol_spans = {number: span_of(line, self.tree) for number, line in self.symbols.items()}
        result["order of symbols"] = ([self.names[number] for number in self.symbols],
                                      [symbol_spans[number] for number in self.symbols])
        result["order of bodies"] = ([self.names.get(owner, f"%{owner}") for owner in self.bodies],
                                     [symbol_spans.get(owner) for owner in self.bodies])
        for name, lines in self.tables.items():
            result[f"table {name}"] = ([self.canonical(line) for line in lines],
                                       [span_of(line, self.tree) for line in lines])
        for number, line in self.symbols.items():
            result[f"symbol {self.names[number]}"] = ([self.canonical(line)], [symbol_spans[number]])
        for owner, lines in self.bodies.items():
            canonical = []
            spans = []
            last = None
            for line in lines:
                canonical.append(self.canonical(line))
                last = span_of(line, self.tree) or last
                spans.append(last)
            result[f"body {self.names.get(owner, f'%{owner}')}"] = (canonical, spans)
        return result


class LineMap:
    """Moves a BASE line of a file to TIP by the unified diff of that file."""

    def __init__(self, hunks: list[tuple[int, int, int, int]]):
        self.hunks = sorted(hunks)

    def lines(self, base_line: int) -> range:
        """The TIP lines a BASE line became: one line, or a changed hunk's lines."""
        shift = 0
        for old_start, old_count, new_start, new_count in self.hunks:
            # A count of 0 puts the hunk after its start line, as git writes it.
            first = new_start if new_count else new_start + 1
            if old_count and old_start <= base_line < old_start + old_count:
                return range(first, first + max(new_count, 1))
            if base_line < old_start or (old_count == 0 and base_line == old_start):
                break
            shift = (new_start + (new_count or 1)) - (old_start + (old_count or 1))
        return range(base_line + shift, base_line + shift + 1)


HUNK = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")


def diff_hunks(text: str) -> dict[str, list[tuple[int, int, int, int]]]:
    """The hunks of `git diff -U0` output, by TIP path."""
    result: dict[str, list] = {}
    path = None
    for line in text.splitlines():
        if line.startswith("+++ "):
            path = None if line[4:] == "/dev/null" else line[4:].removeprefix("b/")
            if path is not None:
                result.setdefault(path, [])
        elif path is not None:
            match = HUNK.match(line)
            if match:
                old_start, old_count, new_start, new_count = match.groups()
                result[path].append((int(old_start), 1 if old_count is None else int(old_count),
                                     int(new_start), 1 if new_count is None else int(new_count)))
    return result


def sites_of(hunks: dict[str, list[tuple[int, int, int, int]]]) -> list[tuple[str, int]]:
    """The TIP lines the diff changed; a hunk that only removes lines is the
    TIP line after it."""
    result = set()
    for path, entries in hunks.items():
        for _old_start, _old_count, new_start, new_count in entries:
            if new_count == 0:
                result.add((path, new_start + 1))
            result.update((path, line) for line in range(new_start, new_start + new_count))
    return sorted(result)


def explain(base: Listing, tip: Listing, maps: dict[str, LineMap],
            expected: set[tuple[str, int]]) -> tuple[list[str], int]:
    """The differences between two listings that no expected site explains,
    and how many lines an expected site explained."""
    base_items = base.items()
    tip_items = tip.items()
    problems = []
    excused = 0

    def place(span: tuple[str, int] | None, from_base: bool) -> list[tuple[str, int]]:
        if span is None:
            return []
        path, line = span
        if not from_base:
            return [(path, line)]
        moved = maps[path].lines(line) if path in maps else range(line, line + 1)
        return [(path, at) for at in moved]

    def report(item: str, text: str, span, from_base: bool) -> None:
        nonlocal excused
        places = place(span, from_base)
        if any(where in expected for where in places):
            excused += 1
            return
        where = f"{places[0][0]}:{places[0][1]}" if places else "no source line"
        side = "BASE" if from_base else "TIP"
        problems.append(f"{where}: {item}: {side} {text.strip()}")

    for item in sorted(set(base_items) | set(tip_items)):
        old = base_items.get(item, ([], []))
        new = tip_items.get(item, ([], []))
        if old[0] == new[0]:
            continue
        matcher = difflib.SequenceMatcher(a=old[0], b=new[0], autojunk=False)
        for tag, i1, i2, j1, j2 in matcher.get_opcodes():
            if tag == "equal":
                continue
            for index in range(i1, i2):
                report(item, old[0][index], old[1][index], True)
            for index in range(j1, j2):
                report(item, new[0][index], new[1][index], False)
    return problems, excused


# Sites and images -----------------------------------------------------------

def extents(lines, tree: str, files: set[str]) -> tuple[list[tuple[str, int, int]], set[tuple[str, int]]]:
    """The extent of each function body in the given files, from the first line
    of its owner's tags and span to the last line of its operations, each line
    of the other bodies, and the lines of the files' declarations and their
    tags."""
    declared = set()
    symbol_lines: dict[int, tuple[str, int]] = {}
    kinds: dict[int, str] = {}
    current = None
    found: dict[int, list] = {}
    lines_of: dict[int, set] = {}
    for raw in lines:
        line = raw.rstrip("\n")
        if current is not None:
            if line == "}":
                current = None
                continue
            span = span_of(line, tree)
            if span and span[0] in files:
                lines_of.setdefault(current, set()).add(span)
                entry = found.setdefault(current, [span[0], span[1], span[1]])
                if entry[0] == span[0]:
                    entry[1] = min(entry[1], span[1])
                    entry[2] = max(entry[2], span[1])
            continue
        symbol = SYMBOL.match(line)
        if symbol:
            kinds[int(symbol.group(1))] = symbol.group(2)
            span = span_of(line, tree)
            # A file's symbol is at its first line, which declares nothing.
            if span and span[0] in files and symbol.group(2) != "file":
                first = span[1]
                declared.add(span)
                for value in SPAN_VALUE.finditer(line):
                    path = relative(unquote(value.group(1)), tree)
                    if path == span[0]:
                        first = min(first, int(value.group(2)))
                        declared.add((path, int(value.group(2))))
                symbol_lines[int(symbol.group(1))] = (span[0], first)
            continue
        body = BODY.match(line)
        if body:
            current = int(body.group(1))
    result = []
    for owner, (path, low, high) in found.items():
        if kinds.get(owner) != "function":
            # A module's, class's or file's body holds the initializers of its
            # members, spread among its other declarations: each of its lines
            # is an extent of its own.
            result += [(file, at, at) for file, at in sorted(lines_of[owner])]
            continue
        if owner in symbol_lines and symbol_lines[owner][0] == path:
            low = min(low, symbol_lines[owner][1])
        result.append((path, low, high))
    return result, declared


def innermost(spans: list[tuple[str, int, int]], path: str, line: int) -> tuple[str, int, int] | None:
    """The smallest extent of `path` that contains `line`."""
    best = None
    for extent in spans:
        if extent[0] == path and extent[1] <= line <= extent[2]:
            if best is None or extent[2] - extent[1] < best[2] - best[1]:
                best = extent
    return best


def in_files(path: str, files) -> bool:
    """Whether a source map path, relative to the image's source directory,
    names one of the files."""
    path = path.replace("\\", "/")
    return any(file == path or file.endswith("/" + path) for file in files)


def live_extents(spans: list[tuple[str, int, int]], records: list[tuple[int, int, str, int, int]]) -> set:
    """The extents of one program that hold the start of a block its image's
    source map records. A record's path is relative to the image's source
    directory, so it names the program's file whose path ends with it."""
    by_file: dict[str, list] = {}
    for extent in spans:
        by_file.setdefault(extent[0], []).append(extent)
    live = set()
    for _function, _block, path, line, _column in records:
        path = path.replace("\\", "/")
        for file in by_file:
            if file == path or file.endswith("/" + path):
                extent = innermost(by_file[file], file, line)
                if extent:
                    live.add(extent)
                    break
    return live


def site_report(sites: list[tuple[str, int]], spans: set, declared: set, live: set) -> tuple[list, list, list]:
    """The sites in an image, those in a listing only (in a body no image
    holds, or on a declaration's line outside its body), and those in no
    listing."""
    in_image, listing_only, outside = [], [], []
    by_file: dict[str, list] = {}
    for extent in spans:
        by_file.setdefault(extent[0], []).append(extent)
    for path, line in sites:
        extent = innermost(by_file.get(path, []), path, line)
        if extent is not None and extent in live:
            in_image.append((path, line))
        elif extent is not None or (path, line) in declared:
            listing_only.append((path, line))
        else:
            outside.append((path, line))
    return in_image, listing_only, outside


# Programs -------------------------------------------------------------------

def tracked_programs(revision: str, include_stdlib: bool, prefixes: list[str], root: Path = ROOT) -> list[str]:
    output = subprocess.check_output(["git", "ls-tree", "-r", "-z", "--name-only", revision], cwd=root)
    roots = CORPUS + (("stdlib/",) if include_stdlib else ())
    names = [entry.decode("utf-8") for entry in output.split(b"\0") if entry.endswith(b".nra")]
    return sorted(name for name in names
                  if name.startswith(roots) and (not prefixes or name.startswith(tuple(prefixes))))


def pascal(text: str) -> str:
    out = []
    upper = True
    for character in text:
        if character == "-":
            upper = True
            continue
        out.append(character.upper() if upper and "a" <= character <= "z" else character)
        upper = False
    return "".join(out)


def module_path(name: str) -> str:
    """The library path of a module name (src/cli/module_path.hpp)."""
    path = ""
    component = 0
    for index, character in enumerate(name):
        if character == ".":
            path += "/"
            component = index + 1
        elif "A" <= character <= "Z":
            followed_by_lower = index + 1 < len(name) and "a" <= name[index + 1] <= "z"
            previous = name[index - 1] if index else ""
            if index > component and (not ("A" <= previous <= "Z") or followed_by_lower) and previous != "_":
                path += "-"
            path += character.lower()
        else:
            path += "-" if character == "_" else character
    return path + ".nra"


def library_modules(library: Path, internal: bool = False) -> list[str]:
    """The modules under `library`, as the source loader names them
    (source_loader.cpp, library_modules): std/io/utf8-reader.nra is
    Std.Io.Utf8Reader. A file whose name does not map back to its path is
    left out, and so is an internal module unless `internal` asks for them
    alone."""
    names = []
    for file in sorted((library / "std").rglob("*.nra")):
        relative = file.relative_to(library).as_posix()
        name = ".".join(pascal(part) for part in relative[:-4].split("/"))
        if (name.endswith(".Internal") or ".Internal." in name) != internal:
            continue
        if module_path(name) == relative:
            names.append(name)
    return sorted(names)


def library_program(tree: Path, prefixes: list[str]) -> str:
    """Writes the whole-library program: an import of every public module.
    A program cannot import an internal module, and some are imported by no
    other module (one only by compiler-made code, as a `using` block's
    Std.Io.Internal.CloseOutcome, some by nothing), so the program also
    imports a module that the script adds to the scratch tree's library, as
    the host binding test does, which imports every internal module."""
    chosen = lambda names: [name for name in names if not prefixes or name.startswith(tuple(prefixes))]
    modules = chosen(library_modules(tree / "stdlib"))
    internal = chosen(library_modules(tree / "stdlib", internal=True))
    if internal:
        (tree / "stdlib" / module_path(LIBRARY_CHECK)).write_text(
            "".join(f"import {name} as internal_{index};\n" for index, name in enumerate(internal))
            + f"\nexport let {LIBRARY_CHECK.rsplit('.', 1)[1]} = module (\n);\n", encoding="utf-8")
        modules.append(LIBRARY_CHECK)
    (tree / LIBRARY_PROGRAM).write_text("".join(f"import {name} as _;\n" for name in modules), encoding="utf-8")
    return LIBRARY_PROGRAM


def extract(revision: str, tree: Path, root: Path = ROOT) -> None:
    if tree.exists():
        shutil.rmtree(tree)
    tree.mkdir(parents=True)
    archive = subprocess.run(["git", "archive", "--format=tar", revision], cwd=root,
                             capture_output=True, check=True).stdout
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        tar.extractall(tree, filter="data")


def link_or_copy(source: Path, target: Path) -> None:
    try:
        os.link(source, target)
    except OSError:
        shutil.copy2(source, target)


def stage(neura: Path, tree: Path) -> Path:
    """Places `neura`, the tools beside it and its shared libraries in
    `<tree>/build`. `neura build` runs the tool `neurac` from its own
    directory, so the tools come too: `neurac` and every `neura-<tool>`."""
    build = tree / "build"
    build.mkdir(exist_ok=True)
    staged = build / neura.name
    for tool in neura.parent.iterdir():
        name = tool.name
        if tool.is_file() and (tool == neura or name.startswith(("neurac", "neura-"))):
            link_or_copy(tool, build / name)
    libraries = neura.parent / "lib"
    if libraries.is_dir():
        shutil.copytree(libraries, build / "lib", copy_function=link_or_copy, dirs_exist_ok=True)
    return staged


class Job:
    """What one revision's run needs besides the program."""

    def __init__(self, neura: Path, tree: Path, output: Path, exact: bool, ignored: set[str],
                 site_files: set[str], keep: dict[str, str] | None):
        self.neura = neura
        self.tree = tree
        self.output = output
        self.exact = exact
        self.ignored = ignored
        self.site_files = site_files
        # At TIP: BASE's listing digests; a listing that differs is kept.
        self.keep = keep
        self.prefix = str(tree) + os.sep


def emit_listing(job: Job, name: str, target: Path) -> tuple[int, str]:
    """Lists one program into `target`; its status and its first error line."""
    source = job.tree / name
    environment = dict(os.environ, NEURA_GPU="off")
    with open(target, "wb") as out:
        run = subprocess.run([str(job.neura), "emit-ir", "--no-optimize", source.name], cwd=source.parent,
                             stdout=out, stderr=subprocess.PIPE, env=environment,
                             timeout=LIBRARY_TIMEOUT if name == LIBRARY_PROGRAM else TIMEOUT)
    lines = run.stderr.decode("utf-8", "replace").splitlines()
    return run.returncode, next((line for line in lines if "error" in line), lines[0] if lines else "")


def kept_listing(job: Job, name: str) -> Path:
    return job.output.parent / "listings" / (hashlib.sha1(name.encode("utf-8")).hexdigest()[:16] + ".ir.gz")


def list_one(job: Job, name: str) -> dict:
    """Lists one program; its listing digest, and at TIP its extents in the
    site files, and a copy of a listing that differs from BASE's."""
    key = hashlib.sha1(name.encode("utf-8")).hexdigest()[:16]
    listing = job.output / f"{key}.ir"
    result = {"listing": None, "extents": [], "declared": set(), "files": set(), "live": set(), "error": ""}
    try:
        status, result["error"] = emit_listing(job, name, listing)
        if status != 0:
            return result
        with open(listing, encoding="utf-8", errors="replace") as lines:
            result["listing"] = listing_digest(lines, job.prefix)
        if job.keep is not None:
            with open(listing, encoding="utf-8", errors="replace") as lines:
                result["extents"], result["declared"] = extents(lines, job.prefix, job.site_files)
            with open(listing, encoding="utf-8", errors="replace") as lines:
                result["files"] = {span[0] for span in (span_of(line, job.prefix) for line in lines)
                                   if span and span[0].startswith("stdlib/")}
            if job.keep.get(name) not in (None, result["listing"]):
                target = kept_listing(job, name)
                target.parent.mkdir(parents=True, exist_ok=True)
                with open(listing, "rb") as source, gzip.open(target, "wb") as copy:
                    shutil.copyfileobj(source, copy)
    except subprocess.TimeoutExpired:
        result["listing"] = None
        result["error"] = "timed out"
    finally:
        listing.unlink(missing_ok=True)
    return result


def build_one(job: Job, name: str) -> tuple:
    """Builds one program both ways; returns (status, plain digest, mapped
    digests, error, source map records of the site files)."""
    source = job.tree / name
    key = hashlib.sha1(name.encode("utf-8")).hexdigest()[:16]
    plain = job.output / f"{key}.plain.nvr"
    mapped = job.output / f"{key}.mapped.nvr"
    environment = dict(os.environ, NEURA_GPU="off")
    try:
        first = subprocess.run([str(job.neura), "build", "--no-source-map", source.name, "-o", str(plain)],
                               cwd=source.parent, capture_output=True, timeout=TIMEOUT, env=environment)
        second = subprocess.run([str(job.neura), "build", source.name, "-o", str(mapped)],
                                cwd=source.parent, capture_output=True, timeout=TIMEOUT, env=environment)
    except subprocess.TimeoutExpired:
        return ("timeout", None, None, "timed out", [])
    try:
        if first.returncode != 0 or second.returncode != 0:
            status = "fail" if first.returncode != 0 and second.returncode != 0 else "mixed"
            lines = (first.stderr or second.stderr).decode("utf-8", "replace").splitlines()
            return (status, None, None, next((line for line in lines if "error" in line), lines[0] if lines else ""),
                    [])
        try:
            data = mapped.read_bytes()
            records = []
            if job.keep is not None and job.site_files:
                smap = sections(data).get("SMAP", b"")
                records = [record for record in (source_map_records(smap) if smap else [])
                           if in_files(record[2], job.site_files)]
            return ("ok", digest(plain.read_bytes()), image_digests(data, job.exact, job.ignored), "", records)
        except ImageError as error:
            return ("unreadable", None, None, str(error), [])
    finally:
        for path in (plain, mapped):
            path.unlink(missing_ok=True)


def run_one(job: Job, name: str, build: bool) -> tuple:
    built = build_one(job, name) if build else ("skipped", None, None, "", [])
    listed = list_one(job, name)
    if built[4]:
        listed["live"] = live_extents(listed["extents"], built[4])
    return built, listed


def build_revision(revision: str, neura: Path, scratch: Path, programs: list[str], jobs: int, exact: bool,
                   ignored: set[str], root: Path, library: list[str] | None, site_files: set[str],
                   keep: dict[str, str] | None) -> tuple[dict[str, tuple], dict[str, dict]]:
    tree = scratch / "tree"
    output = scratch / "out"
    extract(revision, tree, root)
    output.mkdir(exist_ok=True)
    staged = stage(neura, tree)
    job = Job(staged, tree, output, exact, ignored, site_files, keep)
    work = [(name, True) for name in programs]
    if library is not None:
        work.append((library_program(tree, library), False))
    builds = {}
    listings = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = {pool.submit(run_one, job, name, build): (name, build) for name, build in work}
        for future in concurrent.futures.as_completed(futures):
            name, build = futures[future]
            built, listed = future.result()
            if build:
                builds[name] = built
            listings[name] = listed
    shutil.rmtree(tree)
    return builds, listings


def compare(base: dict[str, tuple], tip: dict[str, tuple]) -> tuple[list, dict[str, int]]:
    """The problems and the counts of a comparison of two runs. A problem is
    its text, or for an image that differs, the program's name and the text."""
    problems = []
    counts = {"both": 0, "neither": 0, "one": 0, "plain": 0, "mapped": 0}
    for name in sorted(set(base) | set(tip)):
        if name not in base or name not in tip:
            problems.append(f"{name}: exists only at {'TIP' if name in tip else 'BASE'}")
            continue
        old, new = base[name], tip[name]
        old_built, new_built = old[0] == "ok", new[0] == "ok"
        if not old_built and not new_built:
            counts["neither"] += 1
            if old[0] in ("mixed", "unreadable", "timeout") or new[0] in ("mixed", "unreadable", "timeout"):
                problems.append(f"{name}: BASE {old[0]}, TIP {new[0]}: {old[3] or new[3]}")
            continue
        if old_built != new_built:
            counts["one"] += 1
            failed = new if old_built else old
            problems.append(f"{name}: builds only at {'BASE' if old_built else 'TIP'}: {failed[3]}")
            continue
        counts["both"] += 1
        if old[1] != new[1]:
            counts["plain"] += 1
            problems.append((name, f"{name}: images without a source map differ"))
        differing = compare_digests(old[2], new[2])
        if differing:
            counts["mapped"] += 1
            problems.append((name, f"{name}: images with a source map differ in {', '.join(differing)}"))
    return problems, counts


def compare_listings(base: dict[str, dict], tip: dict[str, dict], base_builds: dict[str, tuple],
                     tip_builds: dict[str, tuple]) -> tuple[list[str], list[str], dict]:
    """The programs whose listings differ, the listing problems, and counts.
    The whole-library program must list, and so must a program that builds."""
    differing = []
    problems = []
    counts = {"both": 0, "neither": 0, "one": 0, "differ": 0}
    for name in sorted(set(base) & set(tip)):
        old, new = base[name]["listing"], tip[name]["listing"]
        if old is None and new is None:
            counts["neither"] += 1
            builds = base_builds.get(name, ("", ))[0] == "ok" or tip_builds.get(name, ("", ))[0] == "ok"
            if name == LIBRARY_PROGRAM or builds:
                problems.append(f"{name}: lists at neither revision: {base[name]['error'] or tip[name]['error']}")
        elif old is None or new is None:
            counts["one"] += 1
            failed = base[name] if old is None else tip[name]
            problems.append(f"{name}: lists only at {'TIP' if old is None else 'BASE'}: {failed['error']}")
        else:
            counts["both"] += 1
            if old != new:
                counts["differ"] += 1
                differing.append(name)
    return differing, problems, counts


IMPORT_AS = re.compile(r'^\s*import\s+([\w.]+|' + QUOTED + r')\s+as\s+\w+\s*;\s*$')
IMPORT_FROM = re.compile(r'^\s*import\s+(?:\*|extensions)\s+from\s+([\w.]+|' + QUOTED + r')\s*;\s*$')


def split_imports(text: str) -> set[tuple[str, int]]:
    """The TIP lines of `git diff -U0` output that are the second statement of
    an import written as two: `import * from M;` or `import extensions from
    M;` directly below `import M as name;`, both added by the commit. The
    first statement keeps the declaration the old form made, and the second
    is one more import symbol."""
    result = set()
    path = None
    line = 0
    above = None
    for raw in text.splitlines():
        if raw.startswith("+++ "):
            path = None if raw[4:] == "/dev/null" else raw[4:].removeprefix("b/")
            continue
        hunk = HUNK.match(raw)
        if hunk:
            line = int(hunk.group(3))
            above = None
            continue
        if path is None or not raw.startswith("+"):
            continue
        named = IMPORT_AS.match(raw[1:])
        second = IMPORT_FROM.match(raw[1:])
        if second and above == second.group(1):
            result.add((path, line))
        above = named.group(1) if named else None
        line += 1
    return result


CHARACTER_LITERAL = re.compile(r"(?<![\w'])'(?:\\u\{[0-9A-Fa-f]+\}|\\x[0-9A-Fa-f]{2}|\\[^\n]|[^'\\\n])'")
BYTE_CAST = re.compile(r"(?<![\w'])b'(?:\\x[0-9A-Fa-f]{2}|\\[^\n]|[^'\\\n])' as u?int(?:8|16|32|64)?\b")


def byte_casts(text: str) -> set[tuple[str, int]]:
    """The TIP lines of `git diff -U0` output that convert a byte literal,
    `b'A' as T`, in a hunk that removed a character literal: the typed fixes
    of the char-literal category."""
    result = set()
    path = None
    line = 0
    removed = False
    added: list[tuple[str, int]] = []

    def close() -> None:
        if removed:
            result.update(added)

    for raw in text.splitlines():
        if raw.startswith("+++ "):
            close()
            removed, added = False, []
            path = None if raw[4:] == "/dev/null" else raw[4:].removeprefix("b/")
            continue
        hunk = HUNK.match(raw)
        if hunk:
            close()
            removed, added = False, []
            line = int(hunk.group(3))
            continue
        if path is None or raw.startswith("--- "):
            continue
        if raw.startswith("-"):
            removed = removed or CHARACTER_LITERAL.search(raw[1:]) is not None
        elif raw.startswith("+"):
            if BYTE_CAST.search(raw[1:]):
                added.append((path, line))
            line += 1
    close()
    return result


def read_expected(path: Path | None) -> set[tuple[str, int]]:
    result = set()
    if path is None:
        return result
    for number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        file, _, at = line.rpartition(":")
        if not file or not at.isdigit():
            raise SystemExit(f"{path}:{number}: expected `path:line`, found {raw!r}")
        result.add((file, int(at)))
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("base")
    parser.add_argument("tip")
    parser.add_argument("--neura", required=True, type=Path, help="the compiler built at TIP")
    parser.add_argument("--neura-base", type=Path, help="the compiler built at BASE (default: --neura)")
    parser.add_argument("--jobs", type=int, default=3)
    parser.add_argument("--shard", default="1/1")
    parser.add_argument("--exact-source-map", action="store_true")
    parser.add_argument("--ignore-section", action="append", default=[])
    parser.add_argument("--include-stdlib", action="store_true")
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--paths", nargs="*", default=[])
    parser.add_argument("--expected", type=Path, help="TIP sites where a listing may differ, `path:line` per line")
    parser.add_argument("--expect-split-imports", action="store_true",
                        help="expect a difference at the second statement of each import the commit wrote as two")
    parser.add_argument("--expected-images", action="store_true",
                        help="accept an image that differs where its listing differs only at --expected sites")
    parser.add_argument("--expect-byte-casts", action="store_true",
                        help="expect a difference where the commit wrote a character literal as b'A' as T")
    parser.add_argument("--library-modules", nargs="*", default=[],
                        help="keep only these module prefixes in the whole-library program")
    parser.add_argument("--no-library-program", action="store_true")
    parser.add_argument("--root", type=Path, default=ROOT, help=argparse.SUPPRESS)
    options = parser.parse_args()
    shard, shards = (int(part) for part in options.shard.split("/"))
    if not 1 <= shard <= shards:
        parser.error("--shard expects K/N with 1 <= K <= N")
    root = options.root.resolve()
    expected = read_expected(options.expected)
    tip_neura = options.neura.resolve()
    base_neura = (options.neura_base or options.neura).resolve()
    revisions = {}
    for label, revision in (("BASE", options.base), ("TIP", options.tip)):
        revisions[label] = subprocess.check_output(["git", "rev-parse", "--verify", f"{revision}^{{commit}}"],
                                                   cwd=root, text=True).strip()
    programs = {label: tracked_programs(revision, options.include_stdlib, options.paths, root)
                for label, revision in revisions.items()}
    union = sorted(set(programs["BASE"]) | set(programs["TIP"]))[shard - 1::shards]
    selected = set(union)
    ignored = set(options.ignore_section)
    library = None if options.no_library_program or shard != 1 else options.library_modules
    diff = subprocess.check_output(["git", "diff", "-U0", "--no-ext-diff", "--no-color", revisions["BASE"],
                                    revisions["TIP"], "--", "*.nra"], cwd=root)
    # A test file may hold bytes that are not UTF-8 on purpose; they stay as they are.
    diff = diff.decode("utf-8", "surrogateescape")
    hunks = diff_hunks(diff)
    if options.expect_split_imports:
        splits = split_imports(diff)
        expected |= splits
        print(f"{len(splits)} imports written as two statements; a listing may differ at the second")
    if options.expect_byte_casts:
        casts = byte_casts(diff)
        expected |= casts
        print(f"{len(casts)} lines convert a byte literal that was a character literal; a listing may differ there")
    sites = sites_of(hunks)
    maps = {path: LineMap(entries) for path, entries in hunks.items()}
    site_files = {path for path, _line in sites}
    print(f"BASE {revisions['BASE']}, TIP {revisions['TIP']}; {len(union)} programs (shard {shard}/{shards})"
          + ("" if library is None else ", and the whole-library program")
          + f"; {len(sites)} changed lines in {len(site_files)} .nra files")
    scratch = options.scratch or Path(tempfile.mkdtemp(prefix="neura-migration-images-"))
    scratch.mkdir(parents=True, exist_ok=True)
    # The compiler prints resolved paths (a temporary directory can be a link).
    scratch = scratch.resolve()
    try:
        base, base_listings = build_revision(
            revisions["BASE"], base_neura, scratch, [name for name in programs["BASE"] if name in selected],
            options.jobs, options.exact_source_map, ignored, root, library, site_files, None)
        base_digests = {name: entry["listing"] for name, entry in base_listings.items()}
        tip, tip_listings = build_revision(
            revisions["TIP"], tip_neura, scratch, [name for name in programs["TIP"] if name in selected],
            options.jobs, options.exact_source_map, ignored, root, library, site_files, base_digests)
        image_problems, counts = compare(base, tip)
        problems = [problem for problem in image_problems if isinstance(problem, str)]
        images_differing = [problem for problem in image_problems if not isinstance(problem, str)]
        accepted_images = set()
        differing, listing_problems, listing_counts = compare_listings(base_listings, tip_listings, base, tip)
        problems += listing_problems
        explained = 0
        if differing:
            # BASE again, for the listings that differ.
            tree = scratch / "tree"
            extract(revisions["BASE"], tree, root)
            output = scratch / "out"
            job = Job(stage(base_neura, tree), tree, output, False, set(), set(), None)
            if library is not None:
                library_program(tree, library)
            for name in differing:
                listing = output / "base.ir"
                emit_listing(job, name, listing)
                with open(listing, encoding="utf-8", errors="replace") as lines:
                    old = Listing(lines, job.prefix)
                listing.unlink()
                with gzip.open(kept_listing(job, name), "rt", encoding="utf-8", errors="replace") as lines:
                    new = Listing(lines, job.prefix)
                unexplained, excused = explain(old, new, maps, expected)
                if unexplained:
                    problems.append(f"{name}: listings differ ({len(unexplained)} lines outside the expected sites)")
                    problems += [f"  {line}" for line in unexplained[:50]]
                    if len(unexplained) > 50:
                        problems.append(f"  ... and {len(unexplained) - 50} more")
                elif excused == 0:
                    problems.append(f"{name}: listings differ, but no symbol, body or table differs by name")
                else:
                    explained += 1
                    if options.expected_images:
                        accepted_images.add(name)
            shutil.rmtree(tree)
    finally:
        if options.scratch is None:
            shutil.rmtree(scratch, ignore_errors=True)
        else:
            shutil.rmtree(scratch / "listings", ignore_errors=True)
    problems += [text for name, text in images_differing if name not in accepted_images]
    accepted = sorted({name for name, _text in images_differing if name in accepted_images})
    for name in accepted:
        print(f"{name}: image differs, and its listing only at expected sites")
    for problem in problems:
        print(problem)
    # Where the sites are.
    spans = set()
    declared = set()
    files_listed = set()
    live = set()
    for entry in tip_listings.values():
        spans.update(entry["extents"])
        declared |= entry["declared"]
        files_listed |= entry["files"]
        live |= entry["live"]
    in_image, listing_only, outside = site_report(sites, spans, declared, live)
    for path, line in listing_only:
        print(f"site in no image (the listing comparison covers it): {path}:{line}")
    for path, line in outside:
        print(f"site in no listing (no check here covers it): {path}:{line}")
    unlisted = sorted({path for path, _line in sites if path.startswith("stdlib/")} - files_listed)
    if library is not None:
        # No check here saw such a site: a failure, to be read by hand.
        for path, line in sites:
            if path in unlisted:
                problems.append(f"site in a library file that no listing holds: {path}:{line}")
                print(problems[-1])
    if library is not None and not options.library_modules:
        tree_library = sorted(name for name in subprocess.check_output(
            ["git", "ls-tree", "-r", "--name-only", revisions["TIP"], "stdlib/"], cwd=root, text=True).splitlines()
            if name.endswith(".nra"))
        for path in tree_library:
            if path not in files_listed:
                print(f"library file in no listing: {path}")
    print(f"Built {counts['both']} programs at both revisions; {counts['neither']} built at neither; "
          f"{counts['one']} at only one. Images differ without a source map: {counts['plain']}; "
          f"with a source map{' (exact)' if options.exact_source_map else ' (positions aside)'}: {counts['mapped']}.")
    print(f"Listed {listing_counts['both']} programs at both revisions; {listing_counts['neither']} at neither; "
          f"{listing_counts['one']} at only one. Listings differ (positions aside): {listing_counts['differ']}, "
          f"{explained} of them only at expected sites"
          + (f"; images accepted for differing only there: {len(accepted)}." if options.expected_images else "."))
    if shards > 1:
        print(f"Sites are placed by the programs of shard {shard}/{shards} only.")
    print(f"Sites: {len(sites)}; in an image {len(in_image)}; in a listing only {len(listing_only)}; "
          f"in no listing {len(outside)}" + (f"; in files no listing holds {len(unlisted)}" if unlisted else "") + ".")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
