#!/usr/bin/env python3
"""Check that the analyses of never-absent types finish on hostile input.

Each program is large in one dimension that an analysis walks: nested loops
for narrowing, a constructor with many fields and branches for definite
initialization (R1, R2), a long call chain and mutual recursion from a
constructor for R3, many optional layers, a long `?.` chain, and a match over
a tuple of optionals for coverage. Each must be checked within its time limit
and give the diagnostics stated.
"""

import json
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
LIMIT = 20


def check(name, lines, codes):
    with tempfile.TemporaryDirectory(prefix="neura-optional-scaling-") as temporary:
        fixture = pathlib.Path(temporary) / (name + ".nra")
        fixture.write_text("\n".join(lines) + "\n", encoding="utf-8")
        try:
            result = subprocess.run([compiler, "check", "--error-format=json", fixture],
                                    capture_output=True, encoding="utf-8", timeout=LIMIT)
        except subprocess.TimeoutExpired as error:
            raise SystemExit(f"{name}: checking exceeded {error.timeout} seconds") from error
    found = [json.loads(line)["code"] for line in result.stderr.splitlines() if line.startswith("{")]
    assert found == codes, (name, found, result.stderr[-2000:])
    assert (result.returncode == 0) == (not any(code.startswith("E") for code in codes)), (name, result.returncode)
    print(f"{name}: {', '.join(codes) if codes else 'accepted'}")


# Narrowing through 24 nested loops: the read after the loops is through an
# optional that the last loop made absent again.
depth = 24
lines = ["let Entry = class ( export last ready = true; );",
         "const probe = func(n: int32, first: Entry?) -> bool {",
         "    let entry: Entry? = first;",
         "    let ready = false;"]
for level in range(depth):
    indent = "    " * (level + 1)
    lines += [f"{indent}let i{level} = 0;", f"{indent}while (i{level} < n) {{"]
indent = "    " * (depth + 1)
lines += [f"{indent}if (entry != nil) {{", f"{indent}    ready = entry.ready;", f"{indent}}}",
          f"{indent}entry = nil;"]
for level in reversed(range(depth)):
    indent = "    " * (level + 1)
    lines += [f"{indent}    i{level} += 1;", f"{indent}}}"]
lines += ["    return ready || entry.ready;", "};"]
check("nested-loops", lines, ["E0592"])

# Definite initialization over 300 fields, each assigned on both arms of its
# own branch, then one field left unassigned on one arm of the last branch.
fields = 300
lines = ["let Wide = class ("]
lines += [f"    export last f{i}: string;" for i in range(fields)]
lines += ["    export let init = func(flags: bool[]) {"]
for i in range(fields):
    lines += [f"        if (flags[{i % 8}]) {{ f{i} = \"a\"; }} else {{ f{i} = \"b\"; }}"]
lines += ["    };", ");"]
check("wide-constructor", lines, [])
lines[-3] = f"        if (flags[0]) {{ f{fields - 1} = \"a\"; }}"
check("wide-constructor-unassigned", lines, ["E0446"])

# R2 over a deep nest of branches that each assign the field before a method
# call: the call is on a fully constructed instance on every path.
depth = 40
lines = ["const Deep = class (", "    export last name: string;", "    export const init = func(n: int) {"]
for level in range(depth):
    lines += ["    " * (level + 2) + f"if (n > {level}) {{"]
lines += ["    " * (depth + 2) + "name = \"x\";"]
for level in reversed(range(depth)):
    lines += ["    " * (level + 2) + "} else {", "    " * (level + 3) + "name = \"y\";", "    " * (level + 2) + "}"]
lines += ["        let shown = banner();", "    };", "    export const banner = func() -> string => name;", ");"]
check("deep-branches", lines, [])

# R3 through a chain of 400 functions that each pass the instance on and
# end in a call of an overridable method, and, as a program of its own so
# that the chain's E0594 does not stop the check first, a ring of 60
# mutually recursive ones that never call one.
chain = 400
lines = ["let Base = class (", "    export let hook = func() -> int => 1;", "    export let init = func() {",
         "        let a = step0(instance);", "    };", ");"]
for i in range(chain):
    callee = f"step{i + 1}(base)" if i + 1 < chain else "base.hook()"
    lines += [f"const step{i} = func(base: Base) -> int => {callee};"]
check("init-chain", lines, ["E0594"])
ring = 60
lines = ["let Base = class (", "    export let hook = func() -> int => 1;", "    export let init = func() {",
         "        let b = ring0(instance, 3);", "    };", ");"]
for i in range(ring):
    lines += [f"const ring{i} = func(base: Base, n: int) -> int => if (n > 0) ring{(i + 1) % ring}(base, n - 1) else 0;"]
check("init-ring", lines, [])
# The same ring with one member that calls the overridable method is E0594.
lines[-1] = f"const ring{ring - 1} = func(base: Base, n: int) -> int => if (n > 0) ring0(base, n - 1) else base.hook();"
check("init-ring-calls", lines, ["E0594"])

# Thirty optional layers are checked; fifty pass the nesting limit of
# specialization (E0808) and are refused there, not left to run long.
for layers, codes in ((30, []), (50, ["E0808"])):
    lines = [f"const deep = func(value: int{'?' * layers}) -> bool => value == nil;"]
    check(f"layers-{layers}", lines, codes)

# A `?.` chain of 300 members through optional links.
links = 300
lines = ["let Node = class ( export let next: Node? = nil; export let value: int = 0; );",
         "const far = func(start: Node?) -> int? => start" + "?.next" * links + "?.value;"]
check("long-chain", lines, [])

# Coverage of a match over a tuple of 14 optionals whose arms test one
# element each for nil, then one arm for all present.
width = 14
types = ", ".join(["int?"] * width)
lines = [f"const count = func(values: ({types})) -> int => match (values) {{"]
for i in range(width):
    pattern = ", ".join("nil" if j == i else "_" for j in range(width))
    lines += [f"    ({pattern}) => {i},"]
present = ", ".join("Optional.Some(_)" for _ in range(width))
lines += [f"    ({present}) => {width},", "};"]
lines.insert(0, "import * from Std.Core.Optional;")
check("wide-coverage", lines, [])
