#!/usr/bin/env python3
"""The one-shot rewrite of class equality: `==` and `===` swap meanings.

Before the change, `==` and `!=` on two class or interface references compare
identity, and `===` and `!==` call `equals`. After it, `==` and `!=` call
`equals` and `===` and `!==` compare identity (docs/lang/Types.md, Equality).
The text stays valid with the other meaning, so this rewrite runs once, on
the typing of a compiler built *before* the change, and swaps the operator
of every class site:

    `==` -> `===`   `!=` -> `!==`   `===` -> `==`   `!==` -> `!=`

A class site is one whose compared values are class or interface references:
two references, a reference and an optional of one, or two such optionals
(an optional operand is tested for absence first, before and after, so only
the comparison of two present values changes its spelling). `x === nil` on
an optional reference becomes `x == nil`, the same presence test.

Nothing else is rewritten. A comparison of values keeps its text: `==` on
numbers, strings, characters, Booleans and enums means the same before and
after, and `===` on a value or a type parameter becomes an error with a typed
fix (E0597) that `neura check --fix` applies after the change.

Usage:
  equality-swap.py --neura OLD [--root DIR] [--jobs N] [--paths PREFIX...]
                   [--report FILE] [--sites FILE] [--write]

OLD is `neura` built from the tree before the change (it must accept
`emit-ir --equality-sites`), run from inside the tree it types. The tool
compiles, with `emit-ir --equality-sites`, two programs that import every
public module of the library (one with the foreign interface, one without)
and every tracked `.nra` file under tests/, examples/ and templates/ as a
program (a test area's `support` directory is passed with -I, as its tests
are run). It merges what each program's lowering reports: every written
equality operator the lexer finds in each file read, and the operand types
of each one lowering reached. A site in a generic body is also seen in each
instance that specialization made, in any program; its instances must agree.

The tool STOPS, and lists the site with the reason, on:
  - an operator no program lowered: a file that does not compile with OLD (a
    UI test of an error, say), code after an error, a generic body nothing
    instantiates whose comparison depends on its type parameter, a law;
  - an operand type kind this tool does not know (a kind added after it was
    written is a stop, never a guess);
  - two programs, or two instances, that type one site differently;
  - `==` on a type parameter bounded by a class (identity before; `===` on a
    type parameter is an error after, so there is no spelling to write);
  - a unique owner compared with `==`, and `===` on an optional whose payload
    is a type parameter.

It LISTS, without rewriting, the places it cannot type: Neura held in C++,
Python and CMake strings of tests, the ```neura blocks of Markdown pages
(docs/, wiki/, prompts/ and every other page), `.fixed` and `.stderr` UI
expectations of the tests it rewrote (bless them again from the test), and
tracked `.nra` files no program read.

`--write` applies the swap; without it the run is a dry run. `--sites FILE`
writes the merged typing as JSON lines (scripts/check-equality-swap.py
compares two such files). The report is the same for the same tree and
binary: paths are relative to the root, lists are sorted. The exit status
is 0 when nothing stopped and 1 otherwise; a rewrite is still written with
--write when there are stops, so that the stops can be done by hand after.

Running it twice swaps the sites back: run it once per tree, on the tree
before the change. A branch written under the old meaning is migrated with
`--paths` on its own files, typed by OLD on a tree that holds the branch and
not the change.
"""

from __future__ import annotations

import argparse
import collections
import concurrent.futures
import fnmatch
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# emit-ir's site option; --as-0.3.0 makes it --equality-sites-0.3.0.
SITES_FLAG = "--equality-sites"
TIMEOUT = 900
SWAP = {"==": "===", "!=": "!==", "===": "==", "!==": "!="}
CLASS_KINDS = {"class", "interface", "owner"}
VALUE_KINDS = {"bool", "string", "char", "int", "float", "enum", "penum", "tuple", "list", "array", "record"}
KNOWN_KINDS = CLASS_KINDS | VALUE_KINDS | {"opt", "tparam", "owner", "ref", "function", "any", "callable", "void",
                                          "module", "nil"}
PROGRAM_PARTS = ("tests/", "examples/", "templates/")
EMBEDDED = {
    ".cmake": re.compile(r"(?<![^\s(#])\[(=*)\[\n?(.*?)\]\1\]", re.DOTALL),
    ".py": re.compile(r'''(?<![\w])r?(?:"""(.*?)"""|\'\'\'(.*?)\'\'\')''', re.DOTALL),
    ".cpp": re.compile(r'R"([^(\s]*)\((.*?)\)\1"', re.DOTALL),
    ".hpp": re.compile(r'R"([^(\s]*)\((.*?)\)\1"', re.DOTALL),
}
NEURA_HINT = re.compile(r"\b(let|const|func|import|class|module|enum)\b")
OPERATOR = re.compile(r"(?<![=!<>])(?:===|!==|==|!=)(?!=)")
FENCE = re.compile(r"^(\s*)```+\s*neura\b.*?$\n(.*?)^\1```", re.DOTALL | re.MULTILINE)


# ---------------------------------------------------------------------------
# Types as the compiler describes them (neura-ir/equality_sites.cpp)

def split_top(text: str) -> list[str]:
    parts, depth, start = [], 0, 0
    for i, c in enumerate(text):
        if c in "(<":
            depth += 1
        elif c in ")>":
            depth -= 1
        elif c == "," and depth == 0:
            parts.append(text[start:i])
            start = i + 1
    parts.append(text[start:])
    return [part for part in parts if part]


def kind(desc: str) -> str:
    """The kind of a type description: its first word."""
    return re.match(r"[a-z]*", desc).group(0) or "unknown"


def payload(desc: str) -> str:
    """The payload under every layer of `opt(...)`, or the type itself."""
    while desc.startswith("opt(") and desc.endswith(")"):
        desc = desc[4:-1]
    return desc


def unknown_part(desc: str) -> str | None:
    """A kind this tool does not know, anywhere in the description (names
    are quoted, so they are skipped)."""
    bare = re.sub(r"'[^']*'", "", desc)
    for word in re.findall(r"[a-z]+", bare):
        if word not in KNOWN_KINDS:
            return word
    return None


def compared(left: str, right: str) -> str:
    """What two present operands are: 'class', 'value', 'tparam', or another kind."""
    kinds = {kind(payload(part)) for part in (left, right) if part != "nil"}
    if kinds & CLASS_KINDS:
        return "class" if kinds <= CLASS_KINDS else "mixed:" + "/".join(sorted(kinds))
    if kinds <= VALUE_KINDS:
        return "value"
    if kinds == {"tparam"}:
        return "tparam"
    return "/".join(sorted(kinds))


def bound_is_class(desc: str) -> bool:
    bound = desc.partition("<:")[2]
    return bool(bound) and kind(bound) in CLASS_KINDS


def classify(path: str, written: str, left: str, right: str) -> tuple[str, str]:
    """(category, reason) of one site as one program lowered it.

    Categories: 'swap' (a class site), 'keep' (its text means the same after),
    'fix' (`===` on a value or a type parameter: E0597's typed fix after the
    change), 'stop'."""
    if path == "law":
        return "keep", "a law's equation"
    for part in (left, right):
        if part != "nil" and (bad := unknown_part(part)):
            return "stop", f"operand kind '{bad}' unknown to this tool ({part})"
    identity = written in ("===", "!==")
    if path == "nil":
        what = compared(left, "nil")
        if not identity:
            return "keep", "comparison with nil"
        if what == "class":
            return "swap", "presence test of an optional reference written with '" + written + "'"
        if what in ("value", "tparam"):
            return "fix", "presence test of an optional value written with '" + written + "'"
        return "stop", f"'{written} nil' on {left}"
    if path == "value":
        if kind(left) == "tparam" or kind(right) == "tparam":
            return "stop", f"'{written}' on a type parameter compared as a value ({left}, {right})"
        if compared(left, right) != "value":
            return "stop", f"value comparison of {left} with {right}"
        return "keep", "values"
    if path == "identity":
        if kind(left) == "tparam" or kind(right) == "tparam":
            return "stop", ("'" + written + "' on a type parameter bounded by a class: identity before, and '===' on "
                            "a type parameter is an error after")
        if compared(left, right) == "class":
            return "swap", "class references compared by identity"
        return "stop", f"identity comparison of {left} with {right}"
    if path == "equals":
        what = kind(left)
        if what in CLASS_KINDS:
            return "swap", "'equals' call on a class reference"
        if what in VALUE_KINDS:
            return "fix", "'" + written + "' on a value"
        if what == "tparam":
            return "fix", "'" + written + "' on a type parameter"
        return "stop", f"'{written}' on {left}"
    if path == "optional":
        what = compared(left, right)
        if what == "class":
            return "swap", "optional class references"
        if what == "value":
            return ("fix", "'" + written + "' on an optional value") if identity else ("keep", "optional values")
        if what == "tparam":
            if identity:
                return "stop", "'" + written + "' on an optional of a type parameter: no '.equals()' on an optional"
            if any(bound_is_class(payload(part)) for part in (left, right)):
                return "stop", "'" + written + "' on an optional of a type parameter bounded by a class"
            return "keep", "optional of a type parameter"
        return "stop", f"optional comparison of {left} with {right}"
    return "stop", f"unknown lowering path '{path}'"


def instance_category(operation: str, operand: str) -> str:
    what = kind(payload(operand))
    if unknown_part(operand):
        return "unknown:" + operand
    if what in CLASS_KINDS:
        return "class"
    if what in VALUE_KINDS:
        return "value"
    return what


# ---------------------------------------------------------------------------
# Programs

def library_programs(root: Path, directory: Path) -> list[Path]:
    """Programs that import every public module of the library: one with the
    foreign interface and one with the rest."""
    names = []
    base = root / "stdlib"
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
    for label, group in (("whole_library", sorted(set(names) - set(foreign))), ("foreign_library", sorted(foreign))):
        path = directory / (label + ".nra")
        path.write_text("".join(f"import {name} as _;\n" for name in group), encoding="utf-8")
        paths.append(path)
    return paths


def tracked(root: Path) -> list[str]:
    output = subprocess.run(["git", "ls-files", "-z"], cwd=root, capture_output=True, check=True).stdout
    return sorted(name.decode("utf-8") for name in output.split(b"\0") if name)


# Programs that the tests build with roots of their own (tests/backend/cli.cmake,
# tests/frontend.cmake, the project manifests of the multi-part examples).
PROGRAM_ROOTS = {
    "tests/backend/examples/": ["examples/guide", "examples/types"],
    "examples/testing/": ["examples/guide"],
    "examples/modules/multi-file/": ["examples/modules/multi-file"],
    "examples/apps/stock/": ["examples/apps/stock"],
    "examples/server/checked-parts/": ["examples/server/checked-parts"],
    "templates/fullstack/": ["templates/fullstack"],
}


def support_directory(root: Path, path: str) -> Path | None:
    parts = Path(path).parts
    if len(parts) < 4 or parts[:2] != ("tests", "stdlib"):
        return None
    directory = root / parts[0] / parts[1] / parts[2] / "support"
    return directory if directory.is_dir() else None


def run_program(neura: Path, root: Path, program: Path, library: bool) -> dict:
    """One program's report: its JSON lines, with file names made relative to the root."""
    support = None if library else support_directory(root, str(program.relative_to(root)))
    flags = ["emit-ir", "--equality-sites-library" if library else SITES_FLAG]
    if support is not None:
        flags += ["-I", str(support)]
    if not library:
        name = str(program.relative_to(root))
        if name.startswith("examples/server/checked-parts/ui/"):
            flags += ["--app-target=web"]
        for prefix, roots in PROGRAM_ROOTS.items():
            if name.startswith(prefix):
                for extra in roots:
                    flags += ["-I", str(root / extra)]
    cwd = program.parent
    try:
        done = subprocess.run([str(neura), *flags, program.name], cwd=cwd, capture_output=True, text=True,
                              errors="replace", timeout=TIMEOUT, env=dict(os.environ, NEURA_GPU="off"))
    except subprocess.TimeoutExpired:
        return {"program": str(program), "lines": [], "error": "timed out", "cwd": str(cwd)}
    lines = []
    for line in done.stdout.splitlines():
        if line.startswith("{"):
            try:
                lines.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    error = None
    if done.returncode != 0:
        error = next((line for line in done.stderr.splitlines() if line.strip()), f"exit {done.returncode}")
    return {"program": str(program), "lines": lines, "error": error, "cwd": str(cwd)}


def relative_file(root: Path, cwd: Path, name: str) -> str:
    """A span's file as a path relative to the root, or as written when it is not in the tree."""
    for candidate in (Path(name), cwd / name, root / "stdlib" / name):
        try:
            resolved = candidate.resolve()
        except OSError:
            continue
        if resolved.is_file() and resolved.is_relative_to(root):
            return str(resolved.relative_to(root))
    return name


# ---------------------------------------------------------------------------
# Merging

class Typing:
    def __init__(self, root: Path):
        self.root = root
        # (file, offset) -> {"length", "line", "column"}
        self.tokens: dict[tuple[str, int], dict] = {}
        self.files: set[str] = set()
        self.unlexed: set[str] = set()
        # (file, offset) -> site record and the set of (category, reason) seen
        self.sites: dict[tuple[str, int], dict] = {}
        # expression (file, offset, length) -> set of instance categories
        self.instances: dict[tuple[str, int, int], set[str]] = collections.defaultdict(set)
        self.failed: dict[str, str] = {}

    def take(self, report: dict) -> None:
        cwd = Path(report["cwd"])
        name = lambda file: relative_file(self.root, cwd, file)
        program = str(Path(report["program"]).resolve().relative_to(self.root)) \
            if Path(report["program"]).resolve().is_relative_to(self.root) else report["program"]
        if report["error"]:
            self.failed[program] = report["error"]
        for line in report["lines"]:
            what = line.get("kind")
            if what == "file":
                self.files.add(name(line["file"]))
            elif what == "unlexed":
                self.unlexed.add(name(line["file"]))
            elif what == "token":
                op = line["op"]
                self.tokens[(name(op["file"]), op["offset"])] = {"length": op["length"], "line": op["line"],
                                                                "column": op["column"]}
            elif what == "site":
                op, expr = line["op"], line["expr"]
                key = (name(op["file"]), op["offset"])
                site = self.sites.setdefault(key, {"length": op["length"], "line": op["line"], "column": op["column"],
                                                   "expr": (name(expr["file"]), expr["offset"], expr["length"]),
                                                   "generic": line["generic"], "typings": set(), "programs": set()})
                site["typings"].add((line["path"], line["left"], line["right"]))
                site["generic"] = site["generic"] or line["generic"]
                site["programs"].add(program)
            elif what == "instance":
                expr = line["expr"]
                self.instances[(name(expr["file"]), expr["offset"], expr["length"])].add(
                    instance_category(line["operation"], line["operand"]))


def written_at(root: Path, file: str, offset: int, length: int, cache: dict) -> str:
    if file not in cache:
        try:
            cache[file] = (root / file).read_bytes()
        except OSError:
            cache[file] = b""
    return cache[file][offset:offset + length].decode("utf-8", errors="replace")


def decide(typing: Typing, root: Path) -> tuple[list, list, list, collections.Counter]:
    """(edits, stops, kept sites, counts). An edit is (file, offset, old, new, reason)."""
    cache: dict = {}
    edits, stops, kept = [], [], []
    counts: collections.Counter = collections.Counter()
    for (file, offset), site in sorted(typing.sites.items()):
        written = written_at(root, file, offset, site["length"], cache)
        where = f"{file}:{site['line']}:{site['column']}"
        generated = written not in SWAP
        if generated:
            # A comparison the compiler writes (a derived codec, say), whose
            # span is the declaration that asks for it: no text to rewrite,
            # but a class comparison there changes meaning with the change.
            verdicts = {classify(path, "==", left, right) for path, left, right in site["typings"]}
            if any(category != "keep" for category, _ in verdicts):
                stops.append((where, "a comparison the compiler generates at '" + written + "': " +
                              "; ".join(sorted(f"{c} ({r})" for c, r in verdicts))))
                counts["stop"] += 1
            else:
                kept.append((where, "keep", "generated", "a comparison the compiler generates"))
                counts["keep generated"] += 1
            continue
        verdicts = {classify(path, written, left, right) for path, left, right in site["typings"]}
        categories = {category for category, _ in verdicts}
        if len(categories) > 1:
            stops.append((where, "programs type this site differently: " +
                          "; ".join(sorted(f"{c} ({r})" for c, r in verdicts))))
            counts["stop"] += 1
            continue
        category, reason = sorted(verdicts)[0]
        if category != "stop" and site["generic"]:
            seen = typing.instances.get(site["expr"], set())
            tparam = any("tparam" in left + right for _, left, right in site["typings"])
            if tparam and category in ("swap", "keep") and seen:
                expected = {"swap": "class", "keep": "value"}[category]
                if seen - {expected}:
                    stops.append((where, f"its instances compare {', '.join(sorted(seen))}; the template is "
                                         f"typed as {reason}"))
                    counts["stop"] += 1
                    continue
            elif tparam and category in ("swap", "keep") and not seen:
                stops.append((where, f"a generic body no program instantiates ({reason})"))
                counts["stop"] += 1
                continue
        counts[category] += 1
        counts[f"{category} {written}"] += 1
        if category == "stop":
            stops.append((where, reason))
        elif category == "swap":
            edits.append((file, offset, written, SWAP[written], reason))
        else:
            kept.append((where, category, written, reason))
    # Operators the lexer found that no program lowered.
    for (file, offset), token in sorted(typing.tokens.items()):
        if (file, offset) in typing.sites:
            continue
        where = f"{file}:{token['line']}:{token['column']}"
        around = written_at(root, file, max(offset - 1, 0), token["length"] + 2, cache)
        if around in ("{==}", "{===}"):
            # The reflexivity step of a proof (docs/lang/Laws.md), not an operator.
            kept.append((where, "keep", around[1:-1], "a proof step"))
            counts["keep proof step"] += 1
            continue
        stops.append((where, "no program lowered this operator (its file stops at an error before it, it is in a "
                             "generic body no program instantiates, or in a law)"))
        counts["stop"] += 1
        counts["stop:unlowered"] += 1
    return edits, stops, kept, counts


# ---------------------------------------------------------------------------
# Places the tool cannot type: listed

def scan_operators(text: str) -> list[int]:
    """Offsets of equality operators in Neura text outside comments and simple string literals."""
    found = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith("//", i):
            i = text.find("\n", i)
            i = n if i < 0 else i
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            i = n if end < 0 else end + 2
        elif text[i] == '"':
            j = i + 1
            while j < n and text[j] != '"' and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            i = j + 1
        else:
            m = OPERATOR.match(text, i)
            if m and (i == 0 or text[i - 1] not in "=!<>"):
                found.append(i)
                i = m.end()
            else:
                i += 1
    return found


def line_of(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


HISTORY = ("CHANGELOG.md", "docs/design/*030.md", "docs/design/*031.md")


class Literal:
    """Neura held in another file: a ```neura block, a test's string, a `.fixed` expectation."""

    def __init__(self, host: str, start: int, text: str, what: str, raw: bool):
        self.host, self.start, self.text, self.what, self.raw = host, start, text, what, raw


def literals(root: Path, files: list[str]) -> tuple[list[Literal], list[tuple[str, str]]]:
    """The literals that hold an equality operator, and the places listed without typing."""
    found, listed = [], []
    for path in files:
        full = root / path
        suffix = full.suffix
        if path.endswith(".nra"):
            continue
        history = any(fnmatch.fnmatch(path, pattern) for pattern in HISTORY)
        wiki = path.startswith("wiki/")
        if suffix not in (".md", ".fixed") and suffix not in EMBEDDED:
            continue
        text = full.read_text(encoding="utf-8", errors="replace")
        if suffix == ".fixed":
            parts = [(0, text, "a .fixed expectation", True)]
        elif suffix == ".md":
            parts = [(block.start(2), block.group(2), "a ```neura block", True) for block in FENCE.finditer(text)]
        else:
            parts = []
            for literal in EMBEDDED[suffix].finditer(text):
                group = 2 if suffix in (".cmake", ".cpp", ".hpp") else (1 if literal.group(1) is not None else 2)
                body = literal.group(group) or ""
                if not NEURA_HINT.search(body):
                    continue
                raw = suffix != ".py" or text[literal.start()] == "r" or "\\" not in body
                parts.append((literal.start(group), body, "Neura held in a " + suffix + " string", raw))
        for start, body, what, raw in parts:
            operators = scan_operators(body)
            if not operators:
                continue
            if history or wiki:
                reason = "history, kept as written" if history else "generated from docs/: regenerate it"
                for offset in operators:
                    listed.append((f"{path}:{line_of(text, start + offset)}", reason))
                continue
            if not raw:
                for offset in operators:
                    listed.append((f"{path}:{line_of(text, start + offset)}", what + " with escapes: not typed"))
                continue
            found.append(Literal(path, len(text[:start].encode("utf-8")), body, what, raw))
    return found, listed


def run_literal(neura: Path, root: Path, literal: Literal, scratch: Path, index: int) -> tuple[Literal, dict]:
    directory = scratch / f"literal-{index}"
    directory.mkdir()
    program = directory / "literal.nra"
    program.write_text(literal.text, encoding="utf-8")
    host_directory = (root / literal.host).parent
    flags = ["emit-ir", SITES_FLAG, "-I", str(host_directory)]
    try:
        done = subprocess.run([str(neura), *flags, program.name], cwd=directory, capture_output=True, text=True,
                              errors="replace", timeout=TIMEOUT, env=dict(os.environ, NEURA_GPU="off"))
        output = done.stdout
        error = None if done.returncode == 0 else next(
            (line for line in done.stderr.splitlines() if line.strip()), f"exit {done.returncode}")
    except subprocess.TimeoutExpired:
        output, error = "", "timed out"
    lines = []
    for line in output.splitlines():
        if line.startswith("{"):
            try:
                lines.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    return literal, {"program": str(program), "lines": lines, "error": error, "cwd": str(directory)}


def take_literal(typing: Typing, root: Path, literal: Literal, report: dict) -> None:
    """A literal's report, with its places moved into its host file."""
    program = report["program"]
    host_text = (root / literal.host).read_bytes()

    def moved(span: dict) -> dict | None:
        if Path(span["file"]).name != "literal.nra" or not span["file"].startswith(str(Path(program).parent)):
            return None
        offset = literal.start + span["offset"]
        line = host_text.count(b"\n", 0, offset) + 1
        column = offset - (host_text.rfind(b"\n", 0, offset) + 1) + 1
        return {"file": str(root / literal.host), "offset": offset, "length": span["length"], "line": line,
                "column": column}

    lines = []
    for line in report["lines"]:
        what = line.get("kind")
        if what == "token":
            op = moved(line["op"])
            if op:
                lines.append({"kind": "token", "op": op})
        elif what == "site":
            op, expr = moved(line["op"]), moved(line["expr"])
            if op and expr:
                lines.append(dict(line, op=op, expr=expr))
        elif what == "instance":
            expr = moved(line["expr"])
            if expr:
                lines.append(dict(line, expr=expr))
        elif what == "file" and Path(line["file"]).name == "literal.nra":
            lines.append({"kind": "file", "file": str(root / literal.host)})
    typing.take({"program": f"{literal.host}@{literal.start}", "lines": lines, "error": report["error"],
                 "cwd": str(root)})


def unreachable(root: Path, files: list[str], typing: Typing, edited: set[str]) -> list[tuple[str, str]]:
    """Tracked `.nra` files no program read, and the expectations of rewritten tests."""
    listed = []
    for path in files:
        full = root / path
        if path.endswith(".nra"):
            if path in typing.files or path in typing.unlexed:
                continue
            text = full.read_text(encoding="utf-8", errors="replace")
            for offset in scan_operators(text):
                listed.append((f"{path}:{line_of(text, offset)}", "a .nra file no program read"))
        elif full.suffix in (".fixed", ".stderr") and str(full.with_suffix(".nra").relative_to(root)) in edited:
            listed.append((path, "the expectation of a rewritten test: bless it again from the test"))
    return listed


# ---------------------------------------------------------------------------

def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--neura", required=True, type=Path, help="neura built from the tree before the change")
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    parser.add_argument("--paths", nargs="*", default=[], help="rewrite and compile only files under these prefixes")
    parser.add_argument("--report", type=Path)
    parser.add_argument("--sites", type=Path, help="write the merged typing as JSON lines")
    parser.add_argument("--write", action="store_true", help="apply the swap (otherwise a dry run)")
    parser.add_argument("--as-0.3.0", dest="as_030", action="store_true",
                        help="type files without the marker line with the equality of 0.3.0, as "
                             "'check --swap-equality' does (emit-ir --equality-sites-0.3.0), to compare that "
                             "typing with the compiler built before the change")
    options = parser.parse_args()
    if options.as_030:
        global SITES_FLAG
        SITES_FLAG = "--equality-sites-0.3.0"
    root = options.root.resolve()
    neura = options.neura.resolve()
    # neura reads the library next to its own build directory, so a binary
    # from another checkout would type this one's programs against its library.
    library = next((candidate for candidate in (neura.parent.parent / "share/neura/stdlib", neura.parent.parent / "stdlib")
                    if (candidate / "std").is_dir()), None)
    if library is None or library.resolve() != (root / "stdlib").resolve():
        print(f"equality-swap: {neura} reads the library at {library}, not {root / 'stdlib'}; "
              "use a build directory inside the root", file=sys.stderr)
        return 2
    files = tracked(root)
    within = lambda path: not options.paths or path.startswith(tuple(options.paths))
    programs = [root / path for path in files if path.endswith(".nra") and path.startswith(PROGRAM_PARTS)
                and within(path)]
    typing = Typing(root)
    with tempfile.TemporaryDirectory(prefix="equality-swap-") as scratch:
        jobs = [(program, False) for program in programs]
        if any(within(path) for path in files if path.startswith("stdlib/")) or not options.paths:
            jobs = [(program, True) for program in library_programs(root, Path(scratch))] + jobs
        held, listed = literals(root, [path for path in files if within(path)])
        with concurrent.futures.ThreadPoolExecutor(max_workers=options.jobs) as pool:
            futures = [pool.submit(run_program, neura, root, program, library) for program, library in jobs]
            for done, future in enumerate(concurrent.futures.as_completed(futures), 1):
                typing.take(future.result())
                if done % 200 == 0:
                    print(f"{done}/{len(futures)} programs", file=sys.stderr)
            futures = [pool.submit(run_literal, neura, root, literal, Path(scratch), index)
                       for index, literal in enumerate(held)]
            for future in concurrent.futures.as_completed(futures):
                literal, report = future.result()
                take_literal(typing, root, literal, report)
    # Only files under --paths are rewritten or listed.
    # Only files of the tree under --paths are rewritten or listed; a file
    # outside the root keeps the absolute name relative_file gave it.
    inside = lambda file: not Path(file).is_absolute() and within(file)
    typing.sites = {key: value for key, value in typing.sites.items() if inside(key[0])}
    typing.tokens = {key: value for key, value in typing.tokens.items() if inside(key[0])}
    edits, stops, kept, counts = decide(typing, root)
    edited = {file for file, *_ in edits}
    listed += unreachable(root, [path for path in files if within(path)], typing, edited)

    if options.sites:
        with options.sites.open("w", encoding="utf-8") as out:
            for (file, offset), site in sorted(typing.sites.items()):
                out.write(json.dumps({"file": file, "offset": offset, "length": site["length"], "line": site["line"],
                                      "typings": sorted(site["typings"]), "generic": site["generic"],
                                      "instances": sorted(typing.instances.get(site["expr"], set()))}) + "\n")
            for (file, offset), token in sorted(typing.tokens.items()):
                out.write(json.dumps({"token": file, "offset": offset, "length": token["length"],
                                      "line": token["line"]}) + "\n")

    if options.write:
        by_file = collections.defaultdict(list)
        for file, offset, old, new, _ in edits:
            by_file[file].append((offset, old, new))
        for file, items in by_file.items():
            data = bytearray((root / file).read_bytes())
            for offset, old, new in sorted(items, reverse=True):
                assert data[offset:offset + len(old)].decode() == old, (file, offset, old)
                data[offset:offset + len(old)] = new.encode()
            (root / file).write_bytes(bytes(data))

    out = options.report.open("w", encoding="utf-8") if options.report else sys.stdout
    w = out.write
    w(f"equality-swap: {len(programs) + 2} programs and {len(held)} held in other files, "
      f"{len(typing.failed)} stopped at an error\n")
    w("counts: " + ", ".join(f"{k}={v}" for k, v in sorted(counts.items())) + "\n")
    w(f"edits: {len(edits)} in {len(edited)} files; stops: {len(stops)}; listed (not typed): {len(listed)}\n\n")
    w("swapped (old -> new, reason):\n")
    for file, offset, old, new, reason in sorted(edits):
        w(f"  {file}@{offset} {old} -> {new}  {reason}\n")
    w("\nstops (need a hand):\n")
    for where, reason in sorted(stops):
        w(f"  {where}: {reason}\n")
    w("\nlisted, not typed (need a hand when they compare classes):\n")
    for where, reason in sorted(listed):
        w(f"  {where}: {reason}\n")
    w("\nkept or left to E0597's fix:\n")
    fixes = collections.Counter((category, written, reason) for _, category, written, reason in kept)
    for (category, written, reason), n in sorted(fixes.items()):
        w(f"  {n:6} {category} {written} {reason}\n")
    w("\nfix sites (E0597 after the change):\n")
    for where, category, written, reason in sorted(kept):
        if category == "fix":
            w(f"  {where} {written} {reason}\n")
    w("\nprograms that stopped at an error:\n")
    for program, error in sorted(typing.failed.items()):
        w(f"  {program}: {error}\n")
    if out is not sys.stdout:
        out.close()
    return 1 if stops else 0


if __name__ == "__main__":
    sys.exit(main())
