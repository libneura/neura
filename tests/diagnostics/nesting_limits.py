#!/usr/bin/env python3
"""The language's nesting limits (docs/lang/CoreLanguage.md, "Limits").

Generates each program here, so no large input is checked in, and checks:

  * for each shape with a documented guarantee (CoreLanguage.md,
    "Guaranteed nesting"), that `neura check` accepts it at that depth and
    that the exact boundary is not below it;
  * for each limit and shape with an exact boundary, that `neura check`
    accepts the largest program and rejects the next one with the limit's
    code, at the expected line and column, with a message naming the limit;
  * that every shape at ten times its boundary ends with the code and an
    ordinary exit status, never a crash: with `neura check`, and with
    --tools also `neura build`, `neura fmt --check`, `neura test` and the
    language server. `neura fmt` does not lower, so past lowering's limit
    it only has to end normally;
  * that NeuraIR one level deeper than a .nir file holds is refused by the
    writer (E0811) and the deepest that it holds reads back;
  * with --tools, that decompile, disassemble, inspect-image and run finish
    with a 1 MiB stack on images built at the guaranteed depths.

Usage: nesting_limits.py <neura> [--tools] [--only NAME...]
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

# The standard library of this checkout, for the language server.
STDLIB = Path(__file__).resolve().parents[2] / "stdlib"
HEAD = "import Std.Io.Console as console;\nimport Std.Program as program;\n"
ENTRY = (
    "let Main = module:program.Entry (\n"
    "    export override let main = func(args: string[]) -> program.ExitCode {\n"
    "        {body}\n"
    "        return program.ExitCode.Ok;\n"
    "    };\n"
    ");\n"
)
TEST = "let Tests = module (\n    export let test_deep = func() {\n        {body}\n    };\n);\n"


def entry(body: str, before: str = "") -> str:
    return HEAD + before + ENTRY.replace("{body}", body)


# Each shape: (name, code, source for depth n, accepted maximum, (line, column) of the error at maximum + 1 or
# None when the column is checked by `where` instead). A maximum of None means the shape has no exact boundary
# here and is only checked far past the limit, at `far`.
def parens(n):
    return "let v = " + "(" * n + "1" + ")" * n + ";\n"


def flat(n):
    return "let v = 1" + " + 1" * n + ";\n"


def lambdas(n):
    return entry("let v = " + "(func() -> int => " * n + "1" + ")()" * n + "; console.print_line(v.to_string());")


def calls(n):
    return entry("let v = " + "f(0, " * n + "0" + ")" * n + "; console.print_line(v.to_string());",
                 "const f = func(a: int, b: int) -> int => a + b + 1;\n")


def blocks(n):
    return entry("let v: int = 0; " + "if (true) { " * n + "v = 1; " + "} " * n + "console.print_line(v.to_string());")


def members(n):
    return entry("let s = \"a\"; let v = s" + ".to_string()" * n + "; console.print_line(v);")


def not_chain(n):
    return entry("let v = " + "!" * n + "true; console.print_line(v.to_string());")


def tuple_type(n):
    return "const f = func(x: " + "(" * n + "int" + ",)" * n + ") -> int => 0;\n"


def pattern(n):
    return entry("let x = Ints.Nil; let r = match (x) { " + "Ints.Cons(_, " * n + "Ints.Nil" + ")" * n +
                 " => 1, _ => 0, }; console.print_line(r.to_string());", "const Ints = enum (Nil, Cons(int, Ints));\n")


def literal_pattern(n):
    # Nested payloads whose innermost pattern is a literal: the match is general, and its coverage recurses.
    return entry("let x = Ints.Nil; let r = match (x) { " + "Ints.Cons(_, " * n + "Ints.Cons(7, Ints.Nil)" + ")" * n +
                 " => 1, _ => 0, }; console.print_line(r.to_string());", "const Ints = enum (Nil, Cons(int, Ints));\n")


def type_pattern(n):
    return entry("let x = Ints.Nil; let r = match (x) { " + "Ints.Cons(_: int, " * n + "_: Ints" + ")" * n +
                 " => 1, _ => 0, }; console.print_line(r.to_string());", "const Ints = enum (Nil, Cons(int, Ints));\n")


def record_pattern(n):
    return entry("let x = new Link(0, nil); let r = match (x) { " + "Link(_, " * n + "nil" + ")" * n +
                 " => 1, _ => 0, }; console.print_line(r.to_string());", "const Link = record (value: int, next: Link?);\n")


def group_pattern(n):
    # A whole pattern in n parentheses: each group is a level, and telling a group from a tuple pattern does not
    # rescan to the closing parenthesis once per level.
    return entry("let x = Ints.Nil; let r = match (x) { " + "(" * n + "Ints.Nil" + ")" * n +
                 " => 1, _ => 0, }; console.print_line(r.to_string());", "const Ints = enum (Nil, Cons(int, Ints));\n")


def group_payload_pattern(n):
    return entry("let x = Ints.Nil; let r = match (x) { Ints.Cons(_, " + "(" * n + "Ints.Nil" + ")" * n +
                 ") => 1, _ => 0, }; console.print_line(r.to_string());", "const Ints = enum (Nil, Cons(int, Ints));\n")


def header_default(n):
    # A class header's default in n parentheses: the header-or-body decision
    # scans the group once, and the default is then parsed as any expression.
    return "let C = class (x: int = " + "(" * n + "1" + ")" * n + ");\n"


def header_classes(n):
    # Classes with a header, each declared in the body of the one before.
    return "".join(f"let C{i} = class (x{i}: int) (\n" for i in range(n)) + "    export let y = 1;\n" + ");\n" * n


def modules(n):
    return HEAD + "".join(f"let M{i} = module (\n" for i in range(n)) + "    export let x = 1;\n" + ");\n" * n


def interpolation(n):
    return entry("let a: int = 1; let s = $\"{" + "(" * n + "a" + ")" * n + "}\"; console.print_line(s);")


def alias_chain(n):
    return HEAD + "".join(f"let A{i} = A{i + 1};\n" for i in range(n)) + f"let A{n} = int;\n"


def constant_chain(n):
    return HEAD + "".join(f"let c{i}: int = c{i + 1} + 1;\n" for i in range(n)) + f"let c{n}: int = 0;\n"


def enum_chain(n):
    return HEAD + "".join(f"const E{i} = enum (Stop{i}, X{i}(E{i + 1}, int));\n" for i in range(n)) + \
        f"const E{n} = enum (Stop{n});\n"


def enum_cycle(n):
    return HEAD + "".join(f"const E{i} = enum (Stop{i}, X{i}(E{(i + 1) % n}, int));\n" for i in range(n))


def deep_types(n):
    # Each enum's payload names the next enum 2,000 tuples deep, before that enum is declared: lowering resolves it
    # there, so the n payload types nest inside one another.
    k = 2000
    return HEAD + "".join(f"const E{i} = enum (Stop, X(" + "(" * k + f"E{i + 1}" + ", int)" * k + "));\n" for i in range(n)) + \
        f"const E{n} = enum (Stop);\n"


def wide_match(n):
    return HEAD + "const E = enum (" + ", ".join(f"V{i}" for i in range(n)) + ");\n" + \
        "const pick = func(v: E) -> int => match (v) { " + "".join(f"E.V{i} => {i}, " for i in range(n)) + "};\n"


def comparison_chain(n):
    # Retired (E0292): the parser still reads it, to report it.
    return "let a: int = 1;\nlet v = a < a" + " and a" * n + ";\n"


def or_chain(n):
    # The written-out form of a long comparison chain: each '||' is a level.
    return "let x: int = 1;\nlet v = x == 0" + "".join(f" || x == {i}" for i in range(1, n + 1)) + ";\n"


def optional_chain(n):
    return entry("let n: Node? = new Node(); let v = n" + "?.next" * n + "; console.print_line(\"ok\");",
                 "let Node = class ( export let next: Node? = nil; );\n")


def for_loops(n):
    return entry("let v: int = 0; " + "".join(f"for (let i{i}: int = 0; i{i} < 1; i{i}++) {{ " for i in range(n)) +
                 "v = 1; " + "} " * n + "console.print_line(v.to_string());")


def for_each_loops(n):
    return entry("let v: int = 0; let xs: List<int> = new; xs.append(1); " +
                 "".join(f"for (let x{i} in xs) {{ " for i in range(n)) + "v = 1; " + "} " * n +
                 "console.print_line(v.to_string());")


def matches(n):
    return entry("let b = Ints.Nil; let v = " + "match (b) { Ints.Nil => " * n + "1" + ", _ => 0, }" * n +
                 "; console.print_line(v.to_string());", "const Ints = enum (Nil, Cons(int, Ints));\n")


def while_loops(n):
    return entry("let v: int = 0; " + "while (v < 0) { " * n + "v = 1; " + "} " * n + "console.print_line(v.to_string());")


def coalesce_chain(n):
    # The last fallback is a Node: a fallback has the type of the left operand's value (E0495).
    return entry("let n: Node? = new Node(); let m: Node = new Node(); let v = n" + " ?? n" * (n - 1) + " ?? m;"
                 " console.print_line(\"ok\");", "let Node = class ( export let next: Node? = nil; );\n")


def cast_chain(n):
    return entry("let a: int = 1; let v = a" + " as int" * n + "; console.print_line(v.to_string());")


def optional_type(n):
    # n optional layers: `int??` is one token of two layers, and each layer is a level.
    return "import Std.Core.Optional as opt;\nconst f = func(x: int" + "?" * n + ") -> int => 0;\n"


def optional_cast_type(n):
    # The type of `as`, where a '?' is the type's when no expression follows it.
    return "import Std.Core.Optional as opt;\nconst f = func(x: int) => x as int" + "?" * n + ";\n"


def deferred_blocks(n):
    return entry("let v: int = 0; " + "{ defer f(); " * n + "v = 1; " + "} " * n + "console.print_line(v.to_string());",
                 "const f = func() -> void { };\n")


def constant_calls(n):
    # Constants used before their declarations (E0306) are still resolved inside one another first, so lowering
    # nests their initializers, 1,000 calls deep each, until its limit.
    calls = 1000
    return HEAD + "const f = func(a: int, b: int) -> int => a + b;\n" + "".join(
        f"let c{i}: int = " + "f(0, " * calls + f"c{i + 1}" + ")" * calls + ";\n" for i in range(n)) + f"let c{n}: int = 0;\n"


def deep_tests(n):
    return HEAD + TEST.replace("{body}", "let v = " + "(" * n + "1" + ")" * n + "; console.print_line(v.to_string());")


SHAPES = {
    # name: (generator, code, accepted maximum or None, a depth far past the limit)
    "parens": (parens, "E0809", None, 40960),
    "flat-chain": (flat, "E0809", None, 40960),
    "lambdas": (lambdas, "E0809", None, 40960),
    "calls": (calls, "E0809", None, 40960),
    "blocks": (blocks, "E0809", None, 40960),
    "members": (members, "E0809", None, 40960),
    "not": (not_chain, "E0809", None, 40960),
    "tuple-type": (tuple_type, "E0809", None, 40960),
    "pattern": (pattern, "E0809", None, 40960),
    "literal-pattern": (literal_pattern, "E0809", None, 40960),
    "type-pattern": (type_pattern, "E0809", None, 40960),
    "record-pattern": (record_pattern, "E0809", None, 40960),
    "group-pattern": (group_pattern, "E0809", None, 5000),
    "group-pattern-far": (group_pattern, "E0809", None, 200000),
    "group-payload-pattern": (group_payload_pattern, "E0809", None, 5000),
    "group-payload-pattern-far": (group_payload_pattern, "E0809", None, 200000),
    "modules": (modules, "E0809", None, 40960),
    "header-default": (header_default, "E0809", None, 40960),
    "header-classes": (header_classes, "E0809", None, 40960),
    "interpolation": (interpolation, "E0809", None, 40960),
    "test-module": (deep_tests, "E0809", None, 40960),
    "deep-types": (deep_types, "E0810", None, 40),
    "wide-match": (wide_match, "E0810", None, 90000),
    "comparison-chain": (comparison_chain, "E0810", None, 200000),
    "or-chain": (or_chain, "E0809", None, 6140),
    "or-chain-far": (or_chain, "E0809", None, 200000),
    "optional-chain": (optional_chain, "E0809", None, 40960),
    "for-loops": (for_loops, "E0809", None, 40960),
    "for-each-loops": (for_each_loops, "E0809", None, 40960),
    "matches": (matches, "E0809", None, 40960),
    "while-loops": (while_loops, "E0809", None, 40960),
    "coalesce-chain": (coalesce_chain, "E0809", None, 40960),
    "cast-chain": (cast_chain, "E0809", None, 40960),
    "optional-type": (optional_type, "E0809", None, 40960),
    "optional-cast-type": (optional_cast_type, "E0809", None, 40960),
    "deferred-blocks": (deferred_blocks, "E0809", None, 40960),
    "constant-calls": (constant_calls, "E0810", None, 90),
    "alias-chain": (alias_chain, "E0810", None, 31000),
    "constant-chain": (constant_chain, "E0810", None, 31000),
    "enum-chain": (enum_chain, "E0810", None, 31000),
    "enum-cycle": (enum_cycle, "E0810", None, 31000),
}

# The exact boundaries: the largest accepted program, and the line and column of the error in the smallest
# rejected one. A file-level `let` starts three levels deep (its statement, its declaration and its initializer),
# so `let v = ((...1...));` holds 4,093 parentheses; the body of Main's `main` starts deeper.
BOUNDARIES = {
    "parens": (4093, (1, 4103)),
    "flat-chain": (4092, (1, 16379)),
    "lambdas": (1363, (5, 28657)),
    "calls": (4090, (6, 20468)),
    "blocks": (3070, "E0810", (5, 36869)),
    "members": (2045, (5, 24571)),
    "not": (4090, (5, 4107)),
    "tuple-type": (4093, (1, 4113)),
    "pattern": (4090, (6, 53227)),
    "modules": (4093, (4097, 20)),
    "interpolation": (4089, (5, 4126)),
    "test-module": (4090, (5, 4108)),
    "deep-types": (3, (6, 162)),
    "wide-match": (6141, (4, 102207)),
    "optional-chain": (3069, "E0810", (6, 44)),
    "for-loops": (3069, "E0810", (5, 140974)),
    "for-each-loops": (3070, "E0810", (5, 72634)),
    "matches": (2047, "E0810", (6, 49170)),
    "while-loops": (4090, (5, 65474)),
    "coalesce-chain": (3070, "E0810", (6, 15420)),
    "cast-chain": (4090, (5, 28665)),
    "deferred-blocks": (4090, (6, 53204)),
    "alias-chain": (3071, (3074, 13)),
    "enum-chain": (3071, (3074, 37)),
    "enum-cycle": (3071, (3074, 37)),
}

# The depth each shape is guaranteed to reach, from the table in docs/lang/CoreLanguage.md ("Guaranteed
# nesting"): each shape's boundary rounded down. The test accepts a program at each of these depths and requires
# the boundary above to be no smaller, so a change that lowers a boundary below its documented guarantee fails here
# even if BOUNDARIES is updated with it. A guarantee changes only with that table.
GUARANTEED = {
    "parens": 4000, "flat-chain": 4000, "calls": 4000, "not": 4000, "tuple-type": 4000, "pattern": 4000,
    "modules": 4000, "interpolation": 4000, "test-module": 4000, "while-loops": 4000, "cast-chain": 4000,
    "deferred-blocks": 4000,
    "blocks": 3000, "for-loops": 3000, "for-each-loops": 3000, "optional-chain": 3000, "coalesce-chain": 3000,
    "alias-chain": 3000, "enum-chain": 3000, "enum-cycle": 3000,
    "members": 2000, "matches": 2000,
    "lambdas": 1000,
    "wide-match": 6000,
}
# Shapes with a boundary but no guarantee of their own: each combines constructs whose levels add up.
COMPOSED = {"deep-types"}
# Every construct nests at least this deep (the table's floor).
FLOOR = 1000

LIMIT_TEXT = {"E0809": "4,096 levels", "E0810": "6,144 levels", "E0811": "1,024 levels"}

# NeuraIR written to a .nir file (E0811): a file-level `let` of n `!` operators. The deepest chain that `neura
# emit-ir -o` writes must read back; one more is refused by the writer, at its first `!` past the limit, and no
# file is written.
NIR_LARGEST = 1022
# The error is at the innermost operand, `true`, whose node's type would be level 1,025.
NIR_ERROR_AT = (1, 18 + NIR_LARGEST + 1)


def nir_chain(n):
    return "let deep: bool = " + "!" * n + "true;\n"


def parens_in_main(n):
    return entry("let v = " + "(" * n + "1" + ")" * n + "; console.print_line(v.to_string());")


# Images built from programs at their guaranteed depths. The tools that read an image run on the calling thread,
# so each must finish with a 1 MiB stack, Windows' default for a thread (POSIX only: the limit is RLIMIT_STACK).
# Nested lambdas are left out: at 1,000 their image is 33 MB and building and decompiling it take about a minute.
IMAGE_SHAPES = [("blocks", blocks, 3000), ("while-loops", while_loops, 4000), ("parens-in-main", parens_in_main, 4000),
                ("matches", matches, 2000), ("calls", calls, 4000), ("not", not_chain, 4000)]
IMAGE_TOOLS = [["decompile", "x.nvr"], ["disassemble", "x.nvr"], ["inspect-image", "--json", "x.nvr"],
               ["run", "x.nvr"]]


def small_stack():
    import resource
    resource.setrlimit(resource.RLIMIT_STACK, (1 << 20, 1 << 20))


def check_image_tools(neura, directory, problems):
    for name, generate, depth in IMAGE_SHAPES:
        (directory / "x.nra").write_text(generate(depth))
        status, _, stderr, seconds = run([neura, "build", "--color=never", "x.nra", "-o", "x.nvr"], directory)
        print(f"image of {name} at {depth}: build status {status}, {seconds:.1f} s")
        if status != 0:
            problems.append(f"image of {name} at {depth}: not built: {first_error(stderr)[:200]}")
            continue
        for arguments in IMAGE_TOOLS:
            env = dict(os.environ, NEURA_GPU="off")
            start = time.monotonic()
            result = subprocess.run([neura, *arguments], cwd=directory, capture_output=True, timeout=600, env=env,
                                    preexec_fn=small_stack if os.name == "posix" else None)
            print(f"image of {name} at {depth}: {arguments[0]} with a 1 MiB stack: status {result.returncode}, "
                  f"{time.monotonic() - start:.1f} s")
            if result.returncode != 0:
                problems.append(f"image of {name} at {depth}: {arguments[0]} with a 1 MiB stack ended with status "
                                f"{result.returncode}: {first_error(result.stderr)[:200]}")
        (directory / "x.nvr").unlink()
        (directory / "x.nra").unlink()


def check_nir_boundary(neura, directory, problems):
    path = directory / "nir.nra"
    written = directory / "out.nir"
    path.write_text(nir_chain(NIR_LARGEST))
    status, _, stderr, seconds = run([neura, "emit-ir", "--color=never", "-o", written.name, path.name], directory)
    read_status, read_stderr = None, b""
    if written.exists():
        read_status, _, read_stderr, _ = run([neura, "emit-ir", written.name], directory)
    print(f"nir at {NIR_LARGEST}: written with status {status}, read back with status {read_status}, {seconds:.1f} s")
    if status != 0 or read_status != 0:
        problems.append(f"nir: the deepest chain ({NIR_LARGEST}) is not written and read back: "
                        f"{first_error(stderr + read_stderr)[:200]}")
    written.unlink(missing_ok=True)
    path.write_text(nir_chain(NIR_LARGEST + 1))
    status, _, stderr, seconds = run([neura, "emit-ir", "--color=never", "-o", written.name, path.name], directory)
    at = location(stderr, path.name)
    print(f"nir at {NIR_LARGEST + 1}: status {status}, {first_error(stderr)[:100]} at {at}")
    if status != 1 or "error[E0811]" not in first_error(stderr) or LIMIT_TEXT["E0811"] not in stderr.decode():
        problems.append(f"nir: the chain of {NIR_LARGEST + 1} is not refused with E0811 naming the limit: "
                        f"status {status}, {first_error(stderr)[:200]}")
    elif at != NIR_ERROR_AT:
        problems.append(f"nir: E0811 at {at}, expected {NIR_ERROR_AT}")
    if written.exists():
        problems.append("nir: the refused program left a .nir file behind")
    path.unlink()


def run(args, cwd, stdin=None, timeout=600):
    env = dict(os.environ, NEURA_GPU="off")
    start = time.monotonic()
    try:
        result = subprocess.run(args, cwd=cwd, input=stdin, capture_output=True, timeout=timeout, env=env)
    except subprocess.TimeoutExpired:
        return None, b"", b"", time.monotonic() - start
    return result.returncode, result.stdout, result.stderr, time.monotonic() - start


def lsp_session(path: Path) -> bytes:
    uri = path.resolve().as_uri()
    messages = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize",
         "params": {"processId": None, "rootUri": path.parent.resolve().as_uri(), "capabilities": {},
                    "initializationOptions": {"stdlibPath": str(STDLIB)}}},
        {"jsonrpc": "2.0", "method": "initialized", "params": {}},
        {"jsonrpc": "2.0", "method": "textDocument/didOpen",
         "params": {"textDocument": {"uri": uri, "languageId": "neura", "version": 1, "text": path.read_text()}}},
        {"jsonrpc": "2.0", "id": 2, "method": "shutdown"},
        {"jsonrpc": "2.0", "method": "exit"},
    ]
    out = b""
    for message in messages:
        body = json.dumps(message).encode()
        out += b"Content-Length: %d\r\n\r\n" % len(body) + body
    return out


def first_error(stderr: bytes) -> str:
    lines = stderr.decode("utf-8", "replace").splitlines()
    return lines[0] if lines else "(no output)"


def location(stderr: bytes, name: str):
    for line in stderr.decode("utf-8", "replace").splitlines():
        line = line.strip()
        if line.startswith("-->") and name in line:
            parts = line.rsplit(":", 2)
            return int(parts[-2]), int(parts[-1])
    return None


def check_retired_chain(neura, directory, problems):
    """A retired comparison chain (E0292) of 6,140 links, the largest that lowering accepted before the retire, is
    E0292 alone: lowering reaches it, and its fix is declined, since written out it would pass the syntax limit.
    Far past it, the shape in SHAPES is E0810 beside E0292."""
    path = directory / "comparison-chain-retired.nra"
    path.write_text(comparison_chain(6140))
    status, _, stderr, seconds = run([neura, "check", "--color=never", path.name], directory)
    text = stderr.decode("utf-8", "replace")
    print(f"comparison-chain at 6140: status {status}, {seconds:.1f} s, {first_error(stderr)[:100]}")
    codes = sorted(set(re.findall(r"error\[(E\d{4})\]", text)))
    if status != 1 or codes != ["E0292"] or "nest deeper than the syntax allows" not in text:
        problems.append(f"comparison-chain at 6140: expected E0292 alone, without a fix, got status {status}, "
                        f"{codes}: {first_error(stderr)[:200]}")
    path.unlink()


def check_chain_fix_boundary(neura, directory, problems):
    """Near the syntax limit, a comparison chain (E0292) that 'check --fix' writes out checks clean afterwards: bare,
    with its subject kept in a 'const', and under '!'. A chain past the margin keeps E0292 without a fix."""
    shapes = {
        "bare": lambda values: f"const f = func(x: int) -> bool => x == {values};\n",
        "kept": lambda values: ("const next = func() -> int => 3;\n"
                                f"const f = func() -> bool {{\n    return next() == {values};\n}};\n"),
        "negated": lambda values: f"const f = func(x: int) -> bool => !(x == {values});\n",
    }
    for label, shape in shapes.items():
        fixed = 0
        for count in range(4076, 4096):
            path = directory / f"chain-fix-{label}.nra"
            path.write_text(shape(" or ".join(str(value) for value in range(count))))
            status, stdout, stderr, _ = run([neura, "check", "--fix", "--color=never", path.name], directory)
            written = b"applied 0 edits" not in stdout + stderr
            status, _, stderr, _ = run([neura, "check", "--color=never", path.name], directory)
            codes = sorted(set(re.findall(r"error\[(E\d{4})\]", stderr.decode("utf-8", "replace"))))
            if written and status != 0:
                problems.append(f"chain fix {label} at {count} values: the fixed text reports {codes}")
            if not written and codes != ["E0292"]:
                problems.append(f"chain fix {label} at {count} values: declined, expected E0292 alone, got {codes}")
            fixed += written
            path.unlink()
        print(f"chain fix {label}: {fixed} of 20 sizes from 4076 written out")
        if fixed == 0:
            problems.append(f"chain fix {label}: no size from 4076 was written out")


def check_character_class_fix_boundary(neura, directory, problems):
    """Near the syntax limit, a use of the retired class Character (E0587) whose fix 'check --fix' writes with 'as'
    ('new character.Character(65)' as '65 as char', 'c.code_point' as '(c as uint32)') checks clean afterwards,
    inside nested calls and parentheses. A use past the margin keeps E0587 without a fix. The same holds at
    lowering's limit (E0810), in nested blocks and in the last arm of the widest match."""
    module = "import Std.Core.Character as character;\n"
    shapes = {
        "calls": lambda count: (module + "const f = func(x: char) -> char => x;\n"
                                f"let a = {'f(' * count}new character.Character(65){')' * count};\n"),
        "parens": lambda count: module + f"let a = {'(' * count}new character.Character(65){')' * count};\n",
        "code-point": lambda count: (module + "const g = func(x: uint32) -> uint32 => x;\nlet c = character.of(65);\n"
                                     f"let a = {'g(' * count}c.code_point{')' * count};\n"),
    }

    def wide(count):
        return (HEAD + module + "const E = enum (" + ", ".join(f"V{i}" for i in range(count)) + ");\n" +
                "const pick = func(v: E) -> char => match (v) { " + "".join(f"E.V{i} => 'a', " for i in range(count - 1)) +
                f"E.V{count - 1} => new character.Character(65), }};\n")

    # Shapes that reach lowering's limit (E0810) first. A fix at the deepest accepted size is declined; one a
    # margin below it is written.
    lowered = {
        "blocks": (lambda count: entry("let v: char = 'a'; " + "if (true) { " * count + "v = new character.Character(65); " +
                                       "} " * count + "console.print_line(v.to_string());", module), 3069),
        "wide-match": (wide, 6136),
    }

    def codes_of(path):
        status, _, stderr, _ = run([neura, "check", "--color=never", path.name], directory)
        return status, sorted(set(re.findall(r"error\[(E\d{4})\]", stderr.decode("utf-8", "replace"))))

    for label, (shape, deepest) in lowered.items():
        for count, expected in ((deepest, False), (deepest - 20, True)):
            path = directory / f"character-class-fix-{label}.nra"
            path.write_text(shape(count))
            _, before = codes_of(path)
            status, stdout, stderr, _ = run([neura, "check", "--fix", "--color=never", path.name], directory)
            written = b"applied 0 edits" not in stdout + stderr
            status, codes = codes_of(path)
            print(f"character class fix {label} at {count}: {before} before, written {written}, then {codes or 'clean'}")
            if before != ["E0587"]:
                problems.append(f"character class fix {label} at {count}: expected E0587 alone before, got {before}")
            if written != expected:
                problems.append(f"character class fix {label} at {count}: written {written}, expected {expected}")
            if written and status != 0:
                problems.append(f"character class fix {label} at {count}: the fixed text reports {codes}")
            if not written and codes != ["E0587"]:
                problems.append(f"character class fix {label} at {count}: declined, expected E0587 alone, got {codes}")
            path.unlink()
    for label, shape in shapes.items():
        fixed = declined = 0
        for count in range(4076, 4094):
            path = directory / f"character-class-fix-{label}.nra"
            path.write_text(shape(count))
            _, before = codes_of(path)
            if before != ["E0587"]:
                path.unlink()
                continue
            status, stdout, stderr, _ = run([neura, "check", "--fix", "--color=never", path.name], directory)
            written = b"applied 0 edits" not in stdout + stderr
            status, codes = codes_of(path)
            if written and status != 0:
                problems.append(f"character class fix {label} at {count}: the fixed text reports {codes}")
            if not written and codes != ["E0587"]:
                problems.append(f"character class fix {label} at {count}: declined, expected E0587 alone, got {codes}")
            fixed += written
            declined += not written
            path.unlink()
        print(f"character class fix {label}: {fixed} written and {declined} declined of 18 sizes from 4076")
        if fixed == 0 or declined == 0:
            problems.append(f"character class fix {label}: {fixed} written and {declined} declined; expected both")


def check_rejected(neura, directory, name, source, code, tools, problems, label):
    path = directory / f"{name}.nra"
    path.write_text(source)
    commands = [("check", [neura, "check", "--color=never", path.name])]
    if tools:
        commands += [
            ("build", [neura, "build", "--color=never", path.name, "-o", "x.nvr"]),
            ("fmt", [neura, "fmt", "--check", path.name]),
            ("test", [neura, "test", path.name]),
        ]
    for command, args in commands:
        status, _, stderr, seconds = run(args, directory)
        text = stderr.decode("utf-8", "replace")
        print(f"{label} {command}: status {status}, {seconds:.1f} s, {first_error(stderr)[:100]}")
        if command == "fmt" and code == "E0810":
            # The formatter parses and does not lower, so only lowering's limit is not its to report.
            if status not in (0, 1) or "error[" in text:
                problems.append(f"{label} fmt: expected an ordinary end without an error, got status {status}: "
                                f"{first_error(stderr)[:200]}")
            continue
        if status != 1 or f"error[{code}]" not in text:
            problems.append(f"{label} {command}: expected error[{code}] and status 1, got status {status}: "
                            f"{first_error(stderr)[:200]}")
        elif LIMIT_TEXT[code] not in text:
            problems.append(f"{label} {command}: the message does not name the limit ({LIMIT_TEXT[code]})")
    if tools:
        status, stdout, stderr, seconds = run([neura, "lsp"], directory, stdin=lsp_session(path))
        published = b"publishDiagnostics" in stdout and code.encode() in stdout
        print(f"{label} lsp: status {status}, {seconds:.1f} s, {code} published: {published}")
        if status != 0 or not published:
            problems.append(f"{label} lsp: expected status 0 and {code} published, got status {status}")
    path.unlink()
    (directory / "x.nvr").unlink(missing_ok=True)


def main():
    arguments = sys.argv[1:]
    neura = str(Path(arguments[0]).resolve())
    tools = "--tools" in arguments
    only = arguments[arguments.index("--only") + 1:] if "--only" in arguments else None
    problems = [f"{name}: a guarantee for a shape without a boundary" for name in GUARANTEED if name not in BOUNDARIES]
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        for name, (generate, code, _, far) in SHAPES.items():
            if only and name not in only:
                continue
            boundary = BOUNDARIES.get(name)
            if boundary:
                largest, (line, column) = boundary[0], boundary[-1]
                guaranteed = GUARANTEED.get(name)
                if guaranteed is None and name not in COMPOSED:
                    problems.append(f"{name}: has a boundary but no documented guarantee")
                if guaranteed is not None:
                    if guaranteed < FLOOR or guaranteed > largest:
                        problems.append(f"{name}: the guarantee {guaranteed} is not between the floor {FLOOR} "
                                        f"and the boundary {largest}")
                    path = directory / f"{name}.nra"
                    path.write_text(generate(guaranteed))
                    status, _, stderr, seconds = run([neura, "check", "--color=never", path.name], directory)
                    print(f"{name} at its guarantee {guaranteed}: status {status}, {seconds:.1f} s")
                    if status != 0:
                        problems.append(f"{name}: the guaranteed depth ({guaranteed}) is not accepted: "
                                        f"{first_error(stderr)[:200]}")
                    path.unlink()
                # A shape that lowering nests more deeply than the parser does reaches lowering's limit first.
                at_limit = boundary[1] if len(boundary) == 3 else code
                path = directory / f"{name}.nra"
                path.write_text(generate(largest))
                status, _, stderr, seconds = run([neura, "check", "--color=never", path.name], directory)
                print(f"{name} at {largest}: status {status}, {seconds:.1f} s")
                if status != 0:
                    problems.append(f"{name}: the largest program ({largest}) is not accepted: {first_error(stderr)[:200]}")
                path.write_text(generate(largest + 1))
                status, _, stderr, seconds = run([neura, "check", "--color=never", path.name], directory)
                at = location(stderr, path.name)
                print(f"{name} at {largest + 1}: status {status}, {seconds:.1f} s, {first_error(stderr)[:100]} at {at}")
                if status != 1 or f"error[{at_limit}]" not in first_error(stderr):
                    problems.append(f"{name}: the smallest rejected program ({largest + 1}) is not {at_limit}: "
                                    f"status {status}, {first_error(stderr)[:200]}")
                elif at != (line, column):
                    problems.append(f"{name}: {at_limit} at {at}, expected {(line, column)}")
                path.unlink()
            check_rejected(neura, directory, name, generate(far), code, tools, problems, f"{name} at {far}")
        if not only or "comparison-chain" in only:
            check_retired_chain(neura, directory, problems)
            check_chain_fix_boundary(neura, directory, problems)
        if not only or "character-class" in only:
            check_character_class_fix_boundary(neura, directory, problems)
        if not only or "nir" in only:
            check_nir_boundary(neura, directory, problems)
        if tools and (not only or "images" in only):
            check_image_tools(neura, directory, problems)
    for problem in problems:
        print("PROBLEM:", problem)
    print(f"{len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
