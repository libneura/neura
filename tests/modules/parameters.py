"""Module parameters, linked specialization, handle dispatch and family scope."""

from pathlib import Path
import struct
import subprocess
import sys
import tempfile


compiler = Path(sys.argv[1]).resolve()
fixtures = Path(__file__).resolve().parent


def invoke(*arguments, rejected=False):
    result = subprocess.run([compiler, *arguments], text=True, capture_output=True, timeout=90)
    if result.returncode != (1 if rejected else 0):
        raise AssertionError(f"{arguments}: {result.returncode}\n{result.stdout}\n{result.stderr}")
    return result.stderr if rejected else result.stdout


def reject(root, name, source, code, reason):
    file = root / f"{name}.nra"
    file.write_text(source, encoding="utf-8")
    message = invoke("check", "--error-format=short", file, rejected=True)
    if f"error[{code}]" not in message or reason not in message:
        raise AssertionError(message)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    for name, expected in [("parameters", "8"), ("handles", "9 16"), ("families", "2 1 2")]:
        artifact = root / f"{name}.nir"
        invoke("emit-ir", "--no-optimize", fixtures / f"{name}.nra", "-o", artifact)
        if artifact.read_bytes()[:8] != b"NEIR\x01\x00\x19\x00":
            raise AssertionError(f"{name} needs NeuraIR 1.25")
        image = root / f"{name}.nvr"
        invoke("build", artifact, "-o", image)
        for _ in range(2):
            output = invoke("run", image).strip()
            if output != expected:
                raise AssertionError(f"{name} returned {output!r}, expected {expected!r}")

    # Project a required type and read inherited values through a
    # single provider, including its folded compile-time member.
    values = root / "values.nra"
    values.write_text("""import Std.Program as program;
import Std.Io.Console as console;
let Book = module (
    export const Piece: type;
    export const Limit: int;
    export comptime Size: int;
    export let make = func() -> Piece;
    export let cost = func(piece: Piece) -> int;
    export let total = func() -> int => Limit + Size;
);
const Chess = module:Book (
    .Opaque
    export const Piece = int;
    export const Limit = 13;
    export comptime Size = 8 * 8;
    export const make = func() -> Piece => 7;
    export const cost = func(piece: Piece) -> int => piece + 1;
);
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last piece: Chess.Piece = Chess.make();
        console.println("{} {}", Chess.cost(piece), Chess.total());
        return program.ExitCode.Ok;
    };
);
""", encoding="utf-8")
    invoke("build", values, "-o", root / "values.nvr")
    assert invoke("run", root / "values.nvr").strip() == "8 77"

    # A common generic imported in two files, then the same generic and
    # provider built independently and imported through their artifacts.
    base = """
let Base = module (
    export const Item: type;
    export let make = func() -> Item;
    export let use = func(item: Item) -> int;
);
"""
    (root / "base.nra").write_text(base, encoding="utf-8")
    (root / "provider.nra").write_text("""
import Base as base;
const Provider = module:base (
    export const Item = int;
    export const make = func() -> Item => 12;
    export const use = func(item: Item) -> int => item * 2;
);
""", encoding="utf-8")
    (root / "opening.nra").write_text("""
import Base as base;
const Opening = module<R: base> (
    export const compute = func() -> int => R.use(R.make());
);
""", encoding="utf-8")
    for module in ("A", "B"):
        (root / f"{module.lower()}.nra").write_text(f"""
import Provider as P;
import Opening as O;
let {module} = module (
    export let run = func() -> int => O<P>.compute();
);
""", encoding="utf-8")
    app = root / "app.nra"
    app.write_text("""
import A as a;
import B as b;
last result = a.run() + b.run();
""", encoding="utf-8")
    if invoke("emit-ir", app).count('module "Opening<Provider>"') != 1:
        raise AssertionError("expected a single shared module specialization")
    for name in ("provider", "opening"):
        invoke("emit-ir", root / f"{name}.nra", "-o", root / f"{name}.nir")
    app.write_text("""
import "opening.nir".Opening as O;
import "provider.nir".Provider as P;
last result = O<P>.compute();
""", encoding="utf-8")
    if invoke("emit-ir", app).count('module "Opening<Provider>"') != 1:
        raise AssertionError("expected a specialization of the imported module")

    # Resolve a provider declared below its use. Forward the module
    # argument and return it in a context that expects a handle.
    forward = root / "forward.nra"
    forward.write_text(base + """
const as_handle = func<R: Base>() -> module<Base> => R;
const relay = func<R: Base>() -> module<Base> => as_handle<R>();
const get = func<R: Base>() -> R.Item => R.make();
last h = relay<Later>();
last item: int = get<Later>();
const Later = module:Base (
    export const Item = int;
    export const make = func() -> Item => 21;
    export const use = func(item: Item) -> int => item;
);
""", encoding="utf-8")
    invoke("check", forward)

    reject(root, "state", base + "let Bad = module<R: Base> ( let n = 1; );",
           "E0404", "mutable state")
    reject(root, "startup", base + "let Bad = module<R: Base> ( static scope {} );",
           "E0218", "startup block")
    # A parameterized module holds no state and runs no startup work, so a
    # const binding must be a pure constant of a deeply immutable type.
    effects = "import Std.Io.Console as console;\n" + base + """
const note = func(text: string) -> int { console.print_line(text); return 0; };
const Counter = class ( export let n = 0; );
"""
    reject(root, "effectful", effects + "const Bad = module<R: Base> ( const started = note(\"S\"); );",
           "E0404", "it calls 'note', which is not pure")
    reject(root, "instance", effects + "const Bad = module<R: Base> ( const box = new Counter(); );",
           "E0404", "'box' holds a class instance")
    reject(root, "collection", effects + "const Bad = module<R: Base> ( const items: List<int> = new; );",
           "E0404", "'items' is not deeply immutable")
    reject(root, "provider_call", effects + "const Bad = module<R: Base> ( const first = R.make(); );",
           "E0404", "which may not be pure")
    constants = root / "constants.nra"
    constants.write_text("import Std.Io.Console as console;\nimport Std.Program as program;\n" + base + """
const twice = func(value: int) -> int => value * 2;
const Light = enum (Red, Green);
const Constants = module<R: Base> (
    const answer = twice(21);
    const label = "n" + answer.to_string();
    const pair = (answer, true);
    const names = table (Light.Red => "stop", Light.Green => "go");
    comptime Size = 4;
    export const show = func() -> string => label + names[Light.Green] + (pair[0] + Size).to_string();
);
const Seven = module:Base (
    export const Item = int;
    export const make = func() -> Item => 7;
    export const use = func(item: Item) -> int => item;
);
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(Constants<Seven>.show());
        return program.ExitCode.Ok;
    };
);
""", encoding="utf-8")
    invoke("build", constants, "-o", root / "constants.nvr")
    if invoke("run", root / "constants.nvr").strip() != "n42go46":
        raise AssertionError("pure constants of a parameterized module")
    reject(root, "abstract", base + "last bad: module<Base> = Base;",
           "E0434", "incomplete module")
    reject(root, "bound", base + """
const Other = module ();
const take = func<R: Base>() -> int => R.use(R.make());
last bad = take<Other>();
""", "E0418", "does not satisfy")
    reject(root, "argument", base + """
const take = func<R: Base>() -> int => R.use(R.make());
last bad = take<Base>();
""", "E0434", "incomplete module")
    scope = base + """
const take = func(selected: module<Base>) -> int {
    last left = selected;
    last right = selected;
"""
    reject(root, "different", scope + "return left.use(right.make()); };", "E0403", "left.Item")
    reject(root, "mutable", scope + "return left.use(selected.make()); };", "E0421", "'last'")
    reject(root, "escape", scope + "return left.make(); };", "E0605", "cannot leave")
    reject(root, "capture", base + """
const capture = func(selected: module<Base>) -> func() -> int {
    last left = selected;
    last item = left.make();
    return new func() -> int {
        last _ = item;
        return 0;
    };
};
""", "E0605", "cannot leave")
    reject(root, "capture_alias", base + """
const take = func(selected: module<Base>) -> func() -> int {
    last left = selected;
    last item = left.make();
    last captured = new func() -> int => left.use(item);
    last alias = captured;
    return alias;
};
""", "E0605", "cannot leave")

    # A variant's public signature keeps opaque identities across both
    # construction and pattern matching, also when linking another file.
    wrapped = root / "wrapped.nra"
    wrapped.write_text("""export let Wrapped = module (
    .Opaque
    export const Token = uint32;
    export const Wrap = enum (Value(Token), Empty);
    export const make = func() -> Token => 7;
    export const decode = func(raw: Token) -> uint32 => raw;
);
""", encoding="utf-8")
    invoke("emit-ir", wrapped, "-o", root / "wrapped.nir")
    reject(root, "wrapped_raw", 'import "wrapped.nir" as M; last x = M.Wrap.Value(8u32);',
           "E0403", "Wrapped.Token")
    positive = root / "positive.nra"
    positive.write_text('''
import "wrapped.nir" as M;
last x = M.Wrap.Value(M.make());
last result = match (x) {
    M.Wrap.Value(token) => M.decode(token),
    M.Wrap.Empty => 0u32,
};
''', encoding="utf-8")
    invoke("check", positive)

    # Only the trusted SDK intrinsic selects a certified archive by contract.
    for argument in ("bool", "module<Ordinary>"):
        reject(root, "invalid_injection", f'''
import Std.Modules as modules;
let Ordinary = module ();
last answer = modules.inject<{argument}>(new, 1000);
''', "E0418", "an .Injectable contract")
    positive.write_text('''
let Modules = module (
    export let inject = func<T>(value: T) -> T => value;
);
last selected = Modules.inject<bool>(true);
''', encoding="utf-8")
    invoke("check", positive)

    # Change one field at a time in a well-formed NeuraIR 1.25 file.
    # No malformed reference may reach specialization or recurse through
    # the imported module graph.
    metadata = root / "metadata.nra"
    metadata.write_text("""let Req = module (
    export const Item: type;
    export let make = func() -> Item;
);
let Incomplete = module:Req ();
const Real = module:Req (
    .Opaque
    export const Item = uint32;
    export const make = func() -> Item => 1;
);
const Shadow = module:Req (
    .Opaque
    export const Item = uint32;
    export const make = func() -> Item => 2;
);
const transform = func<R: Req>() -> R.Item => R.make();
last actual: module<Req> = Real;
last count = transform<Real>();
""", encoding="utf-8")
    artifact = root / "metadata.nir"
    invoke("emit-ir", metadata, "-o", artifact)
    data = artifact.read_bytes()

    def tagged(kind, word):
        return struct.pack("<BI", kind, len(word)) + word.encode()

    def corrupt(offset, replacement, error):
        damaged = root / "damaged.nir"
        damaged.write_bytes(data[:offset] + replacement + data[offset + len(replacement):])
        message = invoke("emit-ir", damaged, rejected=True)
        if "E0899" not in message or error not in message:
            raise AssertionError(message)

    # After the name come a 36-byte span, owner, base, override and
    # the symbol's type. The type repeats the declaration's name and id.
    declaration = tagged(1, "Incomplete")
    nominal = tagged(9, "Incomplete")
    base_link = data.index(declaration) + len(declaration) + 36 + 4
    symbol_offset = base_link + 8 + len(nominal)
    incomplete = data[symbol_offset:symbol_offset + 4]
    corrupt(base_link, incomplete, "cyclic inheritance")
    # The flags follow symbol id, three zero counts and the bound marker.
    corrupt(symbol_offset + 17, bytes([2]), "unfulfilled requirements")
    requirement = struct.pack("<HBB", 35, 0, 1)
    corrupt(data.index(requirement) + 3, bytes([0]), "invalid module requirement")
    handle = tagged(17, "module<Req>")
    corrupt(data.index(handle) + len(handle), bytes([255]) * 4, "module handle")
    projection = tagged(8, "R.Item")
    corrupt(data.index(projection) + len(projection), incomplete, "associated type")
    public_alias = struct.pack("<HB", 36, 5) + tagged(8, "Item")
    corrupt(data.index(public_alias) + len(public_alias), incomplete, "type parameter")
    # Even another alias with an identical spelling and representation
    # cannot stand in for the provider's declared associated type.
    real = data.index(public_alias) + len(public_alias)
    shadow = data.index(public_alias, real) + len(public_alias)
    corrupt(real, data[shadow:shadow + 4], "does not match")
