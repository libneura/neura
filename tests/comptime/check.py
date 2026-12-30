"""Compile-time evaluation, specialization and materialization through the public tools."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

neura = Path(sys.argv[1]).resolve()
here = Path(__file__).resolve().parent
example = here.parents[1] / "examples/comptime/comptime.nra"


def run(*args, success=True):
    result = subprocess.run([neura, *args], text=True, capture_output=True, timeout=180)
    assert (result.returncode == 0 if success else result.returncode > 0), (args, result)
    return result


def images(source, expected, *options):
    image = root / "main.nvr"
    for flags in [(), ("--no-optimize",)]:
        run("build", source, "-o", image, *flags, *options)
        actual = run("run", image).stdout
        assert actual == expected, (source, flags, actual)
        if not flags:
            first = image.read_bytes()
            run("build", source, "-o", image, *options)
            assert first == image.read_bytes(), source


def write(text, name="check.nra"):
    path = root / name
    path.write_text(text + "\n", encoding="utf-8")
    return path


def reject(source, message, *args):
    result = run("check", write(source), *args, success=False)
    assert message in result.stderr and "check.nra:" in result.stderr, (source, result.stderr)
    assert "E0899" not in result.stderr, result.stderr
    return result.stderr


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    run("check", here / "reflection.nra")
    run("check", here / "specialization.nra")
    images(here / "values.nra", "120 256 text true\n99 30 30 1024\nx=3 y=4 \nx x Large Large 2 2\n42 0\n")
    images(example, "891568578 891568578\n")
    # The same program with its table built at startup.
    runtime = example.read_text().replace("comptime ", "const ")
    images(write(runtime), "891568578 891568578\n")

    program = """import Std.Io.Console as console;
import Std.Program as program;
%s
let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        %s
        return program.ExitCode.Ok;
    };
);"""
    source = write(program % ("", """const a: int[] = [0];
        const b = a as int[2];
        console.print_line($"{b[0]}");"""))
    bad = root / "bad.nvr"
    for flags in [(), ("--no-optimize",)]:
        run("build", source, "-o", bad, *flags)
        assert "failed array length cast" in run("run", bad, success=False).stderr

    lib = write("""import Std.Comptime as ct;
import Std.Build as build;
import Std.Reflect.Type.TypeDescriptor as types;
let Lib = module (
    export const Point = record (x: int, y: int);
    export const Packet = record<comptime N: int> (value: int);
    export const wrap = func() -> Packet<2> => Packet<2>(11);
    export const Window = class<comptime N: int> (
        export const size = func() -> int => N;
    );
    export const Seq = enum<comptime N: int> (A, B);
    export comptime Y = types.of<Point>().fields[1];
    export comptime Fields = types.of<Point>().fields;
    export const Box = class (export const number = 7;);
    export comptime Saved: Box = new;
    export comptime read = func() -> int => Saved.number;
    export comptime Nested = (Saved, 3);
    export comptime Dynamic: any = 42;
    export comptime Offset = 12;
    export comptime choose = func(large: bool) -> type => if (large) uint16 else uint8;
    export comptime Text = ct.embed_text("schema.txt");
    export comptime Bytes = ct.embed_bytes("data.bin");
    export const add = func(x: int, comptime y: int) -> int {
        comptime if (build.option<bool>("double")) { return x + y + Offset; }
        else { return x + y; }
    };
);""", "lib.nra")
    schema = write("abc", "schema.txt")
    binary = root / "data.bin"
    binary.write_bytes(bytes([255, 0, 1]))
    nir = root / "lib.nir"
    run("emit-ir", lib, "-o", nir)
    # Compile-time metadata is NeuraIR 1.26 (docs/NirFormat.md).
    assert nir.read_bytes()[6:8] == bytes([26, 0])
    assert b"schema.txt" not in nir.read_bytes()
    outdated = root / "old.nir"
    data = bytearray(nir.read_bytes())
    for earlier in [24, 25]:
        # 1.25 carries module interfaces but no compile-time metadata.
        data[6] = earlier
        outdated.write_bytes(data)
        refused = run("emit-ir", outdated, success=False).stderr
        assert "requires NeuraIR format 1.26" in refused, (earlier, refused)
    lib.unlink()
    schema.unlink()
    binary.unlink()
    client = write(program % ("""import "lib.nir" as lib;
comptime N = lib.Offset + 1;
comptime Index = lib.choose(true);
const Max: Index = 256;
const Field = lib.Point(1, 2).(lib.Y);
const Left = lib.Point(3, 4).(lib.Fields[0]);
comptime Seven = lib.read();
comptime Ten = lib.Nested[0].number + lib.Nested[1];
comptime Dynamic = comptime match (lib.Dynamic) { n: int => n, _ => 0, };
const Buffer: lib.Window<2> = new;
const Packet: lib.Packet<2> = lib.Packet<2>(1);
const Imported: lib.Packet<2> = lib.wrap();
const width = func<comptime N: int>(item: lib.Packet<N>) -> int => N;
const Width = width(Imported);
const Tag: lib.Seq<2> = lib.Seq<2>.B;""",
                              'console.print_line($"{Left} {Seven} {Ten} {Dynamic} {Buffer.size()} {Packet.value} {Field} {lib.add(1, N)} {lib.Bytes.get(0)} {lib.Text}");'))
    for flag, total in [("true", 26), ("false", 14)]:
        images(client, f"3 7 10 42 2 1 2 {total} 255 abc\n\n", "--build-option", "double", "bool", flag)

    contract = write("""export let Contract = module (
    export comptime Width: int;
    export const Item: type;
    export const Labels: table<bool, string>;
    export let first = func(data: Item[]) -> Item => data[0];
    export let width = func() -> int => Width;
    export let label = func(key: bool) -> string => Labels[key];
);""", "contract.nra")
    run("emit-ir", contract, "-o", root / "contract.nir")
    contract.unlink()
    provider = write(program % ("""import "contract.nir" as Contract;
const Bytes = module:Contract (
    export comptime Width = 2;
    export const Item = uint8;
    export const Labels = table (true => "yes", false => "no");
);
const Page = enum (Home, Part(int), Info);
const Hue = enum (Red, Blue);
comptime Pages = table<Page, string> (Page.Part => "part", _ => "default");
comptime Hues = table (Hue.Blue => "blue", Hue.Red => "red");
comptime Blue = Hues[Hue.Blue];""",
                                """console.print_line($"{Bytes.first([42, 0])} {Bytes.width()} {Bytes.label(false)}");
        console.print_line($"{Pages[Page.Part(9)]} {Pages[Page.Info]} {Hues[Hue.Red]} {Blue}");"""))
    images(provider, "42 2 no\npart default red blue\n")
    reject('import "contract.nir" as Base; const Empty = module:Base ();', "is missing 'Width', 'Item', 'Labels'")
    reject('import "contract.nir" as Base; const Bad = module:Base (export const Width = 1; '
           'export const Item = int; export const Labels = table (true => "x", false => "y"););',
           "expected the same binding kind as the module requirement")
    # The open module has no value for a comptime requirement, so no
    # compile-time context there can read it: only each provider has one.
    reject("let Open = module (export comptime Width: int; export let first = func(data: int[Width]) -> int => data[0];);",
           "'Width' is a comptime requirement")

    write("hello", "input.txt")
    run("check", write("""import Std.Comptime as ct;
comptime read = func(path: string) -> string => ct.embed_text(path);
comptime File = read("input" + ".txt");
comptime verify = func() { if (File.byte_length != 6) { ct.error("missing embedded bytes"); } };
comptime verify();
"""))

    flag = write("""import Std.Build as build;
import Std.Comptime as ct;
comptime flag = func(name: string) -> bool => build.option<bool>(name);
comptime require = func(value: bool) { if (!value) { ct.error("bad flag"); } };
comptime require(flag("x" + "y"));
""")
    run("check", flag, "--build-option", "xy", "bool", "true")
    assert "undeclared build option" in run("check", flag, success=False).stderr

    checked = write("""import Std.Comptime as ct;
import Std.Build as build;
comptime warn = func(message: string) { ct.warning(message); };
comptime warn("careful");
comptime ct.note(build.target().name);
const increment = func(x: int) -> int => x + 1;
const below = func(limit: int) -> bool => limit < 4;
const Result = below(increment(1));

comptime Z = X + 1;
comptime X = 2;
comptime Yes = true;
const get = func() -> int { last x: int; comptime if (Yes) { x = Z; } return x; };
const Y = comptime if (true) 2 else comptime match (1 / 0) { 0 => 1, _ => 2, };
const Safe = comptime (if (true) 4 else 1 / 0);
const A = class ( export comptime Size = 3; );
const B: int[A.Size] = [1, 2, 3];
const local = func() -> int {
    comptime twice = func(x: int) -> int => x * 2;
    return comptime twice(21);
};
const make = func<T, comptime N: T>() -> T => N;
const Three = make<int, 3>();
const length = func<T, comptime N: int>(comptime xs: T[N]) -> int => N;
const Count = length<int, 3>([1,2,3]);
const choose = func<T>(value: T, comptime enabled: bool) -> int {
    comptime match (T) {
        int if enabled => { return value + 1; },
        int => { return value; },
        _ => { return 0; },
    }
};
const Unchanged = choose(10, false);
const never = func(comptime n: int) -> int => never(n + 1);
const Selected = comptime if (true) 5 else never(2);
const Box = class ( export const number = 7; );
comptime Saved: Box = new;
comptime Seven = Saved.number;
const Item = enum (Single(int), Pair(int, int));
comptime ItemValue = Item.Pair(5, 7);
comptime Sum = comptime match (ItemValue) {
    Item.Pair(x, y) if x == 5 => x + y,
    _ => 0,
};
comptime Valid = comptime match ((1, 2)) { (x, y) => x + y == 3, };
comptime check = func(ok: bool) { if (!ok) { ct.error("incorrect value"); } };
comptime check(Sum == 12 && Valid && Seven == 7 && ItemValue != Item.Pair(5, 8));
const Point = record (x: int, y: int);
comptime check(Point(1, 2) == Point(1, 2));
""")
    output = run("check", checked).stderr
    assert "warning: careful" in output and "note: program" in output, output

    const = 'const Retries = 2; comptime Value = Retries + 1;'
    reject(const, "E1500")
    run("check", checked, "--fix")
    assert checked.read_text().startswith("comptime Retries")
    run("check", checked)

    for source, reason in [
        ('import Std.Io.Console as console; comptime console.print_line("no output");', "E1501"),
        ("const A = class (); comptime Box: A = new; comptime Same = Box == Box;", "E1501"),
        ("comptime No: int;", "E1500"),
        ("const T = table (true => 1);", "non-exhaustive table, missing false"),
        ("const T = table (false => 1, false => 2);", "duplicate table key"),
        ("const T = table (false => 1, true => 2, _ => 3);", "unreachable table arm"),
        ("const T = table (true => 1, false => 2); const f = func() { T[true] = 3; };", "E0402"),
        ("const T = table (true => 1, false => 2); const f = func() { T.append(3); };", "has no members"),
        ("const R = record (let x: int); const T = table (true => R(1), false => R(2)); "
         "const f = func() { T[true].x = 4; };", "E0402"),
        ("comptime X: any = 1; const Y = X;", "E1504"),
        ("import Std.Reflect.Type.TypeDescriptor as t; const R = record (x: int); "
         "comptime D = t.of<R>(); const Leak = D.fields;", "E1504"),
        ("const f = func(comptime n: int) { comptime if (n == 0) {} else { let x: Missing; } }; "
         "const g = func() { f(0); };", "unknown name"),
        ("const T = table (true => 1, false => 2); const f = func() { T[true] += 3; };", "E0402"),
        ("const Bad = func<T: string, comptime N: int>(x: T) -> int => N; const N = Bad<int, 1>(1);",
         "bound must be a class or interface"),
        ("const f = func<comptime N: int>(x: int[N], y: int[N]) -> int => N; const Z = f([1], [2, 3]);",
         "expected 1 array elements"),
        ("comptime Foo = class ();", "E1501"),
        ('import Std.Comptime as c; const f = func(comptime n: int) -> string => comptime c.embed_text("file");', "E1507"),
        ("const f = func() { comptime for (let i in 0 .. 0) { continue; } };", "E1501"),
        ("const A = class (); comptime Box: A = new; const X = Box;", "E1504"),
        ("import Std.Reflect.Type.TypeDescriptor as t; const X = comptime t.of<int>();", "E1504"),
        ("const A = class (); comptime Box: A = new; comptime Pair = (Box, 1); const X = Pair;", "E1504"),
        ("comptime X = Y; comptime Y = X;", "cyclic"),
        ("const f = func(x: int) -> int => x; comptime X = f(1);", "E1501"),
        ("comptime f = func() -> int => 3; const X = f();", "E1501"),
        ("let X = 1; comptime f = func() -> int => X;", "must be pure"),
        ("const f = func(comptime T: type) {};", "E1501"),
        ("const f = func(comptime n: int) -> int => n; const g = func(x: int) -> int => f(x);", "E1500"),
        ("const f = func() { comptime for (let i in 1 .. 3) { break; } };", "E1501"),
        ("const f = func(comptime n: int) -> int { comptime if (n == 1) { return 1; } "
         "else { return missing; } }; const X = f(1);", "unknown name"),
        ("comptime f = func() -> type => 1;", "E1504"),
        ("comptime f = func() -> type => int; comptime Bad: int = f();", "E1504"),
        ("const f = func(a: int[3]) -> int => a[1 + 2];", "E1506"),
        ("const f = func(a: int[]) -> int => a.(1);", "E1505"),
        ("const A: int[3] = 0 .. 4;", "E1506"),
        ("const A: int[-1] = [0];", "E1506"),
        ("comptime X: int8 = 127 + 1;", "E1502"),
        ("import Std.Build as b; comptime X = b.option<int64>(\"unknown\");", "E1507"),
        ("import Std.Comptime as c; const X = c.embed_text(\"a\");", "E1501"),
        ("import Std.Comptime as c; comptime X = c.embed_text(\"/etc/hosts\");", "E1507"),
    ]:
        reject(source, reason)

    binary.write_bytes(b"\xff")
    reject('import Std.Comptime as c; comptime X = c.embed_text("data.bin");', "UTF-8")
    if sys.platform != "win32":
        (root / "outside").symlink_to(__file__)
        reject('import Std.Comptime as c; comptime X = c.embed_text("outside");', "outside its source root")
    reject("comptime X = [1, 2, 3];", "E1503", "--comptime-cells", "2")
    failure = reject("comptime spin = func() { while (true) {} }; comptime spin();",
                     "E1503", "--comptime-steps", "64")
    assert "while evaluating spin" in failure, failure
    failure = reject('comptime fail = func() { trap_with_message("broken"); }; comptime fail();', "broken")
    assert "while evaluating fail" in failure, failure
    failure = reject("const X = 1; .Pure const f = func() -> int => X; comptime Y = f();", "E1500")
    assert "while evaluating f" in failure, failure

    # A template is type-checked at its declaration (Comptime.md, Untaken
    # branches): code that needs no template input is checked without a call.
    for source, reason in [
        ("const f = func(comptime n: int) -> int { let s: string = 5; return n; };", "E0403"),
        ("const g = func<T>(x: T) -> int { comptime if (true) { } let s: string = 5; return 1; };", "E0403"),
        ("const h = func<T>(x: T) -> int { let s: string = 5; "
         "comptime match (T) { int => { return 1; }, _ => { return 0; }, } };", "E0403"),
        ("const k = func(comptime n: int) -> int { return missing(n); };", "unknown name"),
        ("const m = func(comptime n: int) -> int { comptime if (n > 1) { return n; } let s: string = n; return 0; };",
         "E0403"),
        ("const Holder = class (export const scaled = func(comptime k: int, x: int) -> int "
         "{ let s: string = x; return x * k; };);", "E0403"),
    ]:
        reject(source, reason)
    # Code that needs a template input waits for the specialization.
    run("check", write("const f = func(comptime n: int) -> int { comptime if (n == 0) { return 1; } "
                       "else { let s: string = 5; return 2; } }; "
                       "const g = func<T>(x: T) -> int { comptime match (T) { int => { return x; }, "
                       "_ => { let s: string = x; return 0; }, } };"))
    images(write("""import Std.Io.Console as console;
import Std.Program as program;
const assign = func(comptime n: int) -> int {
    last r: int;
    comptime if (n > 2) { r = 1; } else { r = 0; }
    return r;
};
const sized = func(comptime n: int) -> int { let a: int[n] = [1, 2, 3]; return a[2]; };
const pick = func(comptime n: int) -> string { const t = (1, "two", 3.5); return $"{t.(n)}"; };
const adder = func(comptime n: int) -> int { const add = func(x: int) -> int => x + n; return add(1); };
let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line($"{assign(3)} {assign(1)} {sized(3)} {pick(1)} {adder(4)}");
        return program.ExitCode.Ok;
    };
);"""), "1 0 3 two 5\n")
    # A function is a template only for a reason found from resolved names:
    # a generic calling a user function named `of` stays an ordinary generic,
    # checked at its declaration and stored as lowered IR.
    reject(".Pure const of = func(x: int) -> int => x; "
           ".Pure const h = func<T>(x: T) -> int { let s: string = 5; return of(1); };", "E0403")
    library = write("""import Std.Reflect.Type.TypeDescriptor as types;
let Lib = module (
    export const of = func(x: int) -> int => x;
    .Pure
    export const calls_of = func<T>(x: T) -> int => of(1);
    .Pure
    export const reflects = func<T>(x: T) -> string => types.of<T>().name;
    export const forwards = func<T>(x: T) -> int => picks(x);
    export const picks = func<T>(x: T) -> int { comptime match (T) { int => { return 1; }, _ => { return 0; }, } };
    export const plain = func<T>(x: T) -> int { comptime if (true) { } return 1; };
);""", "lib.nra")
    run("emit-ir", library, "-o", root / "lib.nir")
    stored = (root / "lib.nir").read_bytes()
    for name, template in [("calls_of", False), ("reflects", True), ("forwards", True), ("picks", True),
                           ("plain", False)]:
        assert ((b"const " + name.encode() + b" = func") in stored) == template, name

    # Embedding through a compile-time helper inside a specialization (E1507).
    for source in [
        'import Std.Comptime as c; comptime load = func(p: string) -> string => c.embed_text(p); '
        'const f = func<T>(x: T) -> string { comptime text = load("data.bin"); return text; }; const U = f(1);',
        'import Std.Comptime as c; comptime load = func(p: string) -> string => c.embed_text(p); '
        'const f = func(comptime n: int) -> string { return comptime load("data.bin"); }; const U = f(1);',
    ]:
        assert "embedding is not allowed inside a specialization" in reject(source, "E1507")

    # Readable reasons: a function value, and run time's trap text.
    for source, reason in [
        (".Pure const make = func() -> int { const g = func(x: int) -> int => x + 1; return 3; }; comptime S = make();",
         "a function value is not available at compile time"),
        (".Pure const add = func(x: int) -> int => x + 1; comptime F = add;",
         "a function value is not available at compile time"),
        ("comptime X: int8 = 127 + 1;", "source arithmetic failure (trap reason 1)"),
        ("comptime X = [1, 2][2];", "index out of bounds: index 2 for length 2"),
    ]:
        assert "expression operation" not in reject(source, reason)

    # A construction runs the field initializers of the class and its bases
    # wherever the class is declared, and gives what the built program gives
    # (Comptime.md, What runs at compile time).
    cases = [
        ("X: int = new C().a", ["let C = class (export let a: int = 5;);"], 5),
        ("X: int = new C(2).a", ["let C = class (export let a: int = 5; export let b: int; "
                                 "export const init = func(n: int) { b = n; a = a + n; };);"], 7),
        ("X: int = new C().a", ["let C = class (export let o: int?; export let a: int = if (o == nil) 3 else 0;);"], 3),
        # The body of a header class reads the components, and an optional
        # component keeps the value the construction gives it.
        ("X: int = new C(2).b", ["let C = class (export let x: int) (export let b: int = x * 3;);"], 6),
        ("X: int = new C(2, 4).b", ["let C = class (export let x: int, export let y: int?) (export let o: int?; "
                                    "let c = x + 1; "
                                    "export let b: int = if (o == nil) c * 3 + (y ?? 0) else 0;);"], 13),
        # Bases: only fields, a constructor the derived class does not name,
        # and one it does.
        ("X: int = new D().a + new D().b", ["let D = class:C (export let b: int = 7;);",
                                            "let C = class (export let a: int = 5;);"], 12),
        ("X: int = new D().a + new D().b",
         ["let D = class:C (export let b: int = 7;);",
          "let C = class (export let a: int = 5; export const init = func() { a = a * 2; };);"], 17),
        ("X: int = new D(3).a + new D(3).b",
         ["let D = class:C (export let b: int = 7; export const init = func(n: int) { super.init(n); b = b + a; };);",
          "let C = class (export let a: int = 5; export const init = func(n: int) { a = a * n; };);"], 37),
        # Only the constructor without parameters runs: another one of the
        # base may use the value.
        ("X: int = new D().a",
         ["let D = class:C (export let b: int = 7;);",
          "let C = class (export let a: int = 5; export const init = func(n: int) { a = X; } "
          "or func() { a = a * 2; };);"], 10),
        ("X: int = new E().a",
         ["let E = class:D (export let c: int = 7;);", "let D = class:C (export let b: int = 7;);",
          "let C = class (export let a: int = 5; export const init = func(n: int) { a = X; } "
          "or func() { a = a * 2; };);"], 10),
        # What an initializer reaches is declared later too.
        ("X: int = new C().e.a", ["let C = class (export let e: E = new E(););",
                                  "let E = class (export let a: int = h(););",
                                  ".Pure const h = func() -> int { return 9; };"], 9),
        ("X: int = new C<int>().a", ["let C = class<T> (export let a: int = 5; export let t: T?;);"], 5),
        ("X: int = new M.C().a", ["const M = module (export const C = class (export let a: int = 5;););"], 5),
        # A method of the class uses the value, or evaluates one itself.
        ("X: int = new C().a", ["let C = class (export let a: int = 5; export const m = func() -> int => X;);"], 5),
        ("X: int = new C().m()", ["let C = class (export let a: int = 5; .Pure export const m = func() -> int => a; "
                                  "export const n = func() -> int => comptime new C().a;);"], 5),
    ]
    # Every case in one program for each order of declarations, its names
    # numbered apart; then the same constructions at run time.
    def numbered(index, declarations):
        return [re.sub(r"\b[A-Zfh]\b", lambda name: name.group() + str(index), item) for item in declarations]

    orders = [lambda uses, classes: uses + classes, lambda uses, classes: classes + uses,
              lambda uses, classes: uses + classes[::-1]]

    def ordered(cases, order, word="comptime "):
        texts = []
        for index, (uses, declarations, _) in enumerate(cases):
            uses = [word + use + ";" for use in (uses if isinstance(uses, list) else [uses])]
            texts += numbered(index, order(uses, declarations))
        line = " ".join(f"{{X{index}}}" for index in range(len(cases)))
        images(write(program % ("\n".join(texts), f'console.print_line($"{line}");')),
               " ".join(str(case[2]) for case in cases) + "\n")

    for order in orders:
        ordered(cases, order)
    ordered(cases, orders[1], "const ")
    # The class in a module of another file, given first or last, and in an
    # imported artifact.
    other = write("export let Other = module (export let C = class (export let x: int) "
                  "(export let a: int = x * step();); .Pure export const step = func() -> int => 4;);", "other.nra")
    run("emit-ir", other, "-o", root / "other.nir")
    for module, given in [("Other", [(0, 1), (1, 0)]), ('"other.nir".Other', [(0,)])]:
        client = write(program % (f"import {module} as lib;\ncomptime X: int = new lib.C(3).a;",
                                  'console.print_line($"{X}");'))
        for order in given:
            run("build", *([client, other][i] for i in order), "-o", root / "main.nvr")
            assert run("run", root / "main.nvr").stdout == "12\n", (module, order)
    # So is the method that dynamic dispatch runs: an override, an interface's
    # default body, and the value members of an object.
    dispatched = [
        ("let c: C = new C(); let first = c.m(); c = new D(); return first + c.m();",
         ["let D = class:C (export let k: int = 4; .Pure export override let m = func() -> int => k * two(););",
          "let C = class (.Pure export let m = func() -> int => 1;);", ".Pure const two = func() -> int => 2;"], 9),
        ("let c: I = new D(); return c.m();",
         ["let D = class implements I (export let k: int = 4;);",
          "let I = interface (.Pure let m = func() -> int => 8;);"], 8),
        ('return if ($"{(new D(), 1)}" == "(d4, 1)") 3 else 0;',
         ["let D = class (export let k: int = 4; "
          '.Pure export override let to_string = func() -> string => $"d{k}";);'], 3),
        ("return if ((new D(), 1) == (new D(), 1)) 3 else 0;",
         ["let D = class (.Pure export override let equals = func(other: class) -> bool => true; "
          ".Pure export override let hash_code = func() -> uint32 => 3;);"], 3),
        ("return if ((new D(), 1).hash_code() == (new D(), 1).hash_code()) 3 else 0;",
         ["let D = class (.Pure export override let equals = func(other: class) -> bool => true; "
          ".Pure export override let hash_code = func() -> uint32 => 5;);"], 3),
        # An interface that gives an inherited method a new default body.
        ("let c: I = new C(); return c.m();",
         ["let I = interface (.Pure let m = func() -> int => 1;);", "let J = interface : I (.Pure let m = func() -> int => 8;);",
          "let C = class implements J ();"], 8),
        # A method that dispatch could select and does not run may use the
        # value itself: directly, through a function, behind an interface, and
        # as a value member while a tuple of another class is compared.
        ("let c: C = new C(); let d = new D(); return c.m();",
         ["let C = class (.Pure export let m = func() -> int => 1;);",
          "let D = class:C (.Pure export override let m = func() -> int => X;);"], 1),
        ("let c: C = new C(); let d = new D(); return c.m();",
         ["let C = class (.Pure export let m = func() -> int => 1;);",
          "let D = class:C (.Pure export override let m = func() -> int => h(););", ".Pure const h = func() -> int => X;"], 1),
        ("let c: I = new C(); let d: I = new D(); return c.m();",
         ["let I = interface (.Pure let m = func() -> int => 3;);",
          "let C = class implements I (.Pure export let m = func() -> int => 1;);",
          "let D = class implements I (.Pure export let m = func() -> int => X;);"], 1),
        ("let d = new D(); return if ((new C(), 1) == (new C(), 1)) 3 else 0;",
         ["let C = class (.Pure export override let equals = func(other: class) -> bool => true; "
          ".Pure export override let hash_code = func() -> uint32 => 5;);",
          "let D = class (.Pure export override let equals = func(other: class) -> bool => X == 1; "
          ".Pure export override let hash_code = func() -> uint32 => 5;);"], 3),
        ('let d = new D(); return if ($"{(new C(), 1)}" == "(c, 1)") 3 else 0;',
         ['let C = class (.Pure export override let to_string = func() -> string => "c";);',
          'let D = class (.Pure export override let to_string = func() -> string => $"{X}";);'], 3),
    ]
    for order in [*orders, lambda uses, classes: classes[:1] + uses + classes[1:]]:
        ordered([(["f = func() -> int { " + main + " }", "X: int = f()"], declarations, printed)
                 for main, declarations, printed in dispatched], order)
    # A method that does run and uses the value needs itself in every order.
    runs = ["comptime X: int = f();", ".Pure const f = func() -> int { let c: C = new D(); return c.m(); };",
            "let C = class (.Pure export let m = func() -> int => 1;);",
            "let D = class:C (.Pure export override let m = func() -> int => X;);"]
    for order in (runs, runs[::-1], runs[2:] + runs[:2], runs[3:] + runs[:3]):
        assert "E0309" in reject("\n".join(order), "cyclic declaration of"), order
    # So does a function called by name that is being lowered.
    runs = [".Pure const f = func() -> int => h();", ".Pure const h = func() -> int => comptime f();"]
    for order in (runs, runs[::-1]):
        assert "E0309" in reject("\n".join(order), "cyclic declaration of"), order
    # What the evaluation reported before it met the later classes is
    # reported once, also where the build then fails.
    noted = reject("""import Std.Comptime as compile;
comptime f = func() -> int { compile.note("once"); let c: C = new D(); compile.note("twice"); return c.m(); };
comptime X: int = f();
let C = class (.Pure export let m = func() -> int => 1;);
let D = class:C (export let k: int = 0; .Pure export override let m = func() -> int => 1 / k;);""", "division by zero")
    assert noted.count("note: once") == noted.count("note: twice") == 1, noted
    # An initializer that cannot run at compile time, whether something reads
    # its field or not, is named with its field and class.
    use, cls = "comptime X: int = new C().a;", "let C = class (export let a: int = 1; let g: %s;);"
    for field, code, message, note in [
        ("func() -> int = new func() -> int => 2", "E1501", "a function value is not available at compile time",
         "the initializer of field 'g' runs when 'C' is constructed"),
        ("int = X", "E0309", "cyclic declaration of",
         "the initializer of field 'g' runs when 'C' is constructed, and it needs the value"),
    ]:
        for order in ([use, cls % field], [cls % field, use]):
            refused = reject("\n".join(order), message)
            assert code in refused and note in refused, refused
    # The field is the one that failed, not one of an object that it made.
    refused = reject("comptime X: int = new C().a; let C = class (export let a: int = 1; let g: int = new E().e / zero(););"
                     " let E = class (export let e: int = 1;); .Pure const zero = func() -> int => 0;", "division by zero")
    assert "initializer of field 'g' runs when 'C'" in refused, refused
    # A field that needs the value itself is a cycle, not a missing value.
    for source, message in [
        ("comptime X: int = new C().a; let C = class (export let a: int = X;);", "cyclic declaration of 'X'"),
        ("let C = class (export let a: int = X;); comptime X: int = new C().a;", "cyclic declaration of 'a'"),
        ("let C = class (export let a: int = 5; let b: int = comptime new C().a;);", "cyclic declaration of 'b'"),
    ]:
        assert "E0309" in reject(source, message), source
    # An initializer that traps stops the build, although nothing reads the
    # field it was for.
    trap = "let C = class (export let a: int; let b: int = 9 / zero(); export const init = func() { a = 1; };);"
    zero = ".Pure const zero = func() -> int => 0;"
    for order in ([trap, zero, "comptime X: int = new C().a;"], ["comptime X: int = new C().a;", trap, zero]):
        assert "E1502" in reject(" ".join(order), "division by zero"), order

    # Limits: unrolled size (E1503), tuple projection (E1505), int64 array
    # lengths (E1506), and a stack printed with its middle elided.
    reject("const f = func() -> int { let t = 0; comptime for (let i in 0 .. 20000) { t = t + i; t = t - 1; } "
           "return t; };", "comptime for unrolls more than 100000")
    reject('const t = (1, "a"); const f = func() -> int => t.(2);', "tuple index 2 is out of range for a tuple of 2")
    reject("const f = func<comptime N: int64>(x: int[N]) -> int => 1;", "declared int64")
    failure = reject("comptime r = func(n: int) -> int => if (n == 0) 0 else r(n - 1) + 1; comptime X = r(5000);",
                     "E1503")
    assert "more frames of the evaluation stack are not shown" in failure, failure
    assert failure.count("while evaluating r") <= 8, failure

    # E1500's fix for exported and static bindings.
    for source, fixed in [
        ("comptime Size = 4; .Pure const sq = func(x: int) -> int => x * x; export const R = sq(Size); "
         "comptime T = R + 1;", "export comptime R"),
        ("comptime Size = 4; .Pure const sq = func(x: int) -> int => x * x; "
         "const A = class (export static const R = sq(Size);); comptime T = A.R + 1;", "export comptime R"),
    ]:
        reject(source, "declare this binding comptime")
        run("check", root / "check.nra", "--fix")
        assert fixed in (root / "check.nra").read_text(), (root / "check.nra").read_text()
        run("check", root / "check.nra")

    # Compile-time specializations share generic specialization's instance
    # limit (E0808).
    calls = "".join(f"    t = t + f({i});\n" for i in range(4090))
    probes = "".join(f"    let _ = g({value});\n" for value in ['1', '"a"', "1.5", "true", "(1, 2)", "2 as int8",
                                                             "3 as uint8", "4 as int64"])
    reject("const f = func(comptime n: int) -> int => n;\nconst g = func<T>(x: T) -> T => x;\n"
           "const Sum = func() -> int {\n    let t = 0;\n" + calls + probes + "    return t;\n};", "E0808")
