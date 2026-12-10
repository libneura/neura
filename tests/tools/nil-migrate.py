#!/usr/bin/env python3
"""Check scripts/nil-migrate.py on small programs with known answers.

Each case writes a program, runs the migrator on it with the compiler under
test (the typing before the change of meaning), and compares the rewritten
text, and where it matters the report, with what the rewrite must be: one
case per seed kind, per edge, for override sets, elements, aliases, type
arguments, the narrowing that keeps a read and the one that does not,
casts, `Optional<X>`, constructors, author rows, and the rows that are
listed and never written. It also checks that the output does not depend
on the order the programs are given in.
"""

from pathlib import Path
import os
import subprocess
import sys
import tempfile

NEURA = Path(sys.argv[1]).resolve()
SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "nil-migrate.py"

OPTIONAL = "import * from Std.Core.Optional;\n"
PRELUDE = "let Box = class ( export let v = 1; export let get = func() -> int => v; );\n"


def migrate(root, programs, *extra):
    report = root / "report.txt"
    result = subprocess.run([sys.executable, SCRIPT, "--neura", NEURA, "--root", root, "--write", "--report", report,
                             *extra, *programs], capture_output=True, text=True, timeout=300)
    assert result.returncode == 0, result
    return report.read_text(encoding="utf-8")


def case(name, source, expected, contains=(), absent=(), prelude=True, extra=(), path="main.nra", header=""):
    with tempfile.TemporaryDirectory(prefix="nil-migrate-") as temporary:
        root = Path(temporary)
        program = root / path
        program.parent.mkdir(parents=True, exist_ok=True)
        text = header + (PRELUDE if prelude else "") + source
        program.write_text(text, encoding="utf-8")
        report = migrate(root, [program], *extra)
        after = program.read_text(encoding="utf-8")
        want = header + (PRELUDE if prelude else "") + expected
        assert after == want, f"{name}:\n--- got\n{after}\n--- want\n{want}\n--- report\n{report}"
        for needle in contains:
            assert needle in report, f"{name}: '{needle}' not in report:\n{report}"
        for needle in absent:
            assert needle not in report, f"{name}: '{needle}' in report:\n{report}"
        idempotent(name, root, program, text, want, extra)
        return report


def idempotent(name, root, program, text, want, extra):
    """A second run changes nothing. The rewritten text is the new typing's
    and the old compiler, which the analysis needs, refuses most of it; so
    the check is in two parts. The edits the old typing accepts (the
    receivers' casts, added types without their `?`) are a fixed point: the
    full rewrite of that text is the rewrite of the original. And a run on
    the rewritten text leaves it as it is: it compiles and nothing is left
    to do, or it does not compile and the program is only listed (in
    single-file mode the run stops with status 2)."""
    program.write_text(text, encoding="utf-8")
    migrate(root, [program], "--old-valid-only", *extra)
    migrate(root, [program], *extra)
    again = program.read_text(encoding="utf-8")
    assert again == want, f"{name}: the rewrite of the old-valid edits differs:\n{again}\n--- want\n{want}"
    report = migrate(root, [program], *extra)
    assert program.read_text(encoding="utf-8") == want, f"{name}: a second run changed the text"
    if "programs that did not compile: 0" in report:
        assert "files changed: 0" in report, f"{name}: a second run would change files:\n{report}"
    else:
        result = subprocess.run([sys.executable, SCRIPT, "--neura", NEURA, "--root", root, "--write", "--file",
                                 program, *extra], capture_output=True, text=True, timeout=300)
        assert result.returncode == 2 and "does not compile" in result.stderr, (name, result)
        assert program.read_text(encoding="utf-8") == want, f"{name}: single-file mode changed rewritten text"


# Seeds.
case("seed-initializer", """
let f = func() -> int { let b: Box = nil; return b.v; };
""", """
let f = func() -> int { let b: Box? = nil; return (b as Box).v; };
""")

case("seed-assignment-inferred", """
let f = func() -> int { let b = new Box(); b = nil; return b.get(); };
""", """
let f = func() -> int { let b: Box? = new Box(); b = nil; return (b as Box).get(); };
""")

case("seed-argument", """
let take = func(b: Box) -> int => b.v;
let f = func() -> int => take(nil);
""", """
let take = func(b: Box?) -> int => (b as Box).v;
let f = func() -> int => take(nil);
""")

case("seed-return", """
let make = func() -> Box => nil;
let f = func() -> int => make().v;
""", """
let make = func() -> Box? => nil;
let f = func() -> int => (make() as Box).v;
""")

case("seed-comparison", """
let test = func(b: Box) -> bool => b == nil;
""", """
let test = func(b: Box?) -> bool => b == nil;
""")

case("seed-field-initializer", """
let Holder = class ( export let item: Box = nil; );
let f = func(h: Holder) -> int => h.item.v;
""", """
let Holder = class ( export let item: Box? = nil; );
let f = func(h: Holder) -> int => (h.item as Box).v;
""")

case("seed-static-default", """
let Holder = class ( export static let shared: Box; );
""", """
let Holder = class ( export static let shared: Box?; );
""")

case("seed-constructor-path", """
let Holder = class (
    export let item: Box;
    export let init = func() { } or func(b: Box) { item = b; };
);
""", """
let Holder = class (
    export let item: Box?;
    export let init = func() { } or func(b: Box) { item = b; };
);
""", contains=["Holder.item"])

# A field a helper method assigns is listed and never marked.
case("helper-assigned", """
let Helped = class (
    let key: Box;
    export let init = func(k: Box) { setup(k); };
    let setup = func(k: Box) { key = k; };
);
""", """
let Helped = class (
    let key: Box;
    export let init = func(k: Box) { setup(k); };
    let setup = func(k: Box) { key = k; };
);
""", contains=["fields assigned in a helper (never marked):\n  main.nra Helped.key reference"])

# Edges.
case("edge-initializer-inferred", """
let f = func() -> int { let a: Box = nil; let b = a; return b.v; };
""", """
let f = func() -> int { let a: Box? = nil; let b = a; return (b as Box).v; };
""", contains=["declarations whose type follows from the initializer (no edit): 1"])

case("edge-return-and-argument", """
let pass = func(b: Box) -> Box => b;
let f = func() -> int { let a: Box = nil; return pass(a).v; };
""", """
let pass = func(b: Box?) -> Box? => b;
let f = func() -> int { let a: Box? = nil; return (pass(a) as Box).v; };
""")

case("edge-override", """
let Base = class ( export let take = func(b: Box) -> int => 0; );
let Derived = class : Base ( export override let take = func(b: Box) -> int => 1; );
let f = func(d: Base) -> int => d.take(nil);
""", """
let Base = class ( export let take = func(b: Box?) -> int => 0; );
let Derived = class : Base ( export override let take = func(b: Box?) -> int => 1; );
let f = func(d: Base) -> int => d.take(nil);
""")

case("element-and-alias", """
let f = func() -> int {
    let items: List<Box> = new;
    let same: List<Box> = items;
    items.append(nil);
    return same[0].v;
};
""", """
let f = func() -> int {
    let items: Box?[list] = new;
    let same: Box?[list] = items;
    items.append(nil);
    return (same[0] as Box).v;
};
""")

# Narrowing: a tested parameter keeps its narrowing; a `let` field does not.
case("narrowing", """
let Holder = class ( export let item: Box = nil; );
let f = func(b: Box, h: Holder) -> int {
    if (b == nil || h.item == nil) { return 0; }
    return b.v + h.item.v;
};
""", """
let Holder = class ( export let item: Box? = nil; );
let f = func(b: Box?, h: Holder) -> int {
    if (b == nil || h.item == nil) { return 0; }
    return b.v + (h.item as Box).v;
};
""")

# A cast that flows on passes nil through: `as D?`; a cast used as a
# receiver traps on nil as the read did: kept.
case("casts", """
let Sub = class : Box ( );
let f = func(b: Box) -> int {
    let s = b as Sub;
    return (b as Sub).v;
};
let g = func() -> int => f(nil);
""", """
let Sub = class : Box ( );
let f = func(b: Box?) -> int {
    let s = b as Sub?;
    return (b as Sub).v;
};
let g = func() -> int => f(nil);
""", contains=["casts used as a receiver or into a declaration left as written (kept, they trap as the read did): 1"])

# Type arguments: a nil a caller passes into a generic's `T` makes the
# instance's argument optional, never the template's `T`.
case("type-argument", """
let Cell = class<T> ( export let value: T; export let init = func(initial: T) { value = initial; }; );
let f = func() -> int { let c: Cell<Box> = new Cell<Box>(nil); return c.value.v; };
""", """
let Cell = class<T> ( export let value: T; export let init = func(initial: T) { value = initial; }; );
let f = func() -> int { let c: Cell<Box?> = new Cell<Box?>(nil); return (c.value as Box).v; };
""", contains=["type arguments made optional: 1"])

# The argument of a generic function that makes the declared instance, in
# the same statement, changes with the declaration's.
case("type-argument-of-a-maker", """
let Cell = class<T> ( export let value: T; export let init = func(initial: T) { value = initial; }; );
let make = func<T>(initial: T) -> Cell<T> => new Cell<T>(initial);
let f = func() -> int { let c: Cell<Box> = make<Box>(new Box()); let d = new Cell<Box>(nil); c = make<Box>(new Box()); return 0; };
""", """
let Cell = class<T> ( export let value: T; export let init = func(initial: T) { value = initial; }; );
let make = func<T>(initial: T) -> Cell<T> => new Cell<T>(initial);
let f = func() -> int { let c: Cell<Box?> = make<Box?>(new Box()); let d = new Cell<Box?>(nil); c = make<Box?>(new Box()); return 0; };
""", contains=["type arguments made optional: 1"])

# A list a function returns shares its elements with the parameter it is
# passed to.
case("list-result-argument", """
let Holder = class ( export let items: List<Box>; export let init = func(given: List<Box>) { items = given; }; );
let copy = func(from: List<Box>) -> List<Box> { last out: List<Box> = new(); out.append(from[0]); return out; };
let f = func() -> int { let b: Box = nil; let all: List<Box> = new(); all.append(b); return new Holder(copy(all)).items.length; };
""", """
let Holder = class ( export let items: Box?[list]; export let init = func(given: Box?[list]) { items = given; }; );
let copy = func(from: Box?[list]) -> Box?[list] { last out: Box?[list] = new(); out.append(from[0]); return out; };
let f = func() -> int { let b: Box? = nil; let all: Box?[list] = new(); all.append(b); return new Holder(copy(all)).items.length; };
""")

# A written cast of nil to a present type is a cast to its optional.
case("nil-cast", """
let pack = func(value: any) -> int => 0;
let f = func() -> int => pack(nil as Box);
""", """
let pack = func(value: any) -> int => 0;
let f = func() -> int => pack(nil as Box?);
""", contains=["casts of nil 1"])

case("optional-spelling", """
let f = func(a: Optional<Box>, b: Optional<Optional<int>>) -> int => 0;
""", """
let f = func(a: Box?, b: int??) -> int => 0;
""", header=OPTIONAL)

# The receiver of `?.` already tests for absence: no cast, no refusal.
case("optional-chain", """
let f = func(b: Box) -> int { let n = b?.get(); return 0; };
let g = func() -> int => f(nil);
""", """
let f = func(b: Box?) -> int { let n = b?.get(); return 0; };
let g = func() -> int => f(nil);
""", contains=["refused sites: 0"])

# A possibly absent value packed into an enum payload, whose type stays as
# written, is cast where it is packed.
case("enum-payload", """
let Held = enum (One(Box), Empty);
let f = func() -> Held { let b: Box = nil; return Held.One(b); };
""", """
let Held = enum (One(Box), Empty);
let f = func() -> Held { let b: Box? = nil; return Held.One(b as Box); };
""", contains=["enum payloads 1"])

# The type argument of a generic function whose result builds the instance
# is a place the instance is written: the nil `put` stores makes it
# `create<Box?>`, though no declaration names `Holder<Box>`.
case("type-argument-of-a-generic-call", """
let Holder = class<T> ( export let value: T; export let init = func(value: T) { instance.value = value; }; export let put = func(v: T) { value = v; }; );
let create = func<T>(value: T) -> Holder<T> => new Holder<T>(value);
let f = func() { let h = create<Box>(new Box()); h.put(nil); };
""", """
let Holder = class<T> ( export let value: T; export let init = func(value: T) { instance.value = value; }; export let put = func(v: T) { value = v; }; );
let create = func<T>(value: T) -> Holder<T> => new Holder<T>(value);
let f = func() { let h = create<Box?>(new Box()); h.put(nil); };
""", contains=["type arguments made optional: 1"])

# `?.` on a receiver that stays present is E0494 after the change: the
# receiver is lifted to its optional, which keeps the expression's type and
# value (the member is read, `?? 0` is never taken). A chain lifts its first
# link only; the rest already has an optional receiver.
case("optional-access-on-a-present-receiver", """
let Pair = class ( export let other: Box = new Box(); );
let f = func() -> int { let b = new Box(); return b?.v ?? 0; };
let g = func(p: Pair) -> int => p?.other?.v ?? 0;
""", """
let Pair = class ( export let other: Box = new Box(); );
let f = func() -> int { let b = new Box(); return (b as Box?)?.v ?? 0; };
let g = func(p: Pair) -> int => (p as Pair?)?.other?.v ?? 0;
""", contains=["optional accesses on a present receiver 2"], header=OPTIONAL)

# `x === nil` and `x !== nil` test presence after the change: each seeds
# `x`, as `x == nil` does.
case("identity-comparison-with-nil", """
let f = func(b: Box) -> bool => b === nil;
let g = func(c: Box) -> bool => c !== nil;
""", """
let f = func(b: Box?) -> bool => b === nil;
let g = func(c: Box?) -> bool => c !== nil;
""")

# A closure's test of a captured binding is a test of the captured
# declaration: the seed reaches it through the compiler-made capture.
case("captured-nil-test", """
let f = func(b: Box) -> bool { let g = func() -> bool => b == nil; return g(); };
""", """
let f = func(b: Box?) -> bool { let g = func() -> bool => b == nil; return g(); };
""")

# The left operand of an equality operator tests absence itself after the
# change: it is not cast.
case("equality-left-operand", """
let f = func(c: Box) -> bool { let x: Box = nil; return x === c; };
""", """
let f = func(c: Box) -> bool { let x: Box? = nil; return x === c; };
""")

# Listed, never written.
case("listed-rows", """
let f = func(b: Box) -> Optional<Box> {
    let same = b.equals(b);
    return Optional<Box>.Some(b);
};
let g = func() -> Optional<Box> => f(nil);
""", """
let f = func(b: Box?) -> Box? {
    let same = (b as Box).equals(b);
    return Optional<Box>.Some(b);
};
let g = func() -> Box? => f(nil);
""", contains=["Some(e) with a possibly absent e (C? or C?? is the author's):\n  main.nra:6:31",
               "written a.equals(b) with a possibly absent b:\n  main.nra:5:16"], header=OPTIONAL)

# An exported declaration of a public library module is an author row:
# listed with the flow into it, not rewritten, and it stops the flow.
case("author-row", """
export let take = func(b: Box) -> int => 0;
let f = func() -> int => take(nil);
""", """
export let take = func(b: Box) -> int => 0;
let f = func() -> int => take(nil);
""", path="stdlib/std/demo.nra",
     contains=["author rows (exported from a public library module, not rewritten): 1", "in: nil at stdlib/std/demo.nra:4:31"])

# A possibly absent value that flows into an author row left as written is
# cast where it flows, which keeps today's trap; a nil itself is listed.
case("author-row-flow", """
export let take = func(b: Box) -> int => 0;
export let give = func() -> Box { let x: Box = nil; return x; };
let f = func() -> int { let y: Box = nil; take(nil); return take(y) + take((y)); };
""", """
export let take = func(b: Box) -> int => 0;
export let give = func() -> Box { let x: Box? = nil; return x as Box; };
let f = func() -> int { let y: Box? = nil; take(nil); return take(y as Box) + take((y) as Box); };
""", path="stdlib/std/demo.nra", contains=["flows into declarations left as written 3",
                                          "stdlib/std/demo.nra:5:48 nil into"])

# An exported parameter whose default is nil is optional, even
# when no analyzed call leaves it out.
case("default-nil-parameter", """
export let draw = func(n: int, b: Box = nil, m: int = 0) -> int => if (b == nil) 0 else n;
""", """
export let draw = func(n: int, b: Box? = nil, m: int = 0) -> int => if (b == nil) 0 else n;
""", path="stdlib/std/demo.nra", contains=["author rows (exported from a public library module, not rewritten): 0"])

# An exported member of a class its module does not export is not reachable
# from outside the file, so it is rewritten like any other declaration.
case("private-class-member", """
export let Holder = module (
    let Inner = class ( export let item: Box = nil; );
    export let make = func() -> int => 0;
);
""", """
export let Holder = module (
    let Inner = class ( export let item: Box? = nil; );
    export let make = func() -> int => 0;
);
""", path="stdlib/std/demo.nra", contains=["author rows (exported from a public library module, not rewritten): 0"])

# A declaration tagged `.Internal` is not part of the library's interface,
# so it is rewritten like a private one.
case("internal-tag", """
.Internal
export let take = func(b: Box) -> int => 0;
let f = func() -> int => take(nil);
""", """
.Internal
export let take = func(b: Box?) -> int => 0;
let f = func() -> int => take(nil);
""", path="stdlib/std/demo.nra", contains=["author rows (exported from a public library module, not rewritten): 0"])

# A get-only property whose storage no body names is never read as storage:
# it is not seeded as never stored. A plain field that nothing stores is.
case("getter-not-stored", """
let Holder = class (
    let inner = new Box();
    export let current: Box;
        | get: inner;
    export let spare: Box;
    export let init = func() { };
);
let f = func(h: Holder) -> int => h.current.v;
""", """
let Holder = class (
    let inner = new Box();
    export let current: Box;
        | get: inner;
    export let spare: Box?;
    export let init = func() { };
);
let f = func(h: Holder) -> int => h.current.v;
""", absent=["Holder.current"])

# A function type's compiler-made parameter (here `$arg0` of `func(T)` in
# `Each<T>`) is one slot per instance: the nil of `Bag<Box>` does not reach
# the closure of `Pair<Other>`, so `Other` stays a type argument as written.
case("compiler-made-by-instance", """
let Other = class ( export let w = 2; );
let Each = interface<T> (
    let each = func(action: func(T) -> void);
);
let Bag = class<T> implements Each<T> (
    export let item: T;
    export let init = func(x: T) { item = x; };
    export let each = func(action: func(T) -> void) { action(item); };
);
let Pair = class<T> (
    last inner: Each<T>;
    export let init = func(source: Each<T>) { inner = source; };
    export let visit = func() { inner.each(new func(seen: T) { }); };
);
let f = func() -> int {
    new Pair<Box>(new Bag<Box>(nil)).visit();
    new Pair<Other>(new Bag<Other>(new Other())).visit();
    return 0;
};
""", """
let Other = class ( export let w = 2; );
let Each = interface<T> (
    let each = func(action: func(T) -> void);
);
let Bag = class<T> implements Each<T> (
    export let item: T;
    export let init = func(x: T) { item = x; };
    export let each = func(action: func(T) -> void) { action(item); };
);
let Pair = class<T> (
    last inner: Each<T>;
    export let init = func(source: Each<T>) { inner = source; };
    export let visit = func() { inner.each(new func(seen: T) { }); };
);
let f = func() -> int {
    new Pair<Box?>(new Bag<Box?>(nil)).visit();
    new Pair<Other>(new Bag<Other>(new Other())).visit();
    return 0;
};
""", contains=["inside a generic's instance, marked through its type argument: 3"])

# A record field a derived JSON codec decodes holds nil for `null` today: it
# is seeded and becomes `R?`; an `Optional<R>` field, where a present `null`
# is `Some(nil)`, becomes `R??`. The variant payload is listed.
case("json-codec", """
import Std.Encoding.Json as json;
let Key = record (id: int);
let Entry = record (key: Key, note: Optional<Key>, low: int);
let Event = enum (Idle, Named { key: Key });
let EntryJson = derive json.Codec<Entry>;
let EventJson = derive json.Codec<Event>;
let first = func(entry: Entry) -> int => entry.key.id;
""", """
import Std.Encoding.Json as json;
const Key = record (id: int);
const Entry = record (key: Key?, note: Key??, low: int);
const Event = enum (Idle, Named { key: Key });
let EntryJson = derive json.Codec<Entry>;
let EventJson = derive json.Codec<Event>;
const first = func(entry: Entry) -> int => (entry.key as Key).id;
""", header=OPTIONAL, contains=["Optional<R> fields written R?? 1, payloads and elements listed 1"])

# Single-file mode rewrites the one program it is given and no other file.
with tempfile.TemporaryDirectory(prefix="nil-migrate-") as temporary:
    root = Path(temporary)
    other = root / "other.nra"
    other.write_text(PRELUDE + "let g = func() -> int { let b: Box = nil; return b.v; };\n", encoding="utf-8")
    program = root / "main.nra"
    program.write_text(PRELUDE + "let f = func() -> int { let b: Box = nil; return b.v; };\n", encoding="utf-8")
    report = root / "report.txt"
    result = subprocess.run([sys.executable, SCRIPT, "--neura", NEURA, "--root", root, "--write", "--report", report,
                             "--file", program], capture_output=True, text=True, timeout=300)
    assert result.returncode == 0, result
    assert "let b: Box? = nil; return (b as Box).v;" in program.read_text(encoding="utf-8"), program.read_text()
    assert "let b: Box = nil;" in other.read_text(encoding="utf-8"), other.read_text()

# A program that imports the library: the library's own files lie outside
# the root and stay as they are, whatever the program's flows say.
with tempfile.TemporaryDirectory(prefix="nil-migrate-") as temporary:
    root = Path(temporary)
    library = Path(SCRIPT).parents[1] / "stdlib/std/core/optional.nra"
    before = library.read_bytes()
    program = root / "main.nra"
    program.write_text(OPTIONAL + PRELUDE + "let f = func() -> Optional<Box> => Optional<Box>.None;\n",
                       encoding="utf-8")
    migrate(root, [program])
    assert library.read_bytes() == before, "a library file outside the root was rewritten"
    assert "-> Box? =>" in program.read_text(encoding="utf-8"), program.read_text(encoding="utf-8")

# The same program, decided optional by the author.
with tempfile.TemporaryDirectory(prefix="nil-migrate-") as temporary:
    root = Path(temporary)
    (root / "stdlib/std").mkdir(parents=True)
    program = root / "stdlib/std/demo.nra"
    program.write_text(PRELUDE + "export let take = func(b: Box) -> int => 0;\nlet f = func() -> int => take(nil);\n",
                       encoding="utf-8")
    decisions = root / "decisions.txt"
    decisions.write_text("stdlib/std/demo.nra take.b parameter optional\n", encoding="utf-8")
    migrate(root, [program], "--decisions", decisions)
    assert "func(b: Box?)" in program.read_text(encoding="utf-8"), program.read_text(encoding="utf-8")

# The report and the rewrite do not depend on the order of the programs.
with tempfile.TemporaryDirectory(prefix="nil-migrate-") as temporary:
    root = Path(temporary)
    a, b = root / "a.nra", root / "b.nra"
    a.write_text(PRELUDE + "let f = func() -> int { let x: Box = nil; return x.v; };\n", encoding="utf-8")
    b.write_text(PRELUDE + "let g = func(y: Box) -> bool => y == nil;\n", encoding="utf-8")
    reports = []
    for order in ([a, b], [b, a]):
        result = subprocess.run([sys.executable, SCRIPT, "--neura", NEURA, "--root", root, *order],
                                capture_output=True, text=True, timeout=300)
        assert result.returncode == 0, result
        reports.append(result.stdout)
    assert reports[0] == reports[1], reports

# --corpus embedded: a program in a test's Python string and in a ```neura
# block is rewritten in place; one that does not compile alone but holds nil
# is left to a hand, as is a `.fixed` expectation and an escaped literal.
with tempfile.TemporaryDirectory(prefix="nil-migrate-") as temporary:
    root = Path(temporary)
    (root / "tests/area").mkdir(parents=True)
    (root / "docs").mkdir()
    python = root / "tests/area/check.py"
    python.write_text('SOURCE = """\n' + PRELUDE + 'let f = func() -> int { let b: Box = nil; return b.v; };\n"""\n'
                      'BROKEN = """\nlet g = func() -> int { let b: Box = nil; return b.w; };\n"""\n'
                      'ESCAPED = """\n' + PRELUDE + 'let h = func() -> string { let b: Box = nil; return "\\n"; };\n"""\n',
                      encoding="utf-8")
    page = root / "docs/page.md"
    page.write_text("Text.\n\n  ```neura\n  " + PRELUDE.strip() + "\n  let make = func() -> Box => nil;\n  ```\n",
                    encoding="utf-8")
    fixed = root / "tests/area/case.fixed"
    fixed.write_text(PRELUDE + "let k = func(b: Box) -> bool => b == nil;\n", encoding="utf-8")
    report_path = root / "report.txt"
    result = subprocess.run([sys.executable, SCRIPT, "--neura", NEURA, "--root", root, "--corpus", "embedded",
                             "--write", "--report", report_path], capture_output=True, text=True, timeout=300)
    assert result.returncode == 0, result
    report = report_path.read_text(encoding="utf-8")
    text = python.read_text(encoding="utf-8")
    assert "let b: Box? = nil; return (b as Box).v;" in text, text
    assert "let g = func() -> int { let b: Box = nil; return b.w; };" in text, text
    assert "tests/area/check.py:5: does not compile alone" in report, report
    assert "tests/area/check.py:8: written with escapes" in report, report
    assert "tests/area/case.fixed:1: a .fixed expectation" in report, report
    assert fixed.read_text(encoding="utf-8").endswith("func(b: Box) -> bool => b == nil;\n")
    assert page.read_text(encoding="utf-8").endswith("\n  let make = func() -> Box? => nil;\n  ```\n"), page.read_text()

# --corpus tests rewrites the programs under tests/ and lists a rejection
# test that holds nil; a module beside a program is found.
with tempfile.TemporaryDirectory(prefix="nil-migrate-") as temporary:
    root = Path(temporary)
    (root / "tests/area").mkdir(parents=True)
    (root / "tests/area/shapes.nra").write_text("export let Shapes = module ( export let Box = class ( export let v = 1; ); );\n",
                                                encoding="utf-8")
    user = root / "tests/area/user.nra"
    user.write_text("import Shapes as shapes;\nlet f = func() -> int { let b: shapes.Box = nil; return b.v; };\n", encoding="utf-8")
    rejected = root / "tests/area/rejected.nra"
    rejected.write_text("let f = func() -> int { let b: Missing = nil; return 0; };\n", encoding="utf-8")
    report_path = root / "report.txt"
    result = subprocess.run([sys.executable, SCRIPT, "--neura", NEURA, "--root", root, "--corpus", "tests",
                             "--write", "--report", report_path], capture_output=True, text=True, timeout=300)
    assert result.returncode == 0, result
    report = report_path.read_text(encoding="utf-8")
    assert "let b: shapes.Box? = nil; return (b as shapes.Box).v;" in user.read_text(encoding="utf-8"), report
    assert "tests/area/rejected.nra: does not compile" in report, report

# A receiver whose type its file cannot name borrows another file's import.
with tempfile.TemporaryDirectory(prefix="nil-migrate-") as temporary:
    root = Path(temporary)
    (root / "tests/area").mkdir(parents=True)
    (root / "tests/area/shapes.nra").write_text("export let Shapes = module ( export let Box = class ( export let v = 1; ); );\n",
                                                encoding="utf-8")
    (root / "tests/area/maker.nra").write_text(
        "import Shapes as shapes;\nexport let Maker = module ( export let make = func() -> shapes.Box => nil; );\n",
        encoding="utf-8")
    user = root / "tests/area/user.nra"
    user.write_text("import Maker as maker;\nlet f = func() -> int => maker.make().v;\n", encoding="utf-8")
    report_path = root / "report.txt"
    result = subprocess.run([sys.executable, SCRIPT, "--neura", NEURA, "--root", root, "--corpus", "tests",
                             "--write", "--report", report_path], capture_output=True, text=True, timeout=300)
    assert result.returncode == 0, result
    report = report_path.read_text(encoding="utf-8")
    assert user.read_text(encoding="utf-8") == ("import Maker as maker;\nimport Shapes as shapes;\n"
                                                "let f = func() -> int => (maker.make() as shapes.Box).v;\n"), \
        user.read_text(encoding="utf-8") + report

print("nil-migrate: ok")
