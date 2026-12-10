#!/usr/bin/env python3
"""Rewrite Neura source for non-null class types: the one-shot migration to `T?`.

Under the revised typing a class, interface, record or `any` type is
non-null and an absent value is written `T?`. That changes the meaning of
existing text, so this tool runs on the *old* typing, with a compiler built
before the change, and writes the new text once.

Usage:
  nil-migrate.py --neura BIN [--root DIR] [--jobs N] [--decisions FILE]
                 [--library] [--programs LIST] [--graph FILE]... [PROGRAM.nra...]
                 [--report FILE] [--write | --patch FILE] [--only PREFIX]...
                 [--no-cuts]
  nil-migrate.py --neura BIN [--root DIR] --file PROGRAM.nra [--report FILE] [--write | --patch FILE]
  nil-migrate.py --neura BIN [--root DIR] --corpus library|tests|embedded [--jobs N] [--decisions FILE]
                 [--report FILE] [--write | --patch FILE]

For each program it runs `neura emit-ir --nil-graph` (one compile per
program, in parallel) and merges the graphs: a declaration seen by several
programs is one node, keyed by its file, its place and, inside a
specialized generic, the instance. `--library` adds one program that
imports every public module of `<root>/stdlib`; `--programs LIST` reads
program paths, one per line, a line `a.nra+b.nra` compiling several files
together. `--graph` reads graphs written earlier (tests).

`--file` is the single-file mode, for a program written for the old
typing after the corpus was rewritten (on another branch, say): run on a
tree from before the change with that file added, it analyzes the program
together with the whole library and rewrites only that file.

`--corpus` rewrites one part of the checkout at --root: `library`
(stdlib/) or `tests` (tests/, examples/, templates/), both from one
analysis of the library, the probe and every program of those three
directories (with its test area's `support` directory), so the two parts
agree; or `embedded`, the programs held in tests' Python, C++ and CMake
literals (the rule of scripts/migrate.py) and in the ```neura blocks of the
Markdown pages, each analyzed with the library and written back into its
host. Left to a hand, and listed: a program of the part that the typing
before the change cannot analyze, a literal that does not compile alone,
when they hold `nil` or `Optional`; a literal written with escapes; and a
`.fixed` expectation the rewrite would change (its edits belong to its test,
and it is blessed again from the test).

A second run changes nothing. Rewritten text is the new typing's, which
the old compiler refuses, so such a program is only listed; when it is the
`--file` program or a whole-library program the run stops with status 2
and writes nothing. The edits the old typing accepts (receivers' casts,
added types without `?`; `--old-valid-only`) are a fixed point: the full
rewrite of their output is the full rewrite of the original. A type
already written `X?` is left as it is.

What it decides
- Seeds: `nil` stored, passed, returned or used as an initializer; a
  comparison with `nil` (`x === nil` and `x !== nil` too, which call
  `x.equals(nil)` today and test presence after the change; a test of a
  captured binding inside a closure seeds the captured declaration); a field no constructor path assigns (reference
  type; a field a helper method assigns is listed and never marked); a
  class static's `nil` default; `null_segment()` and the segment producers
  from an address (`of_address`, `get_address`), whose results become
  `MemorySegment?`; `s.is_null()`, which becomes `s == nil`; a record
  field that a derived JSON codec (`derive json.Codec<R>`) decodes, which
  decodes `null` to nil today. Such a field of type `Optional<R>` holds
  three states (a present `null` is `Some(nil)`) and is written `R??`;
  a variant payload or tuple element the codec decodes is listed.
- Propagation: along every edge of the graph (initializer, assignment,
  argument, return, element, alias, override) from a read that the revised
  narrowing rule does not prove present. Override sets move together.
- A declaration whose written type is a type parameter `T` of the generic
  it is in, and which a value from outside the generic marks, is not
  rewritten: the type argument of that instance is (`Cell<Builder>` becomes
  `Cell<Builder?>` at every place the instance is written, including the
  type argument of a generic function whose result or parameter type builds
  the instance: `create<Builder?>()` for `create = func<T> -> Cell<T>`), and
  every declaration of type `T` in that instance follows. One that the generic's
  own code makes absent (a `nil` in its body) is rewritten `T?`.
- Author rows: a declaration of a public library module (not under
  `internal/`) that is reachable from outside its file (it and every
  declaration enclosing it exported; a parameter through its function) is
  never rewritten unless the decisions file says so;
  it stops the propagation, and the report lists the flows into it and the
  marks that depend on it. `--no-cuts` follows them as if decided optional,
  for comparison with the plain inference.

What it writes (every edit is listed in the report with its reason)
- `T` to `T?` on each marked declaration with a written type, element types
  (`Entry?[list]`), the marked type arguments, and `: T?` added to a marked
  local without a written type whose mark does not come from its
  initializer;
- `(e as C)` around each receiver whose value can now be absent (a member
  read or call, a member store), which keeps today's trap; never `?.`;
- `(x as C?)?.m` for `x?.m` whose receiver the new typing proves present
  (`?.` on a non-optional is E0494): the lift keeps the expression's type
  `M?` and its value, so a `?? d`, a match or a test after it is unchanged;
- `as D?` for a cast of such a value that is not itself a receiver, which
  keeps today's pass-through of nil; a cast used as a receiver keeps `as D`;
- `Optional<X>` to `X?` wherever a type is written (`Optional<Optional<X>>`
  to `X??`; no layer is collapsed);
- `null_segment()` to `nil` and `s.is_null()` to `s == nil`.

What it never writes but lists: a possibly-absent value passed to a host
function, a closure, an `any`, a tuple, an enum payload or a parameter the
graph does not follow; `Some(e)` with a possibly-absent `e` (`C?` or `C??`
is the author's); a written `a.equals(b)` with a possibly-absent `b`;
value-typed fields a constructor path leaves unassigned; fields assigned in
a helper; uses of `instance` before it is complete; uses in the body of a
generic whose type argument became optional; and any edit whose text it
cannot place exactly.

The report (`--report`, default standard output) lists every rewrite with
its reason and the chain of flows from its seed, every author row, every
refused site and why, and the counts. It is the same for the same inputs
on any machine: paths are relative to --root and every list is sorted.

Graph format (`neura emit-ir --nil-graph`; this script is its only reader).
Places are `"file":offset:length` in bytes.
  slot ID KIND "NAME" sym=N elem=0|1 type="T" at PLACE:LINE:COL export=0|1
       public=0|1 synthetic=0|1 path="A.B.name" [template="T"] [instance="G<..>"]
  edge FROM TO KIND narrowed=plain|kept|lost [cast=C] [read=OP] at PLACE
  seed TO REASON at PLACE
  use SLOT KIND type="T" narrowed=... [cast=C] [read=OP] [generated] at PLACE
  cast C type="T" [generated] at PLACE
  equals operator|written|generated slots=ID:narrowed,... at PLACE
  foreign null_segment|is_null at PLACE [receiver=OFFSET:LENGTH]
  generic "NAME" at PLACE:LINE:COL instances=N
  type "T" [parameter="T"] at PLACE
  json "field|payload|element of T" slot=N optional=0|1 at PLACE derive at PLACE:LINE:COL
followed by the constructor table of `--nil-table`.
"""

from __future__ import annotations

import argparse
import shlex
import collections
import concurrent.futures
import difflib
import os
import re
import subprocess
import sys
import tempfile

# ---------------------------------------------------------------------------
# Reading the graph

QUOTED = r'"((?:[^"\\]|\\.)*)"'
PLACE = r'at ' + QUOTED + r':(\d+):(\d+)'

SLOT = re.compile(r'^  slot (\d+) (\w+) ' + QUOTED + r' sym=(\d+) elem=([01]) type=' + QUOTED + r' ' + PLACE +
                  r':(\d+):(\d+) export=([01]) public=([01]) synthetic=([01]) path=' + QUOTED +
                  r'(?: template=' + QUOTED + r')?(?: instance=' + QUOTED + r')?$')
EDGE = re.compile(r'^  edge (\d+) (\d+) (\w+) narrowed=(\w+)(?: cast=(\d+))?(?: read=(\w+))? ' + PLACE + '$')
SEED = re.compile(r'^  seed (\d+) (\S+) (\S+) ' + PLACE + '$')
USE = re.compile(r'^  use (\d+) (\S+) type=' + QUOTED + r' narrowed=(\w+)(?: cast=(\d+))?(?: read=(\w+))?( generated)? '
                 + PLACE + '$')
CAST = re.compile(r'^  cast (\d+) type=' + QUOTED + r'( generated)? ' + PLACE + '$')
EQUALS = re.compile(r'^  equals (\w+) slots=(\S+) ' + PLACE + '$')
FOREIGN = re.compile(r'^  foreign (\w+) ' + PLACE + r'(?: receiver=(\d+):(\d+))?$')
GENERIC = re.compile(r'^  generic ' + QUOTED + r' ' + PLACE + r':(\d+):(\d+) instances=(\d+)$')
JSON = re.compile(r'^  json ' + QUOTED + r' slot=(-?\d+) optional=([01]) ' + PLACE + r' derive ' + PLACE +
                  r':(\d+):(\d+)$')
TYPE = re.compile(r'^  type ' + QUOTED + r'(?: parameter=' + QUOTED + r')? ' + PLACE + '$')
INIT = re.compile(r'^  init %(\d+) of %(\d+) ' + QUOTED + r' (open|final)(.*?)(?: at ' + QUOTED + r':(\d+):(\d+))?$')
NOINIT = re.compile(r'^  class %(\d+) ' + QUOTED + r' (open|final) no-init(.*?)(?: at ' + QUOTED + r':(\d+):(\d+))?$')
INIT_USE = re.compile(r'^  init %(\d+) (r2|r3) (\S+)(?: at ' + QUOTED + r':(\d+):(\d+))?$')
UNASSIGNED = re.compile(r' unassigned=%(\d+):' + QUOTED + r':(reference|value)(:helper)?')

SEED_REASONS = {"nil", "compared-with-nil", "never-stored", "default-nil", "null-segment", "foreign-null", "is-null",
                "unassigned"}
# Uses that an absent value does not change: it is discarded, tested, or
# compared, which every equality operator allows with an optional operand.
SAFE_USES = {"discard", "class_is", "binary", "short_circuit", "comparison_chain"}
# The text after the left operand of an identity comparison with `nil`.
IDENTITY_NIL = re.compile(rb'\s*(?:===|!==)\s*(nil)\b(?!\s*(?:\?\.|\.|\(|\[))')
# The text after a receiver that is the left operand of an equality
# operator: `a === b` calls `a.equals(b)` today, and from the change on every
# equality operator tests absence first (DESIGN 2.3), so it needs no cast.
EQUALITY_AFTER = re.compile(rb'\s*(?:===|!==|==|!=)(?!=)')


def unquote(text):
    return re.sub(r'\\(.)', r'\1', text) if text is not None else None


class Program:
    """One program's graph, as read."""

    def __init__(self, name):
        self.name = name
        self.slots = {}
        self.edges = []
        self.seeds = []
        self.uses = []
        self.casts = {}
        self.equals = []
        self.foreign = []
        self.types = []
        self.generics = []
        self.inits = []
        self.no_inits = []
        self.init_uses = []
        self.json = []


def parse_graph(name, text):
    program = Program(name)
    section = None
    for line in text.splitlines():
        if line in ("nil_graph {", "constructor_table {"):
            section = line[:-2]
            continue
        if line == "}":
            section = None
            continue
        if section == "nil_graph":
            if m := SLOT.match(line):
                program.slots[int(m[1])] = {
                    "kind": m[2], "name": unquote(m[3]), "sym": int(m[4]), "elem": m[5] == "1", "type": unquote(m[6]),
                    "file": unquote(m[7]), "offset": int(m[8]), "length": int(m[9]), "line": int(m[10]),
                    "column": int(m[11]), "export": m[12] == "1", "public": m[13] == "1", "synthetic": m[14] == "1",
                    "path": unquote(m[15]), "template": unquote(m[16]), "instance": unquote(m[17]) or ""}
            elif m := EDGE.match(line):
                program.edges.append({"from": int(m[1]), "to": int(m[2]), "kind": m[3], "narrowed": m[4],
                                      "cast": int(m[5]) if m[5] else None, "read": m[6], "file": unquote(m[7]),
                                      "offset": int(m[8]), "length": int(m[9])})
            elif m := SEED.match(line):
                program.seeds.append({"to": int(m[1]), "reason": m[2], "edge": m[3], "file": unquote(m[4]),
                                      "offset": int(m[5]), "length": int(m[6])})
            elif m := USE.match(line):
                program.uses.append({"slot": int(m[1]), "kind": m[2], "type": unquote(m[3]), "narrowed": m[4],
                                     "cast": int(m[5]) if m[5] else None, "read": m[6], "generated": bool(m[7]),
                                     "file": unquote(m[8]), "offset": int(m[9]), "length": int(m[10])})
            elif m := CAST.match(line):
                program.casts[int(m[1])] = {"type": unquote(m[2]), "generated": bool(m[3]), "file": unquote(m[4]),
                                            "offset": int(m[5]), "length": int(m[6])}
            elif m := EQUALS.match(line):
                slots = [] if m[2] == "-" else [(int(a), b) for a, b in (x.split(":") for x in m[2].split(","))]
                program.equals.append({"kind": m[1], "slots": slots, "file": unquote(m[3]), "offset": int(m[4]),
                                       "length": int(m[5])})
            elif m := FOREIGN.match(line):
                program.foreign.append({"kind": m[1], "file": unquote(m[2]), "offset": int(m[3]), "length": int(m[4]),
                                        "receiver": (int(m[5]), int(m[6])) if m[5] else None})
            elif m := GENERIC.match(line):
                program.generics.append({"name": unquote(m[1]), "file": unquote(m[2]), "offset": int(m[3]),
                                         "line": int(m[5]), "column": int(m[6]), "instances": int(m[7])})
            elif m := JSON.match(line):
                program.json.append({"kind": unquote(m[1]), "slot": int(m[2]), "optional": m[3] == "1",
                                     "file": unquote(m[4]), "offset": int(m[5]), "length": int(m[6]),
                                     "derive": (unquote(m[7]), int(m[8]), int(m[9])), "line": int(m[10]),
                                     "column": int(m[11])})
            elif m := TYPE.match(line):
                program.types.append({"type": unquote(m[1]), "parameter": unquote(m[2]), "file": unquote(m[3]),
                                      "offset": int(m[4]), "length": int(m[5])})
            else:
                raise SystemExit(f"nil-migrate: unreadable graph row in {name}: {line}")
        elif section == "constructor_table":
            if m := INIT_USE.match(line):
                program.init_uses.append({"init": int(m[1]), "rule": m[2], "what": m[3], "file": unquote(m[4]),
                                          "line": int(m[5]) if m[5] else 0, "column": int(m[6]) if m[6] else 0})
            elif m := INIT.match(line):
                program.inits.append({"init": int(m[1]), "class": unquote(m[3]), "open": m[4] == "open",
                                      "unassigned": [(int(a), unquote(b), c, bool(d)) for a, b, c, d in
                                                     UNASSIGNED.findall(m[5])],
                                      "file": unquote(m[6]), "line": int(m[7]) if m[7] else 0,
                                      "column": int(m[8]) if m[8] else 0})
            elif m := NOINIT.match(line):
                program.no_inits.append({"class": unquote(m[2]), "open": m[3] == "open",
                                         "unassigned": [(int(a), unquote(b), c, bool(d)) for a, b, c, d in
                                                        UNASSIGNED.findall(m[4])],
                                         "file": unquote(m[5]), "line": int(m[6]) if m[6] else 0,
                                         "column": int(m[7]) if m[7] else 0})
    return program


# ---------------------------------------------------------------------------
# Paths and source text

class Sources:
    """Source files by repository-relative path, read once, as bytes."""

    def __init__(self, root):
        self.root = os.path.realpath(root)
        self.cache = {}
        # Programs held in other files (--corpus embedded) are written to a
        # scratch directory and named here by a path of their own.
        self.aliases = {}       # real path -> name
        self.alias_paths = {}   # name -> real path

    def alias(self, real, name):
        self.aliases[os.path.realpath(real)] = name
        self.alias_paths[name] = real

    def relative(self, path):
        if not path:
            return path
        real = os.path.realpath(path)
        if real in self.aliases:
            return self.aliases[real]
        if real == self.root or real.startswith(self.root + os.sep):
            return os.path.relpath(real, self.root).replace(os.sep, "/")
        return path

    def text(self, relative):
        if relative not in self.cache:
            path = self.alias_paths.get(relative) or os.path.join(self.root, relative)
            try:
                with open(path, "rb") as handle:
                    self.cache[relative] = handle.read()
            except OSError:
                self.cache[relative] = None
        return self.cache[relative]


def canonical_paths(text, sources):
    """A canonical type with each `@file#offset` made relative to the root."""
    return re.sub(r'@([^#<>,]*)#', lambda m: "@" + sources.relative(m[1]) + "#", text)


IDENTIFIER = re.compile(rb'[A-Za-z_][A-Za-z0-9_]*')


def tokens(text, start):
    """Tokens of Neura source from byte `start`: (kind, bytes, begin, end).
    Strings, characters and comments are skipped as single tokens or not at
    all; that is all the declaration scanner needs."""
    i, n = start, len(text)
    while i < n:
        c = text[i:i + 1]
        if c in b" \t\r\n":
            i += 1
            continue
        if text.startswith(b"//", i):
            j = text.find(b"\n", i)
            i = n if j < 0 else j + 1
            continue
        if text.startswith(b"/*", i):
            depth, j = 1, i + 2
            while j < n and depth:
                if text.startswith(b"/*", j):
                    depth, j = depth + 1, j + 2
                elif text.startswith(b"*/", j):
                    depth, j = depth - 1, j + 2
                else:
                    j += 1
            i = j
            continue
        if c in (b'"', b"'"):
            j = i + 1
            while j < n and text[j:j + 1] != c:
                j += 2 if text[j:j + 1] == b"\\" else 1
            yield ("string", text[i:j + 1], i, j + 1)
            i = j + 1
            continue
        if m := IDENTIFIER.match(text, i):
            yield ("name", m[0], i, m.end())
            i = m.end()
            continue
        for punct in (b"->", b"=>", b"::", b"?.", b"??"):
            if text.startswith(punct, i):
                yield ("punct", punct, i, i + len(punct))
                i += len(punct)
                break
        else:
            yield ("punct", c, i, i + 1)
            i += 1


MODIFIERS = {b"export", b"override", b"static", b"let", b"const", b"last", b"virtual", b"sealed", b"synchronized",
             b"public", b"private", b"mut", b"or"}


def declared_type_place(text, slot):
    """Where the declaration's written type begins, or ('inferred', place
    after the name) when it has none, or None when the text is not a
    declaration of that name (the caller refuses). For a result, the type
    after `->`."""
    name = slot.name.encode()
    want_result = slot.kind == "result"
    stream = tokens(text, slot.offset)
    previous = None
    limit = slot.offset + max(slot.length, 1) + 4096
    for kind, value, begin, end in stream:
        if begin > limit:
            return None
        if want_result and kind == "name" and value == b"func":
            return result_type_place(text, stream)
        if kind == "name" and value == name and (previous is None or previous[1] != b"."):
            following = next(stream, None)
            if following is None:
                return None
            if want_result:
                if following[1] == b"=":
                    after = next(stream, None)
                    if after and after[1] == b"func":
                        return result_type_place(text, stream)
                return None
            if following[1] == b":":
                start = next(stream, None)
                return ("written", start[2]) if start else None
            if following[1] in (b"=", b";", b")", b",", b"in"):
                # A binding that no declaration keyword introduces (a match
                # pattern, a loop variable) has no place for a type.
                if slot.kind != "parameter" and (previous is None or previous[1] not in MODIFIERS):
                    return ("binding", end)
                return ("inferred", end)
            return None
        if kind == "punct" and value in (b"{", b"}", b";"):
            return None
        previous = (kind, value)
    return None


def result_type_place(text, stream):
    """After `func`: skip `<...>` and `(...)`, then the type after `->`."""
    depth = 0
    seen_parameters = False
    for kind, value, begin, end in stream:
        if value in (b"(", b"<", b"["):
            depth += 1
            if value == b"(":
                seen_parameters = True
            continue
        if value in (b")", b">", b"]"):
            depth -= 1
            continue
        if depth:
            continue
        if value == b"->":
            start = next(stream, None)
            return ("written", start[2]) if start else None
        if value in (b"=>", b"{", b";"):
            return ("inferred", begin)
        if seen_parameters and kind == "name" and value not in (b"throws",):
            return None
    return None


# ---------------------------------------------------------------------------
# The merged graph and its solution

class Node:
    __slots__ = ("key", "kind", "name", "elem", "type", "file", "offset", "length", "line", "column", "export",
                 "synthetic", "path", "template", "instance", "public", "tparam", "programs", "default_nil")

    def __init__(self):
        self.default_nil = False

    def label(self):
        return f"{self.file}:{self.line}:{self.column} {self.kind} {self.name}{'[]' if self.elem else ''}"


class Migration:
    def __init__(self, sources, decisions, cuts=True, only=()):
        self.sources = sources
        self.decisions = decisions
        self.cuts = cuts
        self.only = [p.rstrip("/") for p in only]
        self.nodes = {}
        self.edges = collections.defaultdict(set)   # key -> {(to, kind, site, narrowed, cast)}
        self.seeds = collections.defaultdict(set)   # key -> {(reason, site)}
        self.uses = set()
        self.casts = {}                             # site -> type
        self.cast_consumers = collections.defaultdict(set)
        self.equals = set()
        self.foreign = set()
        self.types = {}                             # (file, offset, length) -> (type, parameter)
        self.generics = {}                          # (file, offset) -> [name, line, column, instances]
        self.unassigned = {}                        # field key -> set of (class, init place, kind, helper)
        self.no_init = {}
        self.init_uses = set()
        self.json_three_state = set()                # field places: Optional<R> fields a codec decodes
        self.json_listed = set()                    # (kind, slot, place, derive place) not rewritten
        self.programs = 0
        self.failed = []
        self.manual = []                            # (literal, why): embedded programs left to a hand
        self.literals_written = []                  # (literal, old, new)

    # -- merging ----------------------------------------------------------
    def site(self, file, offset, length):
        return (self.sources.relative(file), offset, length)

    DEFAULT = re.compile(rb'\s*:[^=,()]*(?:\([^()]*\)[^=,()]*)*=\s*nil\b')

    def default_nil(self, file, offset, length):
        """The site of the `nil` of `name: T = nil` at a parameter's place, or None."""
        text = self.sources.text(file)
        if text is None:
            return None
        found = self.DEFAULT.match(text, offset + length)
        if not found:
            return None
        return (file, found.end() - 3, 3)

    def add(self, program):
        self.programs += 1
        local = {}
        # The members a JSON derivation generates are declared at its place.
        derived = {(self.sources.relative(row["file"]), row["offset"]) for row in program.json if row["kind"] == "codec"}
        for ident, row in program.slots.items():
            file = self.sources.relative(row["file"])
            instance = canonical_paths(row["instance"], self.sources)
            # A compiler-made slot (a parameter of a function type's `$invoke`)
            # carries no instance; its type tells the instances apart, so that a
            # nil in one instance does not reach the others through it. So
            # does the result of a generic function's instance, which carries
            # no instance either and is named as printed (`reordered<Blob>`
            # for two programs' different `Blob`s).
            by_type = canonical_paths(row["type"], self.sources) \
                if (row["synthetic"] or row["template"]) and not instance else ""
            key = (file, row["offset"], row["kind"], row["name"], row["elem"], instance, by_type)
            local[ident] = key
            if key in self.nodes:
                self.nodes[key].programs += 1
                continue
            node = Node()
            node.key, node.kind, node.name, node.elem = key, row["kind"], row["name"], row["elem"]
            node.type = canonical_paths(row["type"], self.sources)
            node.file, node.offset, node.length = file, row["offset"], row["length"]
            node.line, node.column = row["line"], row["column"]
            node.export, node.synthetic, node.path = row["export"], row["synthetic"], row["path"]
            node.synthetic = node.synthetic or (file, row["offset"]) in derived
            node.template = canonical_paths(row["template"], self.sources) if row["template"] else None
            node.instance = key[5]
            node.tparam = bool(node.template and node.template.startswith("$") and "<" not in node.template)
            node.public = (row["public"] and file.startswith("stdlib/") and "/internal/" not in file)
            node.programs = 1
            self.nodes[key] = node
            # A parameter whose default is `nil` holds nil when a call leaves
            # it out, whether or not an analyzed call does.
            if node.kind == "parameter" and not node.elem and not node.synthetic:
                default = self.default_nil(file, row["offset"], row["length"])
                if default is not None:
                    node.default_nil = True
                    self.seeds[key].add(("nil", "seed", default))
        for edge in program.edges:
            source, target = local.get(edge["from"]), local.get(edge["to"])
            if source is None or target is None:
                continue
            place = self.site(edge["file"], edge["offset"], edge["length"])
            cast = None
            if edge["cast"] is not None and edge["cast"] in program.casts:
                c = program.casts[edge["cast"]]
                cast = self.site(c["file"], c["offset"], c["length"])
            self.edges[source].add((target, edge["kind"], place, edge["narrowed"], cast))
        # A closure reads a captured binding through a compiler-made field
        # (`$capture0`), stored from its constructor's parameter, which the
        # captured declaration is passed to. A test of the capture inside the
        # closure (`if (entry)`) is a test of that declaration: the seed goes
        # back to it, through closures nested in closures.
        into_capture = collections.defaultdict(list)
        for edge in program.edges:
            target = program.slots.get(edge["to"])
            if target is not None and target["synthetic"] and target["name"].startswith("$capture"):
                into_capture[edge["to"]].append(edge["from"])

        def captured(ident):
            found, seen, frontier = [], {ident}, [ident]
            while frontier:
                for source in into_capture.get(frontier.pop(), ()):
                    if source in seen or source not in program.slots:
                        continue
                    seen.add(source)
                    row = program.slots[source]
                    if row["synthetic"] and row["name"].startswith("$capture"):
                        frontier.append(source)
                    elif source in local:
                        found.append(local[source])
            return found
        for seed in program.seeds:
            target = local.get(seed["to"])
            if target is not None:
                site = self.site(seed["file"], seed["offset"], seed["length"])
                self.seeds[target].add((seed["reason"], seed["edge"], site))
                if seed["to"] in into_capture:
                    for source in captured(seed["to"]):
                        self.seeds[source].add((seed["reason"], seed["edge"], site))
        # `x === nil` and `x !== nil` call `x.equals(nil)` in the typing
        # before the change, so the graph has a receiver use of `x` and no
        # comparison. After it they test presence (DESIGN 2.3), as `x == nil`
        # does: a comparison of `x` with nil, a seed.
        for use in program.uses:
            if use["kind"] != "receiver" or use["generated"] or not use["file"] or use["slot"] not in local:
                continue
            site = self.site(use["file"], use["offset"], use["length"])
            text = self.sources.text(site[0])
            if text is None:
                continue
            m = IDENTITY_NIL.match(text, site[1] + site[2])
            if m:
                self.seeds[local[use["slot"]]].add(("compared-with-nil", "seed", (site[0], m.start(1), 3)))
        # A derived JSON codec decodes `null` to nil today: a record field
        # it decodes is seeded, an `Optional<R>` field holds three states.
        for row in program.json:
            if row["kind"] == "codec":
                continue
            derive = self.site(*row["derive"])
            place = (self.sources.relative(row["file"]), row["offset"])
            if row["kind"] == "field" and row["optional"]:
                self.json_three_state.add(self.site(row["file"], row["offset"], row["length"]))
                continue
            fields = [ident for ident, slot in program.slots.items() if row["kind"] == "field" and not slot["elem"]
                      and slot["kind"] == "field" and (self.sources.relative(slot["file"]), slot["offset"]) == place]
            if not fields:
                self.json_listed.add((row["kind"], row["slot"], self.site(row["file"], row["offset"], row["length"]),
                                      (derive[0], row["line"], row["column"])))
            for ident in fields:
                self.seeds[local[ident]].add(("json-null", "seed", derive))
        for ident, cast in program.casts.items():
            if not cast["generated"] and cast["file"]:
                self.casts[self.site(cast["file"], cast["offset"], cast["length"])] = canonical_paths(cast["type"], self.sources)
        for use in program.uses:
            slot = local.get(use["slot"])
            if slot is None or use["generated"] or not use["file"]:
                continue
            cast = None
            if use["cast"] is not None and use["cast"] in program.casts:
                c = program.casts[use["cast"]]
                cast = self.site(c["file"], c["offset"], c["length"])
            self.uses.add((slot, use["kind"], canonical_paths(use["type"], self.sources), use["narrowed"], cast,
                           use["read"] or "", self.site(use["file"], use["offset"], use["length"])))
        for edge in program.edges:
            if edge["cast"] is not None and edge["cast"] in program.casts and edge["from"] in local:
                c = program.casts[edge["cast"]]
                self.cast_consumers[self.site(c["file"], c["offset"], c["length"])].add(
                    ("flow", local[edge["from"]], edge["narrowed"]))
        for use in program.uses:
            if use["cast"] is not None and use["cast"] in program.casts and use["slot"] in local:
                c = program.casts[use["cast"]]
                self.cast_consumers[self.site(c["file"], c["offset"], c["length"])].add(
                    (use["kind"], local[use["slot"]], use["narrowed"]))
        for call in program.equals:
            if call["kind"] != "written":
                continue
            slots = tuple(sorted((local[s], n) for s, n in call["slots"] if s in local))
            self.equals.add((self.site(call["file"], call["offset"], call["length"]), slots))
        for row in program.foreign:
            self.foreign.add((row["kind"], self.site(row["file"], row["offset"], row["length"]), row["receiver"]))
        for row in program.generics:
            file = self.sources.relative(row["file"])
            entry = self.generics.setdefault((file, row["offset"]), [row["name"], row["line"], row["column"], 0])
            entry[3] += row["instances"]
        for row in program.types:
            if not row["file"]:
                continue
            place = self.site(row["file"], row["offset"], row["length"])
            self.types.setdefault(place, (canonical_paths(row["type"], self.sources),
                                          canonical_paths(row["parameter"], self.sources) if row["parameter"] else None))
        by_symbol = {row["sym"]: local[ident] for ident, row in program.slots.items() if not row["elem"]}
        for init in program.inits:
            place = (self.sources.relative(init["file"]), init["line"], init["column"])
            for field, name, kind, helper in init["unassigned"]:
                self.unassigned.setdefault((self.sources.relative(init["file"]), init["class"], name, kind), set()).add(
                    (place, helper, by_symbol.get(field)))
        for record in program.no_inits:
            for field, name, kind, helper in record["unassigned"]:
                self.no_init.setdefault((self.sources.relative(record["file"]), record["class"], name, kind), set()).add(
                    by_symbol.get(field))
        init_places = {init["init"]: (self.sources.relative(init["file"]), init["line"], init["column"], init["class"],
                                      init["open"]) for init in program.inits}
        for use in program.init_uses:
            if use["init"] in init_places:
                self.init_uses.add((init_places[use["init"]], use["rule"], use["what"],
                                    (self.sources.relative(use["file"]), use["line"], use["column"])))

    # -- solving ----------------------------------------------------------
    def kept(self, node):
        """Whether the node's file is one to rewrite: under the root (a path
        outside it stays absolute and is never written) and, with --only,
        under one of the given paths."""
        if os.path.isabs(node.file):
            return False
        return not self.only or any(node.file == p or node.file.startswith(p + "/") for p in self.only)

    def kept_file(self, file):
        if not file or os.path.isabs(file):
            return False
        return bool(self.only) and any(file == p or file.startswith(p + "/") for p in self.only)

    def decision(self, node):
        path = stable_path(node.path)
        for key in ((node.file, path, node.kind, node.elem, node.line), (node.file, path, node.kind, node.elem, None)):
            if key in self.decisions:
                return self.decisions[key]
        # An exported parameter whose default is nil is optional.
        if node.kind == "parameter" and node.default_nil:
            return "optional"
        # The design makes these producers' results optional (the foreign
        # interface's one representation of the null pointer).
        if node.kind == "result" and node.name in ("of_address", "get_address") and \
                node.file.endswith("dynamic-foreign/memory-segment.nra"):
            return "optional"
        return None

    def solve(self):
        nodes = self.nodes
        # Override sets: an author row anywhere in the set cuts the set.
        parent = {}

        def find(k):
            while parent.get(k, k) != k:
                parent[k] = parent.get(parent[k], parent[k])
                k = parent[k]
            return k
        for source, targets in self.edges.items():
            for target, kind, *_ in targets:
                if kind == "override":
                    a, b = find(source), find(target)
                    if a != b:
                        parent[max(a, b)] = min(a, b)
        groups = collections.defaultdict(list)
        for key in nodes:
            groups[find(key)].append(key)
        self.cut = set()
        self.decided = {}
        for members in groups.values():
            decisions = {self.decision(nodes[k]) for k in members} - {None}
            authored = any(nodes[k].public for k in members)
            if "present" in decisions:
                self.cut.update(members)
                for k in members:
                    self.decided[k] = "present"
            elif "optional" in decisions:
                for k in members:
                    self.decided[k] = "optional"
            elif authored and self.cuts:
                self.cut.update(members)

        # Type-argument nodes: ("targ", parameter, argument).
        self.targ_members = collections.defaultdict(list)
        for key, node in nodes.items():
            if node.tparam:
                self.targ_members[("targ", node.template, node.type)].append(key)

        # Breadth-first, seeds in sorted order, so each mark has one
        # deterministic chain back to its seed.
        self.marked = {}        # key -> (reason, from key or None, site)
        self.template_marked = set()
        self.would_mark = collections.defaultdict(set)   # cut key -> marks it would carry
        self.blocked = collections.defaultdict(set)      # cut key -> incoming sites
        queue = collections.deque()

        def mark(key, reason, origin, site):
            if key in self.marked:
                return
            # A slot typed by a type parameter keeps its `T`; a nil reaching
            # it through an instance belongs to the type argument the client
            # writes, not to the generic's author.
            node = nodes.get(key)
            if key in self.cut and not (node is not None and node.tparam and key not in self.template_marked):
                self.blocked[key].add((origin, reason, site))
                return
            self.marked[key] = (reason, origin, site)
            queue.append(key)

        seeds = []
        for key, reasons in self.seeds.items():
            for reason, edge, site in reasons:
                seeds.append((key, reason, edge, site))
        for key, unassigned in self.unassigned_seeds():
            seeds.append((key, "unassigned", "seed", unassigned))
        for key, reason, edge, site in sorted(seeds, key=lambda s: (s[0], s[1], s[2], str(s[3]))):
            node = nodes.get(key)
            if node is None:
                continue
            if node.tparam:
                if edge != "argument" and isinstance(site, tuple) and site[0] == node.file:
                    # A nil the generic's own code writes: the template says T?.
                    self.template_marked.add(key)
                elif key not in self.marked:
                    # A nil a caller passes: the instance's type argument.
                    targ = ("targ", node.template, node.type)
                    if targ not in self.marked:
                        self.marked[targ] = (reason, None, site)
                        for member in sorted(self.targ_members[targ]):
                            mark(member, "type-argument", targ, None)
                    continue
            mark(key, reason, None, site)
        while queue:
            key = queue.popleft()
            node = nodes.get(key)
            neighbours = []
            if node is not None and node.tparam and key not in self.template_marked:
                targ = ("targ", node.template, node.type)
                if targ not in self.marked:
                    self.marked[targ] = ("type-argument", key, None)
                    for member in sorted(self.targ_members[targ]):
                        mark(member, "type-argument", targ, None)
            for target, kind, site, narrowed, cast in sorted(self.edges.get(key, ()), key=lambda e: (e[0], e[1], e[2], e[3], e[4] or ())):
                if narrowed == "kept":
                    continue
                neighbours.append((target, kind, site))
            for target, kind, site in neighbours:
                target_node = nodes.get(target)
                if target_node is not None and target_node.tparam and node is not None and \
                        key in self.template_marked and node.instance == target_node.instance:
                    self.template_marked.add(target)
                mark(target, kind, key, site)
        if not self.cuts:
            return
        # What each author row would carry if decided optional.
        for cut in self.blocked:
            seen = {cut}
            frontier = [cut]
            while frontier:
                key = frontier.pop()
                for target, kind, site, narrowed, cast in self.edges.get(key, ()):
                    if narrowed == "kept" or target in seen or target in self.marked:
                        continue
                    seen.add(target)
                    frontier.append(target)
            self.would_mark[cut] = seen - {cut}

    def unassigned_seeds(self):
        for (file, cls, name, kind), places in sorted(self.unassigned.items()):
            if kind != "reference" or any(helper for _, helper, _ in places):
                continue
            for place, helper, key in sorted(places, key=lambda p: (p[0], p[1], p[2] or ())):
                if key is not None:
                    yield key, ("unassigned", place)
                    break
        for (file, cls, name, kind), keys in sorted(self.no_init.items()):
            if kind == "reference":
                for key in sorted(k for k in keys if k is not None)[:1]:
                    yield key, ("no-init", file)

    def is_marked(self, key):
        return key in self.marked

    def chain(self, key, limit=64):
        steps = []
        seen = set()
        while key is not None and key not in seen and len(steps) < limit:
            seen.add(key)
            reason, origin, site = self.marked.get(key, ("?", None, None))
            steps.append((key, reason, site))
            key = origin
        return steps


# ---------------------------------------------------------------------------
# Edits

class Edits:
    """Edits by file: (offset, removed length, inserted bytes, order, reason)."""

    def __init__(self):
        self.by_file = collections.defaultdict(list)
        self.refused = []

    def add(self, file, offset, removed, text, order, reason):
        self.by_file[file].append((offset, removed, text, order, reason))

    def apply(self, sources):
        results = {}
        for file in sorted(self.by_file):
            if os.path.isabs(file):
                for edit in self.by_file[file]:
                    self.refused.append((file, edit[0], "outside the root", edit[4]))
                continue
            original = sources.text(file)
            if original is None:
                for edit in self.by_file[file]:
                    self.refused.append((file, edit[0], "file not readable", edit[4]))
                continue
            edits = sorted(set(self.by_file[file]), key=lambda e: (e[0], e[3], e[1], e[2]))
            accepted = []
            end = -1
            for edit in edits:
                offset, removed, text, order, reason = edit
                if offset < end or (removed and offset < end):
                    self.refused.append((file, offset, "overlaps another edit", reason))
                    continue
                accepted.append(edit)
                end = max(end, offset + removed)
            out = bytearray()
            position = 0
            for offset, removed, text, order, reason in accepted:
                out += original[position:offset]
                out += text
                position = offset + removed
            out += original[position:]
            results[file] = bytes(out)
        return results


def statement_end(text, start):
    """The offset of the `;` that ends the statement going on at `start`,
    outside brackets, else the end of the text."""
    depth = 0
    for i in range(start, len(text)):
        c = text[i:i + 1]
        if c in b"([{":
            depth += 1
        elif c in b")]}":
            depth -= 1
            if depth < 0:
                return i
        elif c == b";" and depth == 0:
            return i
    return len(text)


def cast_at(edits, text, site, expression, spelling, label):
    """Writes `e as C` at a site, in parentheses unless the expression is a
    whole argument, initializer or returned value."""
    file, offset, length = site
    before = text[:offset].rstrip()
    after = text[offset + length:]
    alone = (before.endswith((b"(", b",", b"=", b"=>")) or re.search(rb'\breturn$', before)) and \
        after.lstrip()[:1] in (b")", b",", b";")
    if alone:
        edits.add(file, offset + length, 0, f" as {spelling}".encode(), length, f"{label} {expression} as {spelling}")
    else:
        edits.add(file, offset, 0, b"(", -length, label)
        edits.add(file, offset + length, 0, f" as {spelling})".encode(), length, f"{label} {expression} as {spelling}")


def spelling_table(migration):
    """For each canonical type, the texts it is written as, by file."""
    table = collections.defaultdict(lambda: collections.defaultdict(collections.Counter))
    for (file, offset, length), (canon, parameter) in migration.types.items():
        text = migration.sources.text(file)
        if text is None:
            continue
        table[canon][file][text[offset:offset + length].decode("utf-8", "replace")] += 1
    return table


IMPORT = re.compile(r'^[ \t]*import[ \t]+(?:(\*)[ \t]+from[ \t]+|\{([^}]*)\}[ \t]+from[ \t]+)?'
                    r'((?:[A-Za-z_][A-Za-z0-9_]*\.)*[A-Za-z_][A-Za-z0-9_]*)(?:[ \t]+as[ \t]+([A-Za-z_][A-Za-z0-9_]*))?[ \t]*;',
                    re.M)


def module_file(path):
    """The library file of a module path: `Std.Time.LocalDate` is
    stdlib/std/time/local-date.nra."""
    return "stdlib/" + "/".join(re.sub(r'(?<=[a-z0-9])(?=[A-Z])', '-', part).lower()
                                for part in path.split(".")) + ".nra"


def import_spelling(sources, file, module, name):
    """How `file` names declaration `name` of the module in `module`
    through its imports: `alias.Name`, `Last.Name`, the name itself after
    `import *`, or its binding in `import { ... }`. None when no import
    reaches it."""
    text = sources.text(file) if sources else None
    if text is None:
        return None
    found = []
    for m in IMPORT.finditer(text.decode("utf-8", "replace")):
        if module_file(m[3]) != module:
            continue
        if m[1]:
            found.append(name)
        elif m[2] is not None:
            for item in m[2].split(","):
                parts = item.split()
                if parts and parts[0] == name:
                    found.append(parts[2] if len(parts) == 3 and parts[1] == "as" else name)
        elif m[4] != "_":
            found.append((m[4] or m[3].split(".")[-1]) + "." + name)
    return sorted(found, key=lambda t: (len(t), t))[0] if found else None


def borrowed_import(table, canon, file, sources):
    """A spelling of `canon` for a `file` that cannot name it: the
    spelling `alias.Name` another file writes through `import M as alias;`,
    with the import to add to `file`. None when no file does, or when
    `alias` is already a word of `file`."""
    text = sources.text(file) if sources else None
    if text is None:
        return None
    words = set(re.findall(r'[A-Za-z_][A-Za-z0-9_]*', text.decode("utf-8", "replace")))
    choices = []
    for other, written in table.get(canon, {}).items():
        other_text = sources.text(other)
        if other_text is None:
            continue
        aliases = {}
        for m in IMPORT.finditer(other_text.decode("utf-8", "replace")):
            if not m[1] and m[2] is None and m[4] != "_":
                aliases[m[4] or m[3].split(".")[-1]] = m[3]
        for spelling, count in written.items():
            head = spelling.split(".")[0]
            if "." in spelling and "<" not in spelling and head in aliases and head not in words:
                choices.append((-count, spelling, aliases[head], head))
    if not choices:
        return None
    _, spelling, module, alias = sorted(choices)[0]
    return spelling, f"import {module} as {alias};\n".encode()


def import_place(text):
    """The offset after the last import line of a file, else its start."""
    place = 0
    for m in IMPORT.finditer(text.decode("utf-8", "replace")):
        place = len(text.decode("utf-8", "replace")[:m.end()].encode()) + 1
    return min(place, len(text))


def spell(table, canon, file, sources=None, edits=None):
    """A spelling of `canon` used in `file`: the most frequent, then the
    shortest, then the first in byte order. When the file never writes the
    type, its bare name if `file` declares it, its name through an import of
    its module (`import Std.Time.LocalDate as local_date;` gives
    `local_date.LocalDate`), else the spelling of another
    type declared in the same module file, with its name replaced (`ui.Root`
    gives `ui.Ticket`). None otherwise."""
    if canon == "$class":
        return "class"
    written = table.get(canon, {}).get(file)
    if not written:
        m = re.fullmatch(r'([A-Za-z_][A-Za-z0-9_]*)@([^#<>,]*)#\d+', canon)
        if not m:
            return None
        if m[2] == file:
            return m[1]
        if imported := import_spelling(sources, file, m[2], m[1]):
            return imported
        siblings = collections.Counter()
        for other, files in table.items():
            o = re.fullmatch(r'([A-Za-z_][A-Za-z0-9_]*)@([^#<>,]*)#\d+', other)
            if not o or o[2] != m[2] or other == canon or file not in files:
                continue
            for text, count in files[file].items():
                if text.endswith(o[1]) and (len(text) == len(o[1]) or text[-len(o[1]) - 1] == "."):
                    siblings[text[:len(text) - len(o[1])] + m[1]] += count
        if not siblings:
            if edits is not None and (borrowed := borrowed_import(table, canon, file, sources)):
                spelling, line = borrowed
                text = sources.text(file)
                place = import_place(text)
                if place and text[place - 1:place] != b"\n":
                    line = b"\n" + line
                edits.add(file, place, 0, line, -10**9, "import " + line.decode().strip())
                return spelling
            return None
        return sorted(siblings, key=lambda t: (-siblings[t], len(t), t))[0]
    candidates = [t for t in written if "\n" not in t and "/*" not in t and "//" not in t]
    if not candidates:
        return None
    return sorted(candidates, key=lambda t: (-written[t], len(t), t))[0]


def balanced(text):
    depth = 0
    for c in text:
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth < 0:
                return False
    return depth == 0


OPTIONAL_DECLARATION = re.compile(r'^Optional@[^#]*std/core/optional\.nra#\d+<')
# A type already written with the optional suffix.
NEW_SPELLING = re.compile(rb'.*\?\s*', re.S)


def plan(migration):
    sources = migration.sources
    nodes = migration.nodes
    edits = Edits()
    report = collections.defaultdict(list)
    spellings = spelling_table(migration)
    types_at = migration.types
    types_by_start = collections.defaultdict(list)
    for (file, offset, length), value in types_at.items():
        types_by_start[(file, offset)].append((length, value))

    def kept(file):
        if os.path.isabs(file):
            return False
        return not migration.only or any(file == p or file.startswith(p + "/") for p in migration.only)

    def marked_now(key):
        return key in migration.marked

    # A local without a written type whose initializer is a marked value
    # takes the optional type from it, whatever seeded the local itself.
    initialized_optional = {target for source in migration.marked if source[0] != "targ"
                            for target, kind, site, narrowed, cast in migration.edges.get(source, ())
                            if kind == "initializer" and narrowed != "kept"}

    # 1. Declarations.
    for key in sorted(migration.marked):
        if key[0] == "targ":
            continue
        node = nodes[key]
        if not kept(node.file):
            continue
        reason = migration.marked[key][0]
        if node.synthetic:
            report["synthetic"].append((node, reason))
            continue
        if node.tparam and key not in migration.template_marked:
            report["through-type-argument"].append((node, reason))
            continue
        text = sources.text(node.file)
        if text is None:
            report["refused"].append((node.file, node.offset, "source not readable", node.label()))
            continue
        place = declared_type_place(text, node)
        if place is None:
            report["refused"].append((node.file, node.offset, "declaration text not found", node.label()))
            continue
        how, offset = place
        if how == "binding":
            report["refused"].append((node.file, node.offset, "a pattern or loop binding takes the type of what it "
                                      "binds; that declaration is not optional", node.label()))
            continue
        if how == "inferred":
            if reason == "initializer" or (node.kind == "result" and reason == "return") or \
                    key in initialized_optional:
                report["inferred"].append((node, reason))
                continue
            spelling = spell(spellings, written_canon(node), node.file, sources)
            if spelling is None or node.elem:
                report["refused"].append((node.file, node.offset, "no written type and no spelling of "
                                          + short(node.type) + " in the file", node.label()))
                continue
            if node.kind == "result":
                edits.add(node.file, offset, 0, f"-> {spelling}? ".encode(), 0, "result type added")
            else:
                edits.add(node.file, offset, 0, f": {spelling}?".encode(), 0, "type added")
            report["declarations"].append((node, reason, "added"))
            continue
        candidates = sorted(types_by_start.get((node.file, offset), ()), reverse=True)
        if not candidates:
            report["refused"].append((node.file, offset, "written type not resolved by lowering", node.label()))
            continue
        length, (canon, _) = candidates[0]
        expected = node.template if node.template else None
        if node.elem:
            inner = element_place(migration, node.file, offset, length)
            if inner is None:
                report["refused"].append((node.file, offset, "element type not found", node.label()))
                continue
            offset, length, canon = inner
        written = text[offset:offset + length].decode("utf-8", "replace")
        if expected and canon != expected and not node.elem:
            report["refused"].append((node.file, offset, f"written type {short(canon)} is not {short(expected)}",
                                      node.label()))
            continue
        if not expected and canon != node.type and not node.elem:
            report["refused"].append((node.file, offset, f"written type {short(canon)} is not {short(node.type)}",
                                      node.label()))
            continue
        if OPTIONAL_DECLARATION.match(canon):
            # Written `Optional<C>` (rewritten `C?` by step 5) or already `C?`.
            report["already-optional"].append((node, written))
            continue
        if written.lstrip().startswith("func"):
            # `func(A) -> B?` would make the result optional.
            edits.add(node.file, offset, 0, b"(", -length, f"{written} -> ({written})?")
            edits.add(node.file, offset + length, 0, b")?", 5, f"{written} -> ({written})?")
        else:
            edits.add(node.file, offset + length, 0, b"?", 5, f"{written} -> {written}?")
        report["declarations"].append((node, reason, written))

    # 2. Type arguments.
    targ_sites = collections.defaultdict(list)
    targ_by_file = collections.defaultdict(list)
    for (file, offset, length), (canon, parameter) in sorted(types_at.items()):
        if parameter:
            targ_sites[(parameter, canon)].append((file, offset, length))
            targ_by_file[file].append((file, offset, length, canon, parameter))
    # A generic function's type argument builds the instance its result or
    # parameter type names: `create<class>()` with `create = func<T> ->
    # ArrayDeque<T>` writes the instance `ArrayDeque<class>` as its type
    # argument, so that is a place the instance is written.
    builds = function_parameter_links(migration)
    for key in sorted(k for k in migration.marked if k[0] == "targ"):
        _, parameter, argument = key
        sites = list(targ_sites.get((parameter, argument), []))
        for other in sorted(builds.get(parameter, ())):
            sites += [s for s in targ_sites.get((other, argument), []) if s not in sites]
        if not sites:
            report["refused-targ"].append((parameter, argument, "the instance is never written with this argument"))
            continue
        # Written only in files of another part: that part's run writes them.
        sites = [s for s in sites if kept(s[0])]
        if not sites:
            continue
        # The same argument written for another generic in the rest of the
        # statement (`let m: StringMap<C> = create<C>();`) makes the value
        # the declaration holds, so it changes with it.
        # So does the one in a statement that assigns the declaration.
        for file, offset, length in list(sites):
            text = sources.text(file)
            spans = [(offset + length, statement_end(text, offset + length))]
            line_start = text.rfind(b"\n", 0, offset) + 1
            declared = re.search(rb'\b(?:let|last)\s+([A-Za-z_][A-Za-z0-9_]*)\s*:[^=;]*$', text[line_start:offset])
            if declared:
                for m in re.finditer(rb'(?<![.\w])' + re.escape(declared[1]) + rb'\s*=(?!=)', text):
                    spans.append((m.end(), statement_end(text, m.end())))
            for start, end in spans:
                for other in targ_by_file.get(file, ()):
                    o_file, o_offset, o_length, o_canon, o_parameter = other
                    if start <= o_offset < end and o_canon == argument and o_parameter != parameter \
                            and (o_file, o_offset, o_length) not in sites:
                        sites.append((o_file, o_offset, o_length))
        for file, offset, length in sites:
            text = sources.text(file)
            written = text[offset:offset + length].decode("utf-8", "replace")
            edits.add(file, offset + length, 0, b"?", 5, f"type argument {written} -> {written}?")
        report["type-arguments"].append((parameter, argument, sites))

    # 3. Uses of a value that can now be absent.
    def absent(slot, narrowed):
        return marked_now(slot) and narrowed != "kept"

    tparam_targ = {}
    for key, node in nodes.items():
        if node.tparam and key in migration.marked and key not in migration.template_marked:
            tparam_targ[key] = True
    receiver_sites = {}
    payload_sites = {}
    for slot, kind, canon, narrowed, cast, read, site in sorted(migration.uses, key=repr):
        if not absent(slot, narrowed) or not kept(site[0]):
            continue
        node = nodes.get(slot)
        if kind in SAFE_USES:
            continue
        if node is not None and node.synthetic and node.name.startswith("$optional"):
            # The receiver of a `?.`, which already tests for absence.
            continue
        if node is not None and node.tparam and slot in tparam_targ and node.instance and in_template_text(sources, node, site):
            report["template-use"].append((site, kind, node))
            continue
        if kind == "receiver":
            if cast is not None:
                continue
            text = sources.text(site[0])
            if text is not None and EQUALITY_AFTER.match(text, site[1] + site[2]):
                continue
            receiver_sites.setdefault(site, (canon, slot))
            continue
        if kind == "some":
            report["some"].append((site, node, canon))
            continue
        if kind == "enum-payload" and canon != "$class" and "<" not in canon:
            # A payload's type stays as written: the value is cast where it
            # is packed, as a flow into a declaration left as written.
            if cast is None:
                payload_sites.setdefault(site, (canon, slot))
            continue
        report["refused-use"].append((site, kind, node, canon))
    for site, (canon, slot) in sorted(receiver_sites.items()):
        file, offset, length = site
        text = sources.text(file)
        if text is None:
            report["refused-use"].append((site, "receiver: source not readable", nodes.get(slot), canon))
            continue
        expression = text[offset:offset + length].decode("utf-8", "replace")
        following = text[offset + length:offset + length + 2]
        if not balanced(expression) or not following.startswith((b".", b"[")) or following.startswith(b".."):
            report["refused-use"].append((site, "receiver: expression extent not exact", nodes.get(slot), canon))
            continue
        owner = nodes.get(slot)
        spelling = spell(spellings, written_canon(owner) if owner is not None and canon == owner.type else canon, file,
                         sources, edits)
        if spelling is None:
            report["refused-use"].append((site, "receiver: no spelling of " + short(canon) + " in the file",
                                          nodes.get(slot), canon))
            continue
        edits.add(file, offset, 0, b"(", -length, "receiver")
        edits.add(file, offset + length, 0, f" as {spelling})".encode(), length, f"receiver {expression} as {spelling}")
        report["receivers"].append((site, expression, spelling, slot))

    # 3b. A possibly absent value that flows into a declaration left as
    # written (an author row decided present, or not decided): `(e as C)`
    # at the flow keeps the text checking and traps where today's nil would
    # have gone on. A flow of a `nil` itself is the author's and is listed.
    wrapped = set(receiver_sites)
    for key in sorted(migration.blocked):
        target = nodes.get(key)
        if target is None or migration.decided.get(key) == "optional":
            continue
        for origin, reason, site in sorted(migration.blocked[key], key=lambda b: (str(b[0]), b[1], str(b[2]))):
            if not (isinstance(site, tuple) and len(site) == 3 and isinstance(site[1], int)) or not kept(site[0]):
                continue
            if origin is None or reason not in ("argument", "return", "initializer", "assignment"):
                report["flows-listed"].append((site, reason, key))
                continue
            file, offset, length = site
            if site in wrapped:
                continue
            text = sources.text(file)
            expression = text[offset:offset + length].decode("utf-8", "replace") if text else ""
            spelling = spell(spellings, written_canon(target), file, sources, edits)
            if not expression or not balanced(expression) or spelling is None or target.elem:
                report["flows-listed"].append((site, reason, key))
                continue
            after = text[offset + length:]
            if re.match(rb'\)?\s*as\s+' + re.escape(spelling.encode()) + rb'(?![A-Za-z0-9_.?])', after):
                continue    # already written `e as C`
            wrapped.add(site)
            cast_at(edits, text, site, expression, spelling, "receiver flow")
            report["flows"].append((site, expression, spelling, key))

    for site, (canon, slot) in sorted(payload_sites.items()):
        file, offset, length = site
        text = sources.text(file)
        expression = text[offset:offset + length].decode("utf-8", "replace") if text else ""
        spelling = spell(spellings, canon, file, sources, edits)
        node = nodes.get(slot)
        if node is not None and any(reason == "foreign-null" for reason, _, _ in migration.seeds.get(slot, ())):
            # The null pointer itself: the payload's type is the author's
            # (it becomes optional; a cast would trap on every null).
            report["refused-use"].append((site, "enum-payload: a null pointer, the payload's type becomes optional",
                                          node, canon))
            continue
        if not expression or not balanced(expression) or spelling is None or site in wrapped:
            report["refused-use"].append((site, "enum-payload", node, canon))
            continue
        wrapped.add(site)
        cast_at(edits, text, site, expression, spelling, "payload")
        report["payloads"].append((site, expression, spelling, slot))

    # 3c. `x?.m` on a receiver the new typing proves present: `?.` on a
    # non-optional is an error (E0494, DESIGN 2.3). The compiler stores the
    # receiver of each `?.` in a `$optional` slot; when every value stored
    # there is a declaration left non-optional, or a read the narrowing rule
    # proves present, the receiver is lifted, `(x as C?)?.m` (DESIGN 2.3.1,
    # `C` as `C?`). That keeps the expression's type (`M?`, which a `?? d`, a
    # match or a comparison after it needs) and its value: the receiver is
    # present, so the member is read as before and a `?? d` never takes `d`.
    into_optional = collections.defaultdict(list)
    for source, targets in migration.edges.items():
        for target, kind, site, narrowed, cast in targets:
            node = nodes.get(target)
            if node is not None and node.synthetic and node.name.startswith("$optional"):
                into_optional[(node.file, node.offset, node.length)].append((source, kind, site, narrowed, target))
    for place, flows in sorted(into_optional.items()):
        if not kept(place[0]):
            continue
        present = all(not absent(source, narrowed) for source, kind, site, narrowed, target in flows)
        if not present:
            continue
        if any(nodes.get(source) is None or nodes[source].tparam or OPTIONAL_DECLARATION.match(nodes[source].type)
               for source, *_ in flows):
            continue    # an optional already, or one a type argument decides
        sites = {site for _, _, site, _, _ in flows}
        # The type as the text writes it: in a generic's body the template's
        # (`Cell<T>`), the same for every instance.
        canons = {written_canon(nodes[source]) if nodes[source].type == nodes[target].type else nodes[target].type
                  for source, *_, target in flows}
        why = None
        if len(sites) != 1 or len(canons) != 1:
            why = "the receiver is stored from more than one place or type"
        site = next(iter(sites))
        canon = next(iter(canons))
        file, offset, length = site
        text = sources.text(file)
        expression = text[offset:offset + length].decode("utf-8", "replace") if text is not None else ""
        if why is None and (not expression or not balanced(expression) or
                            not re.match(rb'\s*\?\.', text[offset + length:offset + length + 8])):
            why = "receiver extent not exact"
        spelling = None
        if why is None:
            spelling = spell(spellings, canon, file, sources, edits)
        if why is None and spelling is None:
            why = "no spelling of " + short(canon) + " in the file"
        if why is not None:
            report["refused-lift"].append((site, why, expression))
            continue
        simple = re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*(?:\s*\.\s*[A-Za-z_][A-Za-z0-9_]*|\s*\(.*\)|\s*\[.*\])*',
                              expression, re.S) or (expression.startswith("(") and expression.endswith(")") and
                                                    balanced(expression[1:-1]))
        label = f"optional access {expression}?. -> ({expression} as {spelling}?)?."
        if simple:
            edits.add(file, offset, 0, b"(", -length, label)
            edits.add(file, offset + length, 0, f" as {spelling}?)".encode(), length, label)
        else:
            edits.add(file, offset, 0, b"((", -length, label)
            edits.add(file, offset + length, 0, f") as {spelling}?)".encode(), length, label)
        report["lifted-access"].append((site, expression, spelling))

    # 4. Casts of such a value. One whose value flows into a declaration
    # left as written is the cast step 3b writes: it keeps `as D`.
    casts_into_present = {cast for targets in migration.edges.values()
                          for target, kind, site, narrowed, cast in targets
                          if cast is not None and target in migration.cut and migration.decided.get(target) != "optional"}
    for site, consumers in sorted(migration.cast_consumers.items()):
        if site not in migration.casts or not kept(site[0]):
            continue
        sources_absent = [c for c in consumers if absent(c[1], c[2])]
        if not sources_absent:
            continue
        if all(kind == "receiver" for kind, _, _ in sources_absent) or site in casts_into_present:
            report["casts-kept"].append(site)
            continue
        file, offset, length = site
        text = sources.text(file)
        expression = text[offset:offset + length].decode("utf-8", "replace") if text else ""
        if not re.search(r'\bas\s+[A-Za-z_][A-Za-z0-9_.<>, ]*$', expression):
            report["refused-cast"].append((site, expression))
            continue
        edits.add(file, offset + length, 0, b"?", 6, f"cast {expression} -> {expression}?")
        report["casts"].append((site, expression))

    # 4b. A written `nil as D` with a present D: nil is a value of D? only.
    # Where it is packed into `any`, the expected type is the author's
    # (`any?`); the report lists each.
    for site, canon in sorted(migration.casts.items()):
        file, offset, length = site
        if not kept(file):
            continue
        text = sources.text(file)
        expression = text[offset:offset + length].decode("utf-8", "replace") if text else ""
        m = re.fullmatch(r'\(?\s*nil\s*\)?\s+as\s+([A-Za-z_][A-Za-z0-9_.<>, ]*)', expression)
        if not m or text[offset + length:offset + length + 1] == b"?" or OPTIONAL_DECLARATION.match(canon):
            continue
        edits.add(file, offset + length, 0, b"?", 6, f"cast {expression} -> {expression}?")
        report["nil-casts"].append((site, expression))

    # 5. Optional<X> -> X?, and X?? for a field a derived JSON codec decodes,
    # where a present `null` is Some(nil) today.
    three_state = {}
    for file, offset, length in sorted(migration.json_three_state):
        if not kept(file):
            continue
        field = Node()
        name = IDENTIFIER.match(sources.text(file), offset)
        if not name:
            continue
        field.file, field.offset, field.length, field.kind = file, offset, len(name[0]), "field"
        field.name = name[0].decode("utf-8", "replace")
        place = declared_type_place(sources.text(file), field)
        if place and place[0] == "written":
            three_state[(file, place[1])] = field
    for (file, offset, length), (canon, _) in sorted(types_at.items()):
        if not OPTIONAL_DECLARATION.match(canon) or not kept(file):
            continue
        text = sources.text(file)
        whole = text[offset:offset + length]
        inner = [(o, l) for (f, o, l) in types_at if f == file and o > offset and o + l < offset + length]
        if NEW_SPELLING.fullmatch(whole):
            # Already written `X?`: a second run leaves it as it is.
            continue
        if not inner:
            report["refused-optional"].append(((file, offset, length), "argument not resolved"))
            continue
        argument = min(inner, key=lambda p: (p[0], -p[1]))
        a_offset, a_length = argument
        prefix = text[offset:a_offset]
        suffix = text[a_offset + a_length:offset + length]
        if not re.fullmatch(rb'(?:[A-Za-z_][A-Za-z0-9_]*\s*\.\s*)*Optional\s*<\s*', prefix) or \
                not re.fullmatch(rb'\s*>', suffix):
            report["refused-optional"].append(((file, offset, length), "text is not Optional<...>: "
                                               + whole.decode("utf-8", "replace")))
            continue
        argument_text = text[a_offset:a_offset + a_length]
        needs_parentheses = argument_text.lstrip().startswith(b"func") or argument_text.lstrip().startswith(b"&")
        edits.add(file, offset, a_offset - offset, b"(" if needs_parentheses else b"", 1, "Optional<")
        mark = b"??" if (file, offset) in three_state else b"?"
        edits.add(file, a_offset + a_length, offset + length - a_offset - a_length,
                  b")" + mark if needs_parentheses else mark, 7, "Optional>")
        report["optional-spelling"].append((file, offset, whole.decode("utf-8", "replace")))
        if (file, offset) in three_state:
            report["json-three-state"].append((three_state[(file, offset)], whole.decode("utf-8", "replace")))

    # 6. The foreign interface.
    for kind, site, receiver in sorted(migration.foreign, key=lambda f: (f[1], f[0])):
        file, offset, length = site
        if not kept(file):
            continue
        text = sources.text(file)
        expression = text[offset:offset + length].decode("utf-8", "replace")
        if kind not in expression:
            continue
        if kind == "null_segment":
            if not re.fullmatch(r'(?:[A-Za-z_][A-Za-z0-9_]*\.)*null_segment\(\s*\)', expression):
                report["refused-foreign"].append((site, expression))
                continue
            edits.add(file, offset, length, b"nil", 3, "null_segment() -> nil")
            report["foreign"].append((site, expression, "nil"))
        elif kind == "is_null" and receiver:
            r_offset, r_length = receiver
            subject = text[r_offset:r_offset + r_length].decode("utf-8", "replace")
            if expression != subject + ".is_null()" or not balanced(subject):
                report["refused-foreign"].append((site, expression))
                continue
            before = text[:offset].rstrip()[-1:]
            after = text[offset + length:].lstrip()[:1]
            new = f"{subject} == nil" if before == b"(" and after == b")" else f"({subject} == nil)"
            edits.add(file, offset, length, new.encode(), 3, f"{expression} -> {new}")
            report["foreign"].append((site, expression, new))

    # 7. Rows the tool lists and never writes.
    for site, slots in sorted(migration.equals):
        if any(absent(k, n) for k, n in slots) and kept(site[0]):
            report["equals"].append(site)
    for key in sorted(migration.blocked):
        if kept(nodes[key].file):
            report["author"].append(key)
    for (file, cls, name, kind), places in sorted(migration.unassigned.items()):
        if not kept(file):
            continue
        helper = any(h for _, h, _ in places)
        if helper:
            report["helper"].append((file, cls, name, kind, sorted(p for p, _, _ in places)))
        elif kind == "value":
            report["value-unassigned"].append((file, cls, name, sorted(p for p, _, _ in places)))
        else:
            report["reference-unassigned"].append((file, cls, name, sorted(p for p, _, _ in places)))
    for (file, cls, name, kind), keys in sorted(migration.no_init.items()):
        if kept(file):
            report["no-init"].append((file, cls, name, kind))
    for row in sorted(migration.init_uses):
        if kept(row[0][0]):
            report["instance"].append(row)
    return edits, report


def element_place(migration, file, offset, length):
    """The element type of a written `X[]` or `X[list]` type: the text
    before its last suffix."""
    text = migration.sources.text(file)
    whole = text[offset:offset + length]
    m = re.fullmatch(rb'(.*?)\s*\[\s*(?:list)?\s*\]', whole, re.S)
    if not m or not m[1]:
        return None
    canon = migration.types[(file, offset, length)][0]
    inner = re.fullmatch(r'\[(?:array|list)\]<(.*)>', canon)
    return (offset, len(m[1]), inner[1] if inner else canon)


TEMPLATE_PARAMETER = re.compile(r'\$[A-Za-z_][A-Za-z0-9_]*@([^#<>,]*)#(\d+)$')
_template_extents = {}


def template_extent(sources, parameter):
    """The bytes of the generic that declares type parameter `parameter`
    (`$T@file#offset`): from the parameter to the `;` that ends the
    declaration, found by bracket depth."""
    if parameter in _template_extents:
        return _template_extents[parameter]
    extent = None
    m = TEMPLATE_PARAMETER.match(parameter)
    text = sources.text(m[1]) if m else None
    if text is not None:
        start, depth = int(m[2]), 0
        for kind, value, begin, end in tokens(text, start):
            if kind != "punct":
                continue
            if value in (b"(", b"[", b"{"):
                depth += 1
            elif value in (b")", b"]", b"}"):
                depth -= 1
                if depth < 0:
                    extent = (m[1], start, begin)
                    break
            elif value == b";" and depth == 0:
                extent = (m[1], start, end)
                break
    _template_extents[parameter] = extent
    return extent


GENERIC_NAME = re.compile(r'([A-Za-z_][A-Za-z0-9_]*@[^#<>,]*#\d+)<')


def type_applications(canon):
    """Each generic applied in a canonical type: (generic, [arguments]),
    nested ones included (`Box@f#1<List@g#2<$T@h#3>>` gives both)."""
    for m in GENERIC_NAME.finditer(canon or ""):
        arguments, depth, start = [], 0, m.end()
        for i in range(m.end(), len(canon)):
            c = canon[i]
            if c == "<":
                depth += 1
            elif c == ">" and canon[i - 1] != "-":
                if depth == 0:
                    arguments.append(canon[start:i])
                    break
                depth -= 1
            elif c == "," and depth == 0:
                arguments.append(canon[start:i])
                start = i + 1
        else:
            continue
        yield m[1], arguments


_generic_parameters = {}


def generic_parameters(sources, generic):
    """The type parameters of the generic declared at `Name@file#offset`, in
    order, as `$P@file#offset`; None when its text is not read."""
    if generic in _generic_parameters:
        return _generic_parameters[generic]
    found = None
    m = re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*@([^#<>,]*)#(\d+)', generic)
    text = sources.text(m[1]) if m else None
    if text is not None:
        stream = tokens(text, int(m[2]))
        for kind, value, begin, end in stream:
            if value in (b";", b"{", b"(") or begin > int(m[2]) + 4096:
                break
            if value != b"<":
                continue
            found, depth, expect = [], 0, True
            for kind, value, begin, end in stream:
                if value in (b"<", b"(", b"["):
                    depth += 1
                elif value in (b">", b")", b"]"):
                    if depth == 0:
                        break
                    depth -= 1
                elif value == b"," and depth == 0:
                    expect = True
                elif expect and depth == 0 and kind == "name":
                    found.append(f"${value.decode()}@{m[1]}#{begin}")
                    expect = False
            break
    _generic_parameters[generic] = found
    return found


def function_parameter(sources, parameter):
    """Whether `$P@file#offset` is a type parameter of a function (`func<P>`),
    not of a class, interface or record."""
    m = TEMPLATE_PARAMETER.fullmatch(parameter or "")
    text = sources.text(m[1]) if m else None
    return text is not None and re.search(rb'\bfunc\s*<[^;{}()=]*$', text[max(0, int(m[2]) - 512):int(m[2])]) is not None


def function_parameter_links(migration):
    """For each type parameter of a generic type, the type parameters of
    generic functions whose result or parameter types apply that generic to
    them: `create = func<T> -> ArrayDeque<T>` links ArrayDeque's `T` to
    create's `T`, read from the template of each declaration in an instance."""
    links = collections.defaultdict(set)
    sources = migration.sources
    for node in migration.nodes.values():
        if not node.template:
            continue
        for generic, arguments in type_applications(node.template):
            for position, argument in enumerate(arguments):
                if not TEMPLATE_PARAMETER.fullmatch(argument) or not function_parameter(sources, argument):
                    continue
                parameters = generic_parameters(sources, generic)
                if parameters and position < len(parameters) and parameters[position] != argument:
                    links[parameters[position]].add(argument)
    return links


def written_canon(node):
    """The type to spell for a declaration: in an instance of a generic, the
    type its template writes (`Node<K, V>`, not `Node<Code, int>`)."""
    if node.instance and node.template and not node.tparam:
        return node.template
    return node.type


def in_template_text(sources, node, site):
    """Whether a use lies in the text of the generic whose type parameter
    the slot has; uses in client code take a receiver cast instead."""
    extent = template_extent(sources, node.template)
    if extent is None:
        return site[0] == node.file
    return site[0] == extent[0] and extent[1] <= site[1] < extent[2]


def short(canon):
    return re.sub(r'@[^#<>,]*#\d+', '', canon or "")


# ---------------------------------------------------------------------------
# Report

def write_marks(out, migration, report):
    """Every marked declaration of a kept file, one per line, with what the
    rewrite did with it and its chain back to the seed: the list to read
    against another inference."""
    nodes = migration.nodes
    disposition = {}
    for node, reason, written in report["declarations"]:
        disposition.setdefault(node.key, "rewritten" if written != "added" else "rewritten (type added)")
    for node, reason in report["inferred"]:
        disposition.setdefault(node.key, "type follows from the initializer")
    for node, reason in report["through-type-argument"]:
        disposition.setdefault(node.key, "through a type argument (the template keeps T)")
    for node, reason in report["synthetic"]:
        disposition.setdefault(node.key, "compiler-made, no text")
    for node, written in report["already-optional"]:
        disposition.setdefault(node.key, "already optional (" + written + ")")
    for key in report["author"]:
        disposition.setdefault(key, "author row")
    refused = {}
    for file, offset, why, label in report["refused"]:
        refused.setdefault(label, why)
    rows = []
    for key in migration.marked:
        if key[0] == "targ" or not migration.kept(nodes[key]):
            continue
        node = nodes[key]
        what = disposition.get(key) or ("refused: " + refused[node.label()] if node.label() in refused else "other")
        steps = migration.chain(key)
        chain = " <- ".join(reason if step == key else f"{step_label(nodes, step)} ({reason})"
                            for step, reason, site in steps)
        seed_site = steps[-1][2] if steps else None
        if isinstance(seed_site, tuple) and len(seed_site) == 3 and isinstance(seed_site[1], int):
            text = migration.sources.text(seed_site[0])
            line = text.count(b"\n", 0, seed_site[1]) + 1 if text else 0
            chain += f" at {seed_site[0]}:{line}"
        rows.append((node.file, node.offset, node.kind, node.name, node.elem, node.instance or "",
                     f"{node.label()}{' in ' + short(node.instance) if node.instance else ''} ; {what} ; {chain}\n"))
    for row in sorted(rows):
        out.write(row[-1])


def step_label(nodes, key):
    if key is None:
        return "-"
    if key[0] == "targ":
        return f"type argument {short(key[2])} of {short(key[1])}"
    node = nodes.get(key)
    return node.label() + (f" in {short(node.instance)}" if node.instance else "") if node else str(key)


def write_report(out, migration, edits, report, applied):
    nodes = migration.nodes
    marked = [k for k in migration.marked if k[0] != "targ" and migration.kept(nodes[k])]
    w = out.write
    w(f"programs analyzed: {migration.programs}\n")
    w(f"programs that did not compile: {len(migration.failed)}\n")
    for name in sorted(migration.failed):
        w(f"  {name}\n")
    seeds = sum(1 for k in marked if migration.marked[k][0] in SEED_REASONS)
    w(f"marked declarations: {len(marked)} (seeds {seeds}, through a flow {len(marked) - seeds}; "
      f"elements {sum(1 for k in marked if k[4])})\n")
    texts = {k[:5] for k in marked}
    w(f"  in the source text (each instance of a generic counted once): {len(texts)} "
      f"(exported {sum(1 for t in texts if any(nodes[k].export for k in marked if k[:5] == t))})\n")
    reasons = collections.Counter(migration.marked[k][0] for k in marked)
    w("  by reason: " + ", ".join(f"{r} {c}" for r, c in sorted(reasons.items())) + "\n")
    w(f"  exported (a parameter counts with its exported function): {sum(1 for k in marked if nodes[k].export)} "
      f"(public library modules {sum(1 for k in marked if nodes[k].public)})\n")
    w(f"  inside a generic's instance, marked through its type argument: {len(report['through-type-argument'])}\n")
    w(f"  compiler-made declarations (no text): {len(report['synthetic'])}\n")
    w(f"author rows (exported from a public library module, not rewritten): {len(report['author'])}\n")
    w(f"type arguments made optional: {len(report['type-arguments'])}\n")
    counts = collections.Counter(reason.split(" ")[0] if not reason.startswith(("receiver", "cast", "type"))
                                 else reason.split(" ")[0] for edits_ in edits.by_file.values() for *_, reason in edits_)
    w(f"rewrites: declarations {len(report['declarations'])}, receivers {len(report['receivers'])}, casts "
      f"{len(report['casts'])}, flows into declarations left as written {len(report['flows'])}, casts of nil {len(report['nil-casts'])}, enum payloads {len(report['payloads'])}, Optional spellings {len(report['optional-spelling'])}, foreign "
      f"{len(report['foreign'])}, type-argument sites {sum(len(s) for _, _, s in report['type-arguments'])}, "
      f"optional accesses on a present receiver {len(report['lifted-access'])}\n")
    w(f"declarations whose type follows from the initializer (no edit): {len(report['inferred'])}\n")
    w(f"marked declarations already written optional (no edit of their own): {len(report['already-optional'])}\n")
    w(f"casts used as a receiver or into a declaration left as written (kept, they trap as the read did): "
      f"{len(report['casts-kept'])}\n")
    refused = (len(report['refused']) + len(report['refused-use']) + len(report['refused-cast']) +
               len(report['refused-optional']) + len(report['refused-foreign']) + len(report['refused-targ']) +
               len(report['refused-lift']) + len(edits.refused))
    w(f"refused sites: {refused}\n")
    w(f"listed, never rewritten: Some(e) {len(report['some'])}, written equals {len(report['equals'])}, "
      f"uses in a generic made optional {len(report['template-use'])}, fields assigned in a helper "
      f"{len(report['helper'])}, value fields unassigned {len(report['value-unassigned'])}, classes without init "
      f"{len(report['no-init'])}, uses of a partial instance {len(report['instance'])}\n")
    json_fields = sorted(key for key, seeds in migration.seeds.items()
                         if any(seed[0] == "json-null" for seed in seeds) and migration.kept(migration.nodes[key]))
    w(f"JSON: record fields a derived codec decodes from null (seeded) {len(json_fields)}, Optional<R> fields "
      f"written R?? {len(report['json-three-state'])}, payloads and elements listed {len(migration.json_listed)}\n")
    w(f"files changed: {len(applied)}\n")
    unreached = sorted((file, entry[1], entry[2], entry[0]) for (file, offset), entry in migration.generics.items()
                       if entry[3] == 0 and not os.path.isabs(file) and
                       (not migration.only or any(file == p or file.startswith(p + "/") for p in migration.only)))
    w(f"generics no program instantiates (bodies not analyzed): {len(unreached)}\n")
    w(f"left to a hand (programs it cannot analyze that hold nil or Optional, literals it cannot write): "
      f"{len(migration.manual)}\n")
    if migration.literals_written:
        w(f"embedded programs rewritten: {len(migration.literals_written)}\n")

    def place(site):
        file, offset, length = site
        text = migration.sources.text(file)
        line = text.count(b"\n", 0, offset) + 1 if text else 0
        column = offset - (text.rfind(b"\n", 0, offset) + 1) + 1 if text else 0
        return f"{file}:{line}:{column}"

    def node_label(key):
        if key is None:
            return "-"
        if key[0] == "targ":
            return f"type argument {short(key[2])} of {short(key[1])}"
        node = nodes.get(key)
        return node.label() + (f" in {short(node.instance)}" if node and node.instance else "") if node else str(key)

    def chain(key):
        parts = []
        for step, reason, site in migration.chain(key):
            where = f" at {place(site)}" if isinstance(site, tuple) and len(site) == 3 and isinstance(site[1], int) \
                else ""
            parts.append(f"{reason}{where} <- " if step != key else f"{reason}{where}")
        out_parts = []
        for step, reason, site in migration.chain(key)[1:]:
            out_parts.append(node_label(step))
        return " <- ".join([migration.marked[key][0]] + out_parts)

    w("\nmarked declarations, rewritten (reason, then the chain back to the seed):\n")
    for node, reason, written in sorted(report["declarations"], key=lambda r: r[0].key):
        w(f"  {node.label()}: {written if written != 'added' else '(type added)'} ; {chain(node.key)}\n")
    w("\nmarked declarations whose type follows from the initializer:\n")
    for node, reason in sorted(report["inferred"], key=lambda r: r[0].key):
        w(f"  {node.label()} ; {chain(node.key)}\n")
    w("\ndeclarations of type T in an instance whose type argument became optional:\n")
    for node, reason in sorted(report["through-type-argument"], key=lambda r: r[0].key):
        w(f"  {node.label()} in {short(node.instance)}\n")
    w("\ntype arguments made optional (every place the instance is written):\n")
    for parameter, argument, sites in report["type-arguments"]:
        key = ("targ", parameter, argument)
        w(f"  {short(argument)} for {short(parameter)} ; {chain(key)}\n")
        for site in sites:
            w(f"    {place(site)}\n")
    # A type argument made optional is correct under the rules, but every
    # read of the instance's value then needs a cast: the author may prefer
    # to restructure the code.
    w("\ncorrect but costly (type arguments made optional, with the receiver casts each adds):\n")
    casts = collections.Counter()
    for site, expression, spelling, slot in report["receivers"]:
        for step, reason, origin_site in migration.chain(slot):
            if step is not None and step[0] == "targ":
                casts[step] += 1
                break
    for parameter, argument, sites in report["type-arguments"]:
        key = ("targ", parameter, argument)
        w(f"  {short(argument)}? for {short(parameter)}: {casts[key]} casts; written at "
          + ", ".join(place(site) for site in sites) + "\n")
    w("\nauthor rows (not rewritten; flows into them and marks that wait on them):\n")
    for key in report["author"]:
        node = nodes[key]
        w(f"  {node.label()} [{node.path}]\n")
        for origin, reason, site in sorted(migration.blocked[key], key=lambda b: (str(b[0]), b[1], str(b[2]))):
            where = f" at {place(site)}" if isinstance(site, tuple) and len(site) == 3 and isinstance(site[1], int) else ""
            w(f"    in: {reason}{where} from {node_label(origin)}\n")
        if migration.would_mark.get(key):
            w(f"    would mark {len(migration.would_mark[key])} more\n")
    w("\nreceivers wrapped in 'as C':\n")
    for site, expression, spelling, slot in report["receivers"]:
        w(f"  {place(site)} ({expression} as {spelling}) ; {node_label(slot)}\n")
    w("\nflows into a declaration left as written, wrapped in 'as C':\n")
    for site, expression, spelling, key in report["flows"]:
        w(f"  {place(site)} ({expression} as {spelling}) into {node_label(key)}\n")
    w("\ncasts of nil written 'nil as D?' (where one is packed into any, that parameter becomes any? by hand):\n")
    for site, expression in report["nil-casts"]:
        w(f"  {place(site)} {expression}\n")
    w("\nenum payloads (their types stay as written), wrapped in 'as C':\n")
    for site, expression, spelling, key in report["payloads"]:
        w(f"  {place(site)} ({expression} as {spelling}) from {node_label(key)}\n")
    w("\nflows into a declaration left as written that it cannot wrap (a nil, or no text to wrap):\n")
    for site, reason, key in sorted(report["flows-listed"], key=lambda r: (r[0], r[1], r[2])):
        w(f"  {place(site)} {reason} into {node_label(key)}\n")
    w("\noptional accesses on a receiver that is never absent, written '(x as C?)?.':\n")
    for site, expression, spelling in report["lifted-access"]:
        w(f"  {place(site)} ({expression} as {spelling}?)?.\n")
    w("\ncasts rewritten to 'as D?':\n")
    for site, expression in report["casts"]:
        w(f"  {place(site)} {expression}\n")
    w("\ncasts used as a receiver, kept:\n")
    for site in report["casts-kept"]:
        w(f"  {place(site)}\n")
    w("\nforeign interface:\n")
    for site, before, after in report["foreign"]:
        w(f"  {place(site)} {before} -> {after}\n")
    w("\nOptional<X> spellings rewritten:\n")
    for file, offset, whole in report["optional-spelling"]:
        w(f"  {place((file, offset, 0))} {whole}\n")
    w("\nrefused sites:\n")
    for file, offset, why, label in sorted(report["refused"]):
        w(f"  {place((file, offset, 0))} declaration: {why} ({label})\n")
    for site, kind, node, canon in sorted(report["refused-use"], key=lambda r: (r[0], r[1])):
        w(f"  {place(site)} a possibly absent {short(canon)} used as {kind} ; {node_label(node.key if node else None)}\n")
    for site, expression in report["refused-cast"]:
        w(f"  {place(site)} cast not rewritten: {expression}\n")
    for site, why in report["refused-optional"]:
        w(f"  {place(site)} Optional spelling: {why}\n")
    for site, expression in report["refused-foreign"]:
        w(f"  {place(site)} foreign: {expression}\n")
    for site, why, expression in sorted(report["refused-lift"]):
        w(f"  {place(site)} optional access on a receiver that is never absent: {why} ({expression})\n")
    for parameter, argument, why in report["refused-targ"]:
        w(f"  type argument {short(argument)} for {short(parameter)}: {why}\n")
    for file, offset, why, reason in sorted(edits.refused):
        w(f"  {place((file, offset, 0))} edit not applied: {why} ({reason})\n")
    w("\nJSON: record fields a derived codec decodes from null (seeded json-null, rewritten as any mark):\n")
    for key in json_fields:
        w(f"  {node_label(key)}\n")
    w("\nJSON: Optional<R> fields a derived codec decodes, where a present null is Some(nil): written R??\n")
    for field, written in sorted(report["json-three-state"], key=lambda r: (r[0].file, r[0].offset)):
        w(f"  {place((field.file, field.offset, 0))} field {field.name}: {written}\n")
    w("\nJSON: variant payloads and tuple elements a derived codec decodes from null (listed, never rewritten):\n")
    for kind, slot, site, derive in sorted(migration.json_listed):
        w(f"  {place(site)} {kind} {slot} ; codec derived at {derive[0]}:{derive[1]}:{derive[2]}\n")
    w("\nSome(e) with a possibly absent e (C? or C?? is the author's):\n")
    for site, node, canon in sorted(report["some"], key=lambda r: r[0]):
        w(f"  {place(site)} ; {node_label(node.key if node else None)}\n")
    w("\nwritten a.equals(b) with a possibly absent b:\n")
    for site in report["equals"]:
        w(f"  {place(site)}\n")
    w("\nuses in the body of a generic whose type argument became optional:\n")
    for site, kind, node in sorted(report["template-use"], key=lambda r: (r[0], r[1])):
        w(f"  {place(site)} {kind} ; {node_label(node.key)}\n")
    w("\nfields a constructor path leaves unassigned (reference: marked; R1 makes the read trap 'nil class "
      "reference' where it trapped 'read of an uninitialized field'):\n")
    for file, cls, name, places in report["reference-unassigned"]:
        w(f"  {file} {cls}.{name}: " + ", ".join(f"{p[0]}:{p[1]}:{p[2]}" for p in places) + "\n")
    w("\nfields assigned in a helper (never marked):\n")
    for file, cls, name, kind, places in report["helper"]:
        w(f"  {file} {cls}.{name} {kind}: " + ", ".join(f"{p[0]}:{p[1]}:{p[2]}" for p in places) + "\n")
    w("\nvalue fields a constructor path leaves unassigned:\n")
    for file, cls, name, places in report["value-unassigned"]:
        w(f"  {file} {cls}.{name}: " + ", ".join(f"{p[0]}:{p[1]}:{p[2]}" for p in places) + "\n")
    w("\nclasses without init whose fields have no initializer:\n")
    for file, cls, name, kind in report["no-init"]:
        w(f"  {file} {cls}.{name} {kind}\n")
    w("\nuses of instance in a constructor (r2 partial, r3 open class):\n")
    for (file, line, column, cls, open_), rule, what, at in report["instance"]:
        w(f"  {file}:{line}:{column} {cls} {rule} {what} at {at[0]}:{at[1]}:{at[2]}\n")
    w("\ncompiler-made declarations that are marked (no text to rewrite):\n")
    for node, reason in sorted(report["synthetic"], key=lambda r: r[0].key):
        w(f"  {node.label()} ; {chain(node.key)}\n")
    w("\nleft to a hand:\n")
    for where, why in sorted(migration.manual):
        w(f"  {where}: {why}\n")
    w("\nembedded programs rewritten (host, line of the literal):\n")
    for literal, before, after in sorted(migration.literals_written, key=lambda r: (r[0].host, r[0].line)):
        w(f"  {literal.host}:{literal.line}\n")
    w("\ngenerics no program instantiates (their bodies were not analyzed; add a program that uses them):\n")
    for file, line, column, name in unreached:
        w(f"  {file}:{line}:{column} {name}\n")


# ---------------------------------------------------------------------------
# Programs

def library_program(root, directory):
    """Programs that import every public module of the library: one with
    the foreign interface (`Std.DynamicForeign`, `Std.Reflect.Ffi`) and one
    with the rest, since a program that spawns a task cannot use it."""
    names = []
    base = os.path.join(root, "stdlib")
    for folder, subfolders, files in os.walk(base):
        subfolders.sort()
        relative = os.path.relpath(folder, base).replace(os.sep, "/")
        if "internal" in relative.split("/"):
            continue
        for file in sorted(files):
            if not file.endswith(".nra"):
                continue
            parts = ([] if relative == "." else relative.split("/")) + [file[:-4]]
            names.append(".".join("".join(w[:1].upper() + w[1:] for w in p.split("-")) for p in parts))
    foreign = [n for n in names if n.startswith(("Std.DynamicForeign.", "Std.Reflect.Ffi."))]
    paths = []
    for label, group in (("whole_library", sorted(set(names) - set(foreign))), ("foreign_library", sorted(set(foreign)))):
        path = os.path.join(directory, label + ".nra")
        with open(path, "w", encoding="utf-8") as handle:
            for name in group:
                handle.write(f"import {name} as _;\n")
        paths.append(path)
    return paths


# The parts of the repository's corpus (--corpus): the files each rewrites.
# All three analyze the same programs (the library, its probe and every
# program of tests/, examples/ and templates/), so a declaration of one part
# that a flow from another reaches is decided the same way in each.
CORPUS_PARTS = {"library": ["stdlib"], "tests": ["tests", "examples", "templates"]}
CORPUS_PROGRAMS = ("tests/", "examples/", "templates/")
# Neura held in other files: tests' Python, C++ and CMake literals, the
# ```neura blocks of the Markdown pages, and the `.fixed` expectations.
NIL_HINT = re.compile(r"\bnil\b|\bOptional\s*<|null_segment|is_null")


def tree_files(root):
    """The tracked files of the tree, or every file when it is no checkout."""
    try:
        output = subprocess.run(["git", "ls-files", "-z"], cwd=root, capture_output=True, check=True).stdout
        files = [name.decode("utf-8") for name in output.split(b"\0") if name]
        if files:
            return sorted(files)
    except (OSError, subprocess.CalledProcessError):
        pass
    found = []
    for folder, subfolders, names in os.walk(root):
        subfolders[:] = sorted(d for d in subfolders if not d.startswith(".") and d != "build")
        for name in names:
            found.append(os.path.relpath(os.path.join(folder, name), root).replace(os.sep, "/"))
    return sorted(found)


def corpus_programs(root, files):
    """Every program of tests/, examples/ and templates/, with the support
    directory of its test area (`-I tests/stdlib/<area>/support`, as the
    area's tests pass it) where it has one."""
    programs = []
    for path in files:
        if not path.endswith(".nra") or not path.startswith(CORPUS_PROGRAMS):
            continue
        parts = path.split("/")
        support = "/".join(parts[:3] + ["support"]) if len(parts) >= 4 and parts[1] == "stdlib" else None
        if support and os.path.isdir(os.path.join(root, support)):
            programs.append(f"{path} -I {support}")
        else:
            programs.append(path)
    return programs


def load_script(name):
    """A script beside this one, by file name (`migrate.py`)."""
    import importlib.util
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), name)
    module_name = "nil_migrate_" + re.sub(r'\W', '_', name)
    if module_name in sys.modules:
        return sys.modules[module_name]
    spec = importlib.util.spec_from_file_location(module_name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = module
    saved = sys.argv
    try:
        sys.argv = [path]
        spec.loader.exec_module(module)
    finally:
        sys.argv = saved
    return module


class Literal:
    """A program held in another file: its host, where it lies, and how its
    text is written back."""
    __slots__ = ("host", "kind", "line", "start", "end", "content", "raw", "indent", "block", "name")


def embedded_literals(root, files):
    """The Neura programs held in other files, in file order: the literals
    of tests' Python, C++ and CMake files that look like Neura (the rule of
    scripts/migrate.py), each ```neura block of a Markdown page, and each
    `.fixed` expectation (whose edits belong to its test, see below)."""
    migrate = load_script("migrate.py")
    examples = load_script("check-doc-examples.py")
    literals = []
    for path in files:
        suffix = os.path.splitext(path)[1]
        host_kind = ".cmake" if path.endswith("CMakeLists.txt") else suffix
        full = os.path.join(root, path)
        if path.startswith("tests/") and host_kind in migrate.EMBEDDED:
            text = open(full, encoding="utf-8", errors="replace").read()
            name = path if host_kind == suffix else path + ".cmake"
            for start, end, content, raw in migrate.embedded_blocks(name, text):
                literal = Literal()
                literal.host, literal.kind, literal.start, literal.end = path, host_kind, start, end
                literal.line, literal.content, literal.raw = text.count("\n", 0, start) + 1, content, raw
                literal.indent, literal.block = 0, None
                literals.append(literal)
        elif path.endswith(".md"):
            text = open(full, encoding="utf-8", errors="replace").read()
            lines = text.split("\n")
            for index, language, content in examples.fenced_blocks(lines):
                if language != "neura":
                    continue
                indent = len(lines[index]) - len(lines[index].lstrip(" "))
                body = "\n".join(line[indent:] if line[:indent].strip() == "" else line for line in content.split("\n"))
                literal = Literal()
                literal.host, literal.kind, literal.line = path, ".md", index + 1
                literal.start, literal.end = index + 1, index + 1 + content.count("\n")
                literal.content, literal.raw, literal.indent, literal.block = body, True, indent, None
                literals.append(literal)
        elif path.startswith("tests/") and path.endswith(".fixed"):
            literal = Literal()
            literal.host, literal.kind, literal.line, literal.start = path, ".fixed", 1, 0
            literal.content = open(full, encoding="utf-8", errors="replace").read()
            literal.end, literal.raw, literal.indent, literal.block = len(literal.content), True, 0, None
            literals.append(literal)
    for number, literal in enumerate(literals):
        literal.name = f"{literal.host}@{literal.line}.nra"
    return literals


def put_back(literal, new):
    """The host's text with the literal's new content, as the host writes
    it: re-indented in a Markdown page, as it is in a raw string."""
    if literal.kind == ".md":
        lines = [(" " * literal.indent + line) if line else line for line in new.split("\n")]
        if lines and lines[-1] == "":
            lines = lines[:-1]
        return lines
    return new


def put_literals_back(sources, literals, changed, migration):
    """The host files with their literals' rewrites. A literal written with
    escapes is not rewritten but listed, and so is a `.fixed` expectation:
    it is what the fix of its test writes, so its edits belong to the test
    and the expectation is blessed again from it."""
    by_host = collections.defaultdict(list)
    for literal in literals:
        new = changed.get(literal.name)
        if new is None:
            continue
        new = new.decode("utf-8")
        if literal.kind == ".fixed":
            migration.manual.append((f"{literal.host}:{literal.line}", "a .fixed expectation the rewrite changes: "
                                     "make the same edits in its test and bless the expectation again"))
        elif not literal.raw:
            migration.manual.append((f"{literal.host}:{literal.line}", "written with escapes, not rewritten"))
        else:
            by_host[literal.host].append(literal)
            migration.literals_written.append((literal, literal.content, new))
    hosts = {}
    for host, items in sorted(by_host.items()):
        original = sources.text(host).decode("utf-8")
        if items[0].kind == ".md":
            lines = original.split("\n")
            for literal in sorted(items, key=lambda l: -l.start):
                new = changed[literal.name].decode("utf-8")
                lines[literal.start:literal.end] = put_back(literal, new)
            text = "\n".join(lines)
        else:
            text = original
            for literal in sorted(items, key=lambda l: -l.start):
                text = text[:literal.start] + changed[literal.name].decode("utf-8") + text[literal.end:]
        hosts[host] = text.encode("utf-8")
    return hosts


def formatted(neura, sources, changed, jobs):
    """The rewritten files through `neura fmt`, for each file that was
    formatted before the rewrite: an inserted `(` can begin a statement,
    which the formatter indents as a continuation."""
    def one(item):
        file, text = item
        if not file.endswith(".nra"):
            return file, text
        before = subprocess.run([neura, "fmt", "--check", "--stdin", "--stdin-filepath", file],
                                input=sources.text(file), capture_output=True)
        if before.returncode != 0:
            return file, text
        after = subprocess.run([neura, "fmt", "--stdin", "--stdin-filepath", file], input=text, capture_output=True)
        return file, after.stdout if after.returncode == 0 and after.stdout else text
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        return dict(pool.map(one, sorted(changed.items())))


def program_arguments(program):
    """The emit-ir arguments of a program line: files joined by `+` compile
    together, and options such as `-I DIR` pass through."""
    arguments = []
    for word in shlex.split(program):
        arguments += [word] if word.startswith("-") or (arguments and arguments[-1] == "-I") else word.split("+")
    return arguments


def with_library(neura, root, scratch):
    """A neura that compiles against the library of the tree at `root`.
    The compiler takes the library beside its executable (`bin/../stdlib`),
    so when that is another tree's, `neura` and the `neurac` it starts are
    copied into a scratch `bin/` beside a link to `<root>/stdlib`."""
    library = os.path.join(root, "stdlib")
    own = os.path.join(os.path.dirname(os.path.dirname(neura)), "stdlib")
    if not os.path.isdir(os.path.join(library, "std")) or \
            (os.path.isdir(own) and os.path.realpath(own) == os.path.realpath(library)):
        return neura
    import shutil
    folder = os.path.join(scratch, "bin")
    os.makedirs(folder, exist_ok=True)
    for name in os.listdir(os.path.dirname(neura)):
        if re.fullmatch(r'neurac?(\.exe)?', name) or name == os.path.basename(neura):
            shutil.copy2(os.path.join(os.path.dirname(neura), name), os.path.join(folder, name))
    os.symlink(library, os.path.join(scratch, "stdlib"))
    return os.path.join(folder, os.path.basename(neura))


def run_graph(neura, program, cwd):
    # A program is compiled from its own directory, as a user compiles it,
    # so that a module beside it is found.
    arguments = [word if word.startswith("-") else os.path.join(cwd, word) for word in program_arguments(program)]
    first = next((word for word in arguments if not word.startswith("-")), None)
    directory = os.path.dirname(first) if first else cwd
    result = subprocess.run([neura, "emit-ir", "--nil-graph", *arguments], capture_output=True, text=True,
                            cwd=directory)
    if result.returncode != 0:
        return program, None, result.stderr
    return program, result.stdout, None


def read_decisions(path, sources):
    decisions = {}
    if not path:
        return decisions
    with open(path, encoding="utf-8") as handle:
        for number, line in enumerate(handle, 1):
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split()
            if len(parts) not in (4, 5) or parts[3] not in ("optional", "present"):
                raise SystemExit(f"nil-migrate: {path}:{number}: expected 'FILE PATH KIND[[]] optional|present [LINE]'")
            kind = parts[2]
            elem = kind.endswith("[]")
            decisions[(parts[0], stable_path(parts[1]), kind.rstrip("[]"), elem,
                       int(parts[4]) if len(parts) == 5 else None)] = parts[3]
    return decisions


def stable_path(path):
    """A declaration's path without the numbers that tell overloads apart
    (`String.content_equals$1269$1.other`), which change with the text."""
    return re.sub(r'(\$\d+)+', '', path or "")


DEFAULT_DECISIONS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "nil-migrate.decisions")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--neura", help="the neura executable, built before the change of meaning")
    parser.add_argument("--root", default=".", help="the tree to rewrite (default: the working directory)")
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--library", action="store_true", help="add a program that imports the whole library")
    parser.add_argument("--programs", help="a file listing programs, one per line ('a.nra+b.nra' compiles together; "
                        "'-I DIR' adds a source root)")
    parser.add_argument("--graph", action="append", default=[], help="a graph written by emit-ir --nil-graph")
    parser.add_argument("--decisions", help="author decisions: 'FILE PATH KIND[[]] optional|present [LINE]' per line")
    parser.add_argument("--only", action="append", default=[], help="rewrite and report only files under this path")
    parser.add_argument("--file", action="append", default=[],
                        help="single-file mode: analyze this program with the whole library and rewrite only it "
                             "(the same as giving it as a program, with --only for it and --library)")
    parser.add_argument("--corpus", choices=["library", "tests", "embedded"],
                        help="rewrite one part of the repository at --root: 'library' (stdlib/) and 'tests' (tests/, "
                             "examples/, templates/) from one analysis of the library and every program of the "
                             "tests; 'embedded' the programs held in tests' Python, C++ and CMake files and in the "
                             "Markdown pages, each analyzed with the library")
    parser.add_argument("--no-cuts", action="store_true", help="follow author rows as if decided optional")
    parser.add_argument("--old-valid-only", action="store_true",
                        help="apply only the edits the old typing accepts ('as C' around receivers, added types "
                             "without '?'), to check their spellings with the old compiler")
    parser.add_argument("--marks", help="write every marked declaration with what the rewrite did with it here")
    parser.add_argument("--keep-graphs", help="also write each program's graph into this directory, for --graph")
    parser.add_argument("--report", help="write the report here instead of standard output")
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--write", action="store_true", help="rewrite the files in place")
    action.add_argument("--patch", help="write a unified diff of the rewrite here")
    parser.add_argument("programs_", nargs="*", metavar="PROGRAM")
    args = parser.parse_args(argv)

    sources = Sources(args.root)
    for path in args.file:
        args.only.append(sources.relative(path))
        args.library = True
    literals = []
    corpus_programs_ = []
    literal_directory = None
    if args.corpus:
        files = tree_files(sources.root)
        args.library = True
        if args.corpus in CORPUS_PARTS:
            corpus_programs_ = corpus_programs(sources.root, files)
            args.only += CORPUS_PARTS[args.corpus]
        else:
            literals = embedded_literals(sources.root, files)
            literal_directory = tempfile.TemporaryDirectory(prefix="nil-migrate-literals-")
            for number, literal in enumerate(literals):
                folder = os.path.join(literal_directory.name, f"{number:05d}")
                os.makedirs(folder)
                path = os.path.join(folder, "literal.nra")
                with open(path, "w", encoding="utf-8") as handle:
                    handle.write(literal.content)
                sources.alias(path, literal.name)
                literal.block = path
                corpus_programs_.append(path)
                args.only.append(literal.name)
    if args.corpus and not args.decisions and os.path.exists(DEFAULT_DECISIONS):
        # The library's author decisions, for every part: a part's marks can
        # follow a flow out of a library declaration decided optional.
        args.decisions = DEFAULT_DECISIONS
    migration = Migration(sources, read_decisions(args.decisions, sources), cuts=not args.no_cuts, only=args.only)
    for path in args.graph:
        with open(path, encoding="utf-8") as handle:
            migration.add(parse_graph(path, handle.read()))
    programs = list(args.programs_) + list(args.file) + corpus_programs_
    if args.programs:
        with open(args.programs, encoding="utf-8") as handle:
            programs += [line.strip() for line in handle if line.strip() and not line.startswith("#")]
    # Programs whose graph the result cannot do without: a failure of one
    # stops the run before anything is written.
    required = set(args.file)
    with tempfile.TemporaryDirectory(prefix="nil-migrate-") as scratch:
        if args.library:
            library = library_program(sources.root, scratch)
            programs += library
            required.update(library)
            # Instances of generic bodies that write or test nil and that no
            # library module instantiates (the report lists any left).
            probe = os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir, "tests", "tools",
                                 "nil-migrate-probe.nra")
            if os.path.exists(probe):
                programs.append(os.path.normpath(probe))
                required.add(os.path.normpath(probe))
        if programs:
            if not args.neura:
                parser.error("--neura is needed to analyze programs")
            neura = with_library(os.path.abspath(args.neura), sources.root, scratch)
            literal_programs = {literal.block: literal for literal in literals}
            with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
                results = list(pool.map(lambda p: run_graph(neura, p, sources.root), sorted(set(programs))))
            if args.keep_graphs:
                os.makedirs(args.keep_graphs, exist_ok=True)
            stopped = [(program, error) for program, text, error in results if text is None and program in required]
            for program, error in stopped:
                sys.stderr.write(f"nil-migrate: {program} does not compile with the typing before the change "
                                 f"(a file already rewritten does not), so nothing is written:\n{error}")
            if stopped:
                return 2
            for number, (program, text, error) in enumerate(results):
                if args.keep_graphs and text is not None:
                    with open(os.path.join(args.keep_graphs, f"{number:05d}.graph"), "w", encoding="utf-8") as handle:
                        handle.write(text)
                if text is None:
                    if program in literal_programs:
                        # Most literals are fragments or rejected on purpose:
                        # only those that hold nil or Optional are listed.
                        literal = literal_programs[program]
                        if NIL_HINT.search(literal.content):
                            first = next((line.strip() for line in error.splitlines() if line.strip()), "")
                            migration.manual.append((f"{literal.host}:{literal.line}", "does not compile alone with "
                                                     "the typing before the change: " + first))
                        continue
                    name = sources.relative(program) if os.path.exists(program) else program
                    first = next((line.strip() for line in error.splitlines() if line.strip()), "")
                    migration.failed.append(f"{name}: {first}")
                    # A program of the part being rewritten that the old typing
                    # cannot analyze (a rejection test, say) is left to a hand
                    # when it holds nil or Optional.
                    main_file = program_arguments(program)[0]
                    text = sources.text(sources.relative(main_file))
                    if migration.kept_file(sources.relative(main_file)) and text is not None and \
                            NIL_HINT.search(text.decode("utf-8", "replace")):
                        migration.manual.append((sources.relative(main_file), "does not compile with the typing "
                                                 "before the change: " + first))
                else:
                    migration.add(parse_graph(program, text))
    migration.solve()
    edits, report = plan(migration)
    if args.old_valid_only:
        for file in list(edits.by_file):
            # The receivers' casts, and each added type without its `?`, so
            # the typing before the change checks their spellings.
            edits.by_file[file] = [e if e[4].startswith("receiver") else
                                   (e[0], e[1], e[2].replace(b"? ", b" ") if e[2].endswith(b"? ") else e[2][:-1],
                                    e[3], e[4])
                                   for e in edits.by_file[file]
                                   if e[4].startswith("receiver") or e[4] in ("type added", "result type added")]
    applied = edits.apply(sources)
    changed = {f: t for f, t in applied.items() if t != sources.text(f)}
    if args.neura and changed and not literals:
        changed = formatted(os.path.abspath(args.neura), sources, changed, args.jobs)
    if literals:
        changed = put_literals_back(sources, literals, changed, migration)
        if literal_directory is not None:
            literal_directory.cleanup()
    out = open(args.report, "w", encoding="utf-8") if args.report else sys.stdout
    try:
        write_report(out, migration, edits, report, changed)
    finally:
        if args.report:
            out.close()
    if args.marks:
        with open(args.marks, "w", encoding="utf-8") as handle:
            write_marks(handle, migration, report)
    if args.write:
        for file, text in sorted(changed.items()):
            with open(os.path.join(sources.root, file), "wb") as handle:
                handle.write(text)
    elif args.patch:
        with open(args.patch, "w", encoding="utf-8") as handle:
            for file, text in sorted(changed.items()):
                before = sources.text(file).decode("utf-8").splitlines(keepends=True)
                after = text.decode("utf-8").splitlines(keepends=True)
                handle.writelines(difflib.unified_diff(before, after, f"a/{file}", f"b/{file}"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
