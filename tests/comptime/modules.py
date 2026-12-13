"""Compile-time evaluation together with module interfaces and finite tables.

Each case combines the two features: a table bound with comptime and looked up
in both stages, comptime requirements of an open module, templates inside a
module and a parameterized module, compile-time reflection that must not see
an opaque type's representation, the NeuraIR revision of each feature, and a
compile-time call of a function under .MaxSteps.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

neura = Path(sys.argv[1]).resolve()


def run(*args, success=True):
    result = subprocess.run([neura, *args], text=True, capture_output=True, timeout=180, cwd=root)
    assert (result.returncode == 0 if success else result.returncode > 0), (args, result)
    return result


def write(text, name="check.nra"):
    path = root / name
    path.write_text(text + "\n", encoding="utf-8")
    return path


def images(source, expected):
    # Optimized and unoptimized images print the same thing.
    for flags in [(), ("--no-optimize",)]:
        image = root / "main.nvr"
        run("build", source, "-o", image, *flags)
        actual = run("run", image).stdout
        assert actual == expected, (source, flags, actual)


def reject(source, *messages):
    errors = run("check", write(source), success=False).stderr
    for message in messages:
        assert message in errors, (source, message, errors)
    assert "check.nra:" in errors and "E0899" not in errors, errors


def program(declarations, line):
    return """import Std.Io.Console as console;
import Std.Program as program;
%s
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(%s);
        return program.ExitCode.Ok;
    };
);""" % (declarations, line)


def minor(path):
    return path.read_bytes()[6]


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)

    # A table bound with comptime is the integration's inline table. A
    # lookup at compile time and the same lookups at run time agree, with
    # an enum key, a payload enum key, a wildcard and a bool key.
    images(write(program("""const Light = enum (Red, Amber, Green);
const Page = enum (Home, Part(int), Info);
comptime Names = table (Light.Red => "stop", Light.Amber => "wait", _ => "go");
comptime Pages = table<Page, int> (Page.Part => 2, _ => 9);
comptime Flags = table (true => 1, false => 0);
comptime Early = Names[Light.Green] + Names[Light.Red] + $"{Pages[Page.Part(5)]}{Flags[true]}";
const late = func(light: Light, page: Page, flag: bool) -> string =>
    Names[light] + Names[Light.Red] + $"{Pages[page]}{Flags[flag]}";""",
                         '$"{Early} {late(Light.Green, Page.Part(1), true)} {Names[Light.Amber]} {Pages[Page.Info]}"'),
                 "tables.nra"),
           "gostop21 gostop21 wait 9\n")
    # The table rules are the module-interfaces ones, also at compile time.
    reject("comptime T = table (true => 1);", "E0410", "non-exhaustive table, missing false")
    reject("comptime T = table (true => 1, false => 2); comptime U = T == T;", "E0413")

    # A comptime requirement: a provider fulfils it with a comptime binding,
    # an inherited default reads the provider's value at run time, and code
    # outside reads it at compile time.
    contract = """let Sizes = module (
    export comptime Block: int;
    export let blocks = func(bytes: int) -> int => (bytes + Block - 1) / Block;
);
"""
    images(write(program(contract + """const Small = module:Sizes (export comptime Block = 4 * 4;);
comptime Twice = Small.Block * 2;""", '$"{Small.blocks(33)} {Twice}"'), "sizes.nra"), "3 32\n")
    reject(contract + "const Plain = module:Sizes (export const Block = 16;);",
           "E0502", "expected the same binding kind as the module requirement")
    reject("let Values = module (export const Block: int;); const Early = module:Values (export comptime Block = 16;);",
           "E0502", "expected the same binding kind as the module requirement")
    reject(contract + "const Failing = module:Sizes (export comptime Block = 1 / 0;);", "E1502", "division by zero")
    # Only a provider has the value, so the open module cannot use it in a
    # compile-time context such as an array length.
    reject("let Open = module (export comptime Width: int; export let first = func(data: int[Width]) -> int => data[0];);",
           "E1500", "'Width' is a comptime requirement")
    reject("let Typed = module (export comptime Item: type;);", "E0404", "an associated type requires a const binding")

    # Templates, functions with a comptime parameter, inside a module and
    # inside a parameterized module: the template check's throwaway copy
    # trips no module rule, and each specialization runs.
    images(write(program("""const Shift = module (
    .Pure
    export const scale = func(comptime factor: int, value: int) -> int {
        comptime if (factor == 0) { return 0; } else { return value * factor; }
    };
);
let Rule = module (
    export const Item: type;
    export let make = func() -> Item;
);
const Seven = module:Rule (
    export const Item = int;
    export const make = func() -> Item => 7;
);
const Scaled = module<R: Rule> (
    comptime Base = 10;
    .Pure
    export const times = func(comptime factor: int, value: int) -> int => value * factor + Base;
    export const made = func() -> R.Item => R.make();
);""", '$"{Shift.scale(3, 5)} {Shift.scale(0, 5)} {Scaled<Seven>.times(4, 5)} {Scaled<Seven>.made()}"'),
                 "templates.nra"),
           "15 0 30 7\n")

    # Compile-time reflection on an opaque type: allowed inside its module,
    # refused outside it exactly as at run time (E0403), and a type match
    # outside does not see the representation.
    opaque = """import Std.Reflect.Type.TypeDescriptor as types;
let Rule = module (export const Piece: type; .Pure export let make = func() -> Piece;);
const Chess = module:Rule (
    .Opaque
    export const Piece = int;
    .Pure
    export const make = func() -> Piece => 7;
    .Pure
    export const inside = func() -> string => types.of<Piece>().name;
    export const kind = func() -> string => comptime match (Piece) { int => "int", _ => "hidden", };
);
"""
    images(write(program(opaque + """comptime Inside = Chess.inside();
comptime Outside = comptime match (Chess.Piece) { int => "int", _ => "hidden", };
comptime Held: type = Chess.Piece;
comptime Copied: type = Held;
comptime ThroughValue = comptime match (Copied) { int => "int", _ => "hidden", };
.Pure
const kind = func<T>() -> string => comptime match (T) { int => "int", _ => "hidden", };
comptime ThroughGeneric = kind<Chess.Piece>();""",
                         '$"{Inside} {Outside} {ThroughValue} {ThroughGeneric} {Chess.kind()}"'), "opaque.nra"),
           "int32 hidden hidden hidden int\n")
    # A type value holding the opaque type is refused as the type itself is.
    reject(opaque + "comptime Held: type = Chess.Piece; comptime Name = types.of<Held>().name;",
           "E0403", "cannot be a type argument of 'of' outside its module")
    reject(opaque + "comptime Name = types.of<Chess.Piece>().name;",
           "E0403", "cannot be a type argument of 'of' outside its module")
    reject(opaque + "const describe = func<T>() -> string => types.of<T>().name; comptime D = describe<Chess.Piece>();",
           "E0403", "outside its module")
    reject(opaque + 'comptime P = Chess.make(); comptime Text = $"{P}";',
           "E0403", "cannot be converted to text outside its module")

    # The writer emits the lowest revision that expresses a file: module
    # features alone are NeuraIR 1.25 (a comptime requirement included, whose
    # mark is module metadata), a comptime value 1.26. Both read back.
    write("export let Sizes = module (\n    export const Block: int;\n"
          "    export let blocks = func(bytes: int) -> int => (bytes + Block - 1) / Block;\n);", "plain.nra")
    write(contract.replace("let Sizes", "export let Sizes"), "required.nra")
    write("export let Values = module (\n    export comptime Answer = 6 * 7;\n);", "values.nra")
    for name, expected in [("plain", 25), ("required", 25), ("values", 26)]:
        run("emit-ir", root / f"{name}.nra", "-o", root / f"{name}.nir")
        assert minor(root / f"{name}.nir") == expected, (name, minor(root / f"{name}.nir"))
    images(write("""import Std.Io.Console as console;
import Std.Program as program;
import "plain.nir" as plain;
import "required.nir" as required;
import "values.nir" as values;
const A = module:plain (export const Block = 8;);
const B = module:required (export comptime Block = 16;);
comptime Twice = values.Answer * 2;
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line($"{A.blocks(17)} {B.blocks(17)} {Twice}");
        return program.ExitCode.Ok;
    };
);""", "linked.nra"), "3 2 84\n")
    reject('import "required.nir" as required; const C = module:required (export const Block = 16;);',
           "E0502", "expected the same binding kind as the module requirement")

    # A function under .MaxSteps is not run at compile time, directly or
    # through another call: its limit counts machine steps of the image,
    # which the evaluator does not (Comptime.md, What runs at compile time).
    limited = """.[Pure, MaxSteps(steps: 1000)]
const limited = func(x: int) -> int => x + 1;
.Pure
const caller = func(x: int) -> int => limited(x) * 2;
"""
    reject(limited + "comptime Direct = limited(3);", "E1501", "runs under .MaxSteps(steps: 1000)")
    reject(limited + "comptime Indirect = caller(3);", "E1501", "while evaluating limited")
    images(write(program(limited, '$"{caller(3)}"'), "limited.nra"), "8\n")
    # Also when the limited function is a provider's fulfilment, reached by
    # the open module's default through the module receiver.
    reject("""let Stepper = module (
    .Pure
    export let step = func(x: int) -> int;
    .Pure
    export let twice = func(x: int) -> int => step(x) * 2;
);
const Bounded = module:Stepper (
    .[Pure, MaxSteps(steps: 100)]
    export const step = func(x: int) -> int => x + 1;
);
comptime Dispatched = Bounded.twice(1);""", "E1501", "'step' runs under .MaxSteps(steps: 100)", "while evaluating twice")

print("comptime modules: ok")
