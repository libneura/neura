"""Compile-time evaluation, specialization and materialization through the public tools."""
from pathlib import Path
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
    export override let main = func(args: string[]) -> program.ExitCode {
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
    assert nir.read_bytes()[6:8] == bytes([25, 0])
    assert b"schema.txt" not in nir.read_bytes()
    outdated = root / "old.nir"
    data = bytearray(nir.read_bytes())
    data[6] = 24
    outdated.write_bytes(data)
    run("emit-ir", outdated, success=False)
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
    export let first = func(data: Item[Width]) -> Item => data[0];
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
                                """console.print_line($"{Bytes.first([42, 0])} {Bytes.label(false)}");
        console.print_line($"{Pages[Page.Part(9)]} {Pages[Page.Info]} {Hues[Hue.Red]} {Blue}");"""))
    images(provider, "42 no\npart default red blue\n")
    reject('import "contract.nir" as Base; const Empty = module:Base ();', "Width, Item, Labels")
    reject('import "contract.nir" as Base; const Bad = module:Base (export const Width = 1; '
           'export const Item = int; export const Labels = table (true => "x", false => "y"););',
           "does not satisfy module requirement")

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
const table = func(x: int) -> int => x + 1;
const below = func(table: int) -> bool => table < 4;
const Result = below(table(1));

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
        ("const T = table (true => 1);", "missing table keys"),
        ("const T = table (false => 1, false => 2);", "duplicate table key"),
        ("const T = table (false => 1, true => 2, _ => 3);", "unreachable default"),
        ("const T = table (true => 1, false => 2); const f = func() { T[true] = 3; };", "immutable table"),
        ("const T = table (true => 1, false => 2); const f = func() { T.append(3); };", "lookup only"),
        ("const R = record (let x: int); const T = table (true => R(1), false => R(2)); "
         "const f = func() { T[true].x = 4; };", "immutable table"),
        ("comptime X: any = 1; const Y = X;", "E1504"),
        ("import Std.Reflect.Type.TypeDescriptor as t; const R = record (x: int); "
         "comptime D = t.of<R>(); const Leak = D.fields;", "E1504"),
        ("const f = func(comptime n: int) { comptime if (n == 0) {} else { let x: Missing; } }; "
         "const g = func() { f(0); };", "unknown name"),
        ("const T = table (true => 1, false => 2); const f = func() { T[true] += 3; };", "immutable table"),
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
