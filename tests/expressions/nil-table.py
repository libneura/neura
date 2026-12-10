#!/usr/bin/env python3
"""Pin the per-declaration nil-state table of `neura emit-ir --nil-table`.

One program per seed kind and per propagation edge, each checked by the rows
of the declarations it names; the constructor table's unassigned fields and
uses of `instance`; the receiver reads; that the listing before the table is
the listing without the option; that two runs give the same bytes; and the
usage errors.
"""

from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile


NEURA = Path(sys.argv[1]).resolve()

PRELUDE = """let Box = class ( export let v = 1; );
"""


def run(*args, expect=0):
    result = subprocess.run([NEURA, *args], capture_output=True, text=True, timeout=60)
    assert result.returncode == expect, result
    return result


def same_file(path):
    return os.path.normcase(os.path.realpath(path))


def table(listing, path=None):
    """Rows of the nil table by "kind name" (and "kind name[]" for an element),
    declared in `path` when it is given (a program that imports the library
    also lists the library's declarations)."""
    body = listing.split("\nnil_table {\n", 1)[1].split("\n}\n", 1)[0]
    rows = {}
    for line in body.splitlines():
        match = re.match(r'^  (\w+) %(\d+)(\[\])? "([^"]*)" : (.*?) declared "([^"]*)":\d+:\d+( export)? '
                         r'(present|unknown|nil|optional)(?: reason=(\S+))?(?: from=%(\d+(?:\[\])?))?'
                         r'(?: at "[^"]*":(\d+):\d+)?$', line)
        assert match, line
        kind, ident, element, name, _, declared, _, state, reason, origin, at = match.groups()
        if path is not None and same_file(declared) != same_file(path):
            continue
        rows[f"{kind} {name}{element or ''}"] = {
            "id": ident + (element or ""), "state": state, "reason": reason, "from": origin,
            "line": int(at) if at else None,
        }
    return rows


def check(name, source, expected, sources=None, optimize=False):
    """`expected` maps a row key to (state, reason, from-key or None, line or None).
    With `optimize`, the table is the one of the default path, after specialization."""
    with tempfile.TemporaryDirectory(prefix="neura-nil-table-") as temporary:
        path = Path(temporary) / f"{name}.nra"
        path.write_text(PRELUDE + source, encoding="utf-8")
        listing = run("emit-ir", *([] if optimize else ["--no-optimize"]), "--nil-table", path).stdout
        rows = table(listing, path)
        by_id = {row["id"]: key for key, row in rows.items()}
        for key, (state, reason, origin, line) in expected.items():
            assert key in rows, (name, key, sorted(rows))
            row = rows[key]
            assert row["state"] == state, (name, key, row)
            assert row["reason"] == reason, (name, key, row)
            assert (by_id.get(row["from"]) if row["from"] else None) == origin, (name, key, row, by_id.get(row["from"]))
            if line is not None:
                assert row["line"] == line + PRELUDE.count("\n"), (name, key, row)
        return listing


# Seeds: each kind of evidence that a declaration can hold nil.
check("seed-initializer", """
const f = func() { let b: Box = nil; };
""", {"local b": ("nil", "nil", None, 2)})

check("seed-assignment", """
const f = func() { let b: Box = new Box(); b = nil; };
""", {"local b": ("nil", "nil", None, 2)})

check("seed-argument", """
const take = func(b: Box) -> int => 0;
const f = func() -> int => take(nil);
""", {"parameter b": ("nil", "nil", None, 3)})

check("seed-return", """
const make = func() -> Box => nil;
""", {"result make": ("nil", "nil", None, 2)})

check("seed-comparison", """
const test = func(b: Box) -> bool => b == nil;
""", {"parameter b": ("nil", "compared-with-nil", None, 2)})

check("seed-never-stored", """
let Holder = class ( export let item: Box; );
""", {"field item": ("nil", "never-stored", None, 2)})

check("seed-static-default", """
let Holder = class ( export static let shared: Box; );
""", {"global shared": ("nil", "default-nil", None, 2)})

check("seed-field-initializer", """
let Holder = class ( export let item: Box = nil; );
""", {"field item": ("nil", "nil", None, 2)})

check("seed-element-literal", """
const f = func() { let items: Box[] = [new Box(), nil]; };
""", {"local items[]": ("nil", "nil", None, 2)})

check("seed-element-append", """
const f = func() { let items: Box[list] = new(); items.append(nil); };
""", {"local items[]": ("nil", "nil", None, 2)})

# Propagation: each edge carries nil from one declaration to another.
check("edge-initializer", """
const f = func() { let a: Box = nil; let b = a; };
""", {"local b": ("nil", "initializer", "local a", None)})

check("edge-assignment", """
const f = func() { let a: Box = nil; let b = new Box(); b = a; };
""", {"local b": ("nil", "assignment", "local a", None)})

check("edge-argument", """
const take = func(b: Box) -> int => 0;
const f = func() -> int { let a: Box = nil; return take(a); };
""", {"parameter b": ("nil", "argument", "local a", None)})

check("edge-return", """
const make = func() -> Box { let a: Box = nil; return a; };
const f = func() { let b = make(); };
""", {"result make": ("nil", "return", "local a", None), "local b": ("nil", "initializer", "result make", None)})

check("edge-element", """
const f = func() { let items: Box[] = [nil]; let b = items[0]; };
""", {"local b": ("nil", "initializer", "local items[]", None)})

check("edge-alias", """
const f = func() { let first: Box[list] = new(); let second = first; second.append(nil); };
""", {"local second[]": ("nil", "nil", None, None), "local first[]": ("nil", "alias", "local second[]", None)})

# Override: the base's result and parameter are marked through the override set.
listing = check("edge-override-set", """
let Base = class ( export let make = func(b: Box) -> Box => new Box(); );
let Derived = class : Base ( export override let make = func(b: Box) -> Box => nil; );
const f = func(x: Base) -> Box => x.make(nil);
""", {})
results = [line for line in listing.splitlines() if re.match(r'^  result %\d+ "make"', line)]
assert len(results) == 2 and all(" nil reason=" in line for line in results), results
assert any(" reason=override " in line for line in results), results
parameters = [line for line in listing.splitlines() if re.match(r'^  parameter %\d+ "b"', line)]
assert len(parameters) == 2 and all(" nil reason=" in line for line in parameters), parameters

# A read that today's nil analysis proves present stays present, and the
# receiver reads are listed with whether they are narrowed.
listing = check("narrowed", """
const f = func(b: Box) -> int {
    if (b != nil) {
        return b.v;
    }
    return 0;
};
const g = func(c: Box) -> int => c.v;
""", {"parameter b": ("nil", "compared-with-nil", None, None)})
reads = re.findall(r'^  read %\d+ (plain|narrowed) at "[^"]*":(\d+):', listing.split("\nnil_reads {\n")[1], re.MULTILINE)
assert ("narrowed", "5") in reads and ("plain", "9") in reads, reads

# A record's generated equals, hash_code and to_string compare each reference
# field with nil; that is not a seed.
check("record-generated", """
const Inner = record (v: int);
const Pair = record (left: Inner, right: Inner);
""", {"field left": ("present", None, None, None), "field right": ("present", None, None, None)})

# A pattern's binding holds a value that passed `is`, never nil, even when
# the tested value can be nil.
check("pattern-binding", """
const f = func(other: class) -> int {
    if (other !is b: Box) {
        return 0;
    }
    return b.v;
};
const g = func() -> int => f(nil);
""", {"parameter other": ("nil", "nil", None, 8), "local b": ("present", None, None, None)})

# The same on the default path, where generic types are specialized
# instances: `Optional<Box>` is an instance, and a record's members may be
# copied under another name.
check("optional-specialized", """
import * from Std.Core.Optional;
const f = func(o: Optional<Box>) -> int => 0;
const g = func() -> int => f(Optional<Box>.Some(new Box()));
""", {"parameter o": ("optional", None, None, None)}, optimize=True)
check("record-generated-specialized", """
const Inner = record (v: int);
const Pair = record (left: Inner, right: Inner);
const f = func(a: Pair, b: Pair) -> bool => a === b;
""", {"field left": ("present", None, None, None), "field right": ("present", None, None, None)}, optimize=True)

# In a program with tasks, a synchronized `equals` makes a locked copy of
# every `equals` in its override family, records' generated ones included;
# the copies' comparisons with nil are not seeds either.
check("record-generated-locked", """
const Inner = record (v: int);
const Pair = record (left: Inner, right: Inner);
synchronized let Account = class (
    let count: int = 0;
    export override let equals = func(other: class) -> bool => other is Account;
);
const touch = func(a: Account) -> bool => a.equals(a);
const f = func(a: Pair, b: Pair) -> bool => a === b;
const g = func() -> bool {
    let a = new Account();
    scope {
        let t = spawn touch(a);
        return t.join();
    }
};
""", {"field left": ("present", None, None, None), "field right": ("present", None, None, None)}, optimize=True)

# Reflection's expansion reads an argument of a dynamic call as the
# parameter's class or nil; that nil is generated, not the program's.
check("reflection-generated", """
import Std.Reflect.Dynamic.Variant as variants;
let Holder = class (
    export let keep = func(b: Box) -> int => b.v;
);
const f = func() -> int {
    last arguments: variants.Variant[list] = new;
    arguments.append(variants.of(new Box()));
    return variants.of(new Holder()).invoke_named("keep", arguments).get<int>();
};
""", {"parameter b": ("present", None, None, None)}, optimize=True)

# An equality operator calls `equals` only with two present values, so a
# value that can be nil reaches no `equals` parameter through it; a written
# `a.equals(b)` is listed with its argument's state instead.
listing = check("equals-calls", """
let Meta = class (
    export let when: Box = nil;
    export override let equals = func(other: class) -> bool {
        if (other !is m: Meta) {
            return false;
        }
        return if (when == nil) m.when == nil else when === m.when;
    };
);
let written = func(a: Box, b: Box) -> bool => a.equals(b);
let g = func(m: Meta) -> bool => written(m.when, m.when);
""", {"field when": ("nil", "compared-with-nil", None, 8), "parameter other": ("present", None, None, None),
      "parameter b": ("nil", "argument", "field when", None)})
calls = listing.split("\nnil_equals {\n")[1].split("\n}\n")[0]
assert re.search(r'^  call operator nil from=%\d+ at "[^"]*":9:', calls, re.MULTILINE), calls
assert re.search(r'^  call written nil from=%\d+ at "[^"]*":12:', calls, re.MULTILINE), calls

# Values the analysis cannot follow are unknown, not nil.
check("unknown", """
const f = func(g: func() -> Box) { let b = g(); };
""", {"local b": ("unknown", "function-value-result", None, None)})

check("present", """
const f = func() { let b = new Box(); let c = b; };
""", {"local b": ("present", None, None, None), "local c": ("present", None, None, None)})

check("optional", """
import * from Std.Core.Optional;
const f = func(o: Optional<Box>) -> int => 0;
""", {"parameter o": ("optional", None, None, None)})

# The constructor table.
listing = check("constructors", """
let Account = class (
    export let owner: Box;
    export let balance: int;
    export let init = func(fill: bool) {
        if (!fill) {
            return;
        }
        owner = new Box();
        balance = 1;
    };
);
let Open = class (
    export let name: Box;
    export let describe = func() -> int => 1;
    export let init = func() {
        describe();
        name = new Box();
        describe();
    };
);
let Bare = class ( export let count: int; );
let Base = class (
    export let seen: int;
    export let init = func(n: int) { seen = n; };
);
let Derived = class : Base (
    export let tag: int;
    export let twice = func() -> int => 2;
    export let init = func(n: int) {
        super.init(tag + n);
        tag = 1;
    } or func(n: int, m: int) {
        super.init(seen + n);
        tag = m;
    } or func(n: int, m: int, k: int) {
        super.init(n);
        tag = k;
    };
);
let Holder = class (
    export let fields: int[list] = new;
    export let headers: int;
        | get: fields.length;
    export let kept: int;
        | get: kept + 1;
    export let init = func() { };
);
let Helped = class (
    let key: Box;
    export let init = func(k: Box) { setup(k); };
    let setup = func(k: Box) { key = k; };
let Pair = class (
    export let left: Box;
    export let right: Box;
    export let init = func(a: Box, b: Box) {
        left, right = a, b;
    };
);
let Registry = class (
    export let seen: Published? = nil;
    export let count: int = 0;
);
let Published = class (
    export let count: int = 0;
    export let init = func(registry: Registry) {
        registry.seen, registry.count = instance, 1;
    };
);
let Checked = class (
    export let item: Box;
    export let init = func(ok: bool) {
        if (!ok) {
            trap_with_message("not ok");
        }
        item = new Box();
    };
);
""", {})
constructors = listing.split("\nconstructor_table {\n")[1].split("\n}\n")[0]
account = next(line for line in constructors.splitlines() if '"Account"' in line)
assert ' unassigned=%' in account and '"owner":reference' in account and '"balance":value' in account, account
assert re.search(r'^  init %\d+ r2 dispatch-on-instance at "[^"]*":\d+:', constructors, re.MULTILINE), constructors
assert re.search(r'^  init %\d+ r3 dispatch-on-instance at "[^"]*":\d+:', constructors, re.MULTILINE), constructors
# `instance` in the arguments of super.init, directly or through a field of
# the class or of its base; a plain argument is no use.
assert len(re.findall(r'^  init %\d+ r2 in-base-initializer at "[^"]*":(\d+):', constructors, re.MULTILINE)) == 2, constructors
# A get-only accessor field whose storage the class never names needs no
# initialization; one whose getter reads its storage does.
holder = next(line for line in constructors.splitlines() if '"Holder"' in line)
assert '"headers"' not in holder and '"kept":value' in holder, holder
# A field a helper method assigns is listed as such.
helped = next(line for line in constructors.splitlines() if '"Helped"' in line)
assert '"key":reference:helper' in helped, helped
checked = next(line for line in constructors.splitlines() if '"Checked"' in line)
assert " unassigned=" not in checked, checked
assert re.search(r'^  class %\d+ "Bare" open no-init unassigned=%\d+:"count":value', constructors, re.MULTILINE), constructors
# A multiple assignment assigns the receiver's fields, and stores `instance`,
# as single assignments do (CoreLanguage.md, Multiple assignment).
pair = next(line for line in constructors.splitlines() if '"Pair"' in line)
assert " unassigned=" not in pair, pair
assert re.search(r'^  init %\d+ r2 instance-stored at "[^"]*":\d+:', constructors, re.MULTILINE), constructors

# The listing is unchanged by the option, and two runs give the same bytes.
with tempfile.TemporaryDirectory(prefix="neura-nil-table-") as temporary:
    path = Path(temporary) / "same.nra"
    path.write_text(PRELUDE + """
let Holder = class ( export let item: Box = nil; export let all: Box[list] = new(); );
const f = func(h: Holder) -> Box { h.all.append(h.item); return h.all[0]; };
""", encoding="utf-8")
    for optimize in ([], ["--no-optimize"]):
        plain = run("emit-ir", *optimize, path).stdout
        first = run("emit-ir", *optimize, "--nil-table", path).stdout
        second = run("emit-ir", *optimize, "--nil-table", path).stdout
        assert first == second
        assert first.startswith(plain) and first[len(plain):].startswith("nil_table {\n"), optimize
    error = run("emit-ir", "--nil-table", path, "-o", Path(temporary) / "same.nir", expect=1).stderr
    assert "--nil-table prints with the listing, not with -o" in error, error
    error = run("check", "--nil-table", path, expect=1).stderr
    assert "--nil-table applies only to emit-ir" in error, error

# The report script adds the tables of several programs, counting a
# declaration once and keeping only the files asked for.
SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "nil-inference.py"
with tempfile.TemporaryDirectory(prefix="neura-nil-table-") as temporary:
    directory = Path(temporary)
    (directory / "a.nra").write_text(PRELUDE + """
let Holder = class (
    export let item: Box = nil;
    export let count: int;
    export let init = func() { };
);
const read = func(h: Holder) -> int => h.item.v;
""", encoding="utf-8")
    (directory / "b.nra").write_text(PRELUDE + """
const make = func() -> Box => nil;
const keep = func() { let b = make(); let c: Box = new Box(); };
""", encoding="utf-8")
    (directory / "broken.nra").write_text("let = ;\n", encoding="utf-8")
    result = subprocess.run([sys.executable, SCRIPT, "--neura", NEURA, "--only", directory, "--list",
                             directory / "a.nra", directory / "b.nra", directory / "broken.nra"],
                            capture_output=True, text=True, timeout=120)
    assert result.returncode == 0, result
    report = result.stdout
    assert "programs analyzed: 2\n" in report and "programs that did not compile: 1\n" in report, report
    # Box.v is not a reference; a.nra: Holder.item (seed). b.nra: make's result (seed), b (flow).
    assert "marked (would become optional): 3\n" in report, report
    assert "  seeds: 2; through a flow: 1\n" in report, report
    assert "need a narrowing, ?. or as C: 1\n" in report, report
    assert "fields a constructor path leaves unassigned (R1): reference 0, value 1; assigned in a helper (author rows) 0\n" in report, report

# `--only` compares paths after normalizing both sides: on Windows a prefix
# in another case or with other separators still matches, and on every
# platform a sibling that only shares a name prefix does not.
import importlib.util
import ntpath
import posixpath
spec = importlib.util.spec_from_file_location("nil_inference", SCRIPT)
nil_inference = importlib.util.module_from_spec(spec)
spec.loader.exec_module(nil_inference)
assert nil_inference.under(r"C:\Work\Neura\tests\a.nra", r"c:/work/neura/TESTS", ntpath)
assert nil_inference.under(r"C:\Work\Neura\tests", "c:\\work\\neura\\tests\\", ntpath)
assert not nil_inference.under(r"C:\Work\Neura\tests-extra\a.nra", r"C:\Work\Neura\tests", ntpath)
assert nil_inference.under("/work/neura/tests/a.nra", "/work/neura/tests", posixpath)
assert not nil_inference.under("/work/neura/tests-extra/a.nra", "/work/neura/tests", posixpath)
with tempfile.TemporaryDirectory(prefix="neura-nil-table-") as temporary:
    inside = Path(temporary) / "sub" / "a.nra"
    assert nil_inference.under(str(inside), temporary)
    assert nil_inference.under(str(inside), str(Path(temporary) / "sub" / ".." / "sub"))

print("nil-table: ok")
