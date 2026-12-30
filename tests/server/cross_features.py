"""Rules where full-stack applications meet module interfaces and compile-time evaluation.

Each case is checked through the public `neura check`, `emit-ir` and `build` commands against a copy of
examples/server/checked-parts, whose migrations type the SQL islands."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

PRELUDE = """import Std.Data.Sql as sql;
import Std.App as app;
import * from Std.Core.Result;
import * from Std.Core.Unit;
"""


def run(*command, fails=""):
    result = subprocess.run([str(part) for part in command], capture_output=True, encoding="utf-8", timeout=180)
    output = result.stdout + result.stderr
    if fails:
        assert result.returncode != 0 and f"[{fails}]" in output, (command, output)
    else:
        assert result.returncode == 0, (command, output)
    return output


class Probes:
    def __init__(self, neura, app):
        self.neura, self.app, self.count = neura, app, 0

    def write(self, text, prelude=PRELUDE):
        self.count += 1
        path = self.app / f"probe{self.count}.nra"
        path.write_text(prelude + text + "\n", encoding="utf-8")
        return path

    def accept(self, text, *flags, prelude=PRELUDE):
        path = self.write(text, prelude)
        run(self.neura, "check", *flags, path)
        return path

    def reject(self, text, code, message, *flags, prelude=PRELUDE):
        path = self.write(text, prelude)
        output = run(self.neura, "check", *flags, path, fails=code)
        assert message in output and f"{path.name}:" in output, (text, message, output)
        return output


OPAQUE = """const Tokens = module (
    .Opaque
    export const Token = int64;
    export const make = func(value: int64) -> Token => value;
    export const number = func(token: Token) -> int64 => token;
);
"""


def opaque(p):
    """An opaque value never crosses a generated encoding: an endpoint's wire schema, a SQL row or parameter,
    a route parameter or Std.Reflect. The generated code would read and write the representation and publish
    it beyond the program, so the rule (E0403) holds inside the declaring module too; the module exports a
    conversion instead."""
    crossing = "cannot cross an endpoint's wire schema"
    p.reject(OPAQUE + """.Server("/api")
export const Api = module (
    .[Endpoint("GET /token"), Public]
    export const token = func() -> Result<Tokens.Token> => Result<Tokens.Token>.Ok(Tokens.make(1));
);""", "E0403", crossing)
    p.reject(OPAQUE + """.Server("/api")
export const Api = module (
    .[Endpoint("POST /token"), Public]
    export const token = func(value: Tokens.Token) -> Result<int64> => Result<int64>.Ok(1);
);""", "E0403", crossing)
    # Through a record field, and inside the alias's own module.
    p.reject(OPAQUE + """const Wrapped = record (id: int64, token: Tokens.Token);
.Server("/api")
export const Api = module (
    .[Endpoint("POST /wrapped"), Public]
    export const wrapped = func(value: Wrapped) -> Result<int64> => Result<int64>.Ok(value.id);
);""", "E0403", crossing)
    p.reject(""".Server("/api")
export const Api = module (
    .Opaque
    export const Token = int64;
    .[Endpoint("POST /token"), Public]
    export const token = func(value: Token) -> Result<Token> => Result<Token>.Ok(value);
);""", "E0403", crossing)
    # The exported conversion crosses.
    p.accept(OPAQUE + """.Server("/api")
export const Api = module (
    .[Endpoint("GET /token/{value}"), Public]
    export const token = func(value: int64) -> Result<int64> => Result<int64>.Ok(Tokens.number(Tokens.make(value)));
);""")
    codes = """const Codes = module (
    .Opaque
    export const Code = string;
    export const make = func(text: string) -> Code => text;
"""
    p.reject(codes + """);
const Row = record (id: int64, code: Codes.Code);
const rows = func(pool: sql.Pool) -> Result<Row> => sql<Row>(pool) { SELECT id, code FROM parts };""",
             "E0403", "cannot be read from a SQL row")
    p.reject(codes + """    const Row = record (id: int64, code: Code);
    export const rows = func(pool: sql.Pool) -> Result<int64> =>
        match (sql<Row>(pool) { SELECT id, code FROM parts }) {
            Result.Ok(row) => Result<int64>.Ok(row.id),
            Result.Err(error) => Result<int64>.Err(error),
        };
);""", "E0403", "cannot be read from a SQL row")
    p.reject(codes + """);
const find = func(pool: sql.Pool, code: Codes.Code) -> Result<int64?> =>
    sql<int64?>(pool) { SELECT id FROM parts WHERE code = {code} };""", "E0403", "cannot be a SQL parameter")
    # Inside its module the representation is visible, and the parameter is
    # the module's own string.
    p.accept(codes + """    export const find = func(pool: sql.Pool, code: Code) -> Result<int64?> =>
        sql<int64?>(pool) { SELECT id FROM parts WHERE code = {code} };
);""")
    p.reject("""const Ids = module (
    .Opaque
    export const Id = int64;
);
const Page = enum (Home, Item { id: Ids.Id });
.Route
const Pages = table<Page, string> (Page.Home => "/", Page.Item => "/item/{id}");""",
             "E0403", "cannot be a route parameter", "--app-target=web")
    reflect = """import Std.Reflect.Codec.JsonBridge as bridge;
import Std.Reflect.Dynamic.Variant as variants;
""" + OPAQUE + """const Holder = class (
    export let token: Tokens.Token;
    export const init = func(value: Tokens.Token) {
        token = value;
    };
);
"""
    p.reject(reflect + "const text = func(item: Holder) -> string => bridge.encode(variants.of(item));",
             "E0403", "cannot be reflected through 'of'")
    p.reject(reflect + "const back = func(text: string) -> Holder => bridge.decode_as<Holder>(text);",
             "E0403", "cannot be reflected through")
    p.reject(reflect + "const direct = func(token: Tokens.Token) -> variants.Variant => variants.of(token);",
             "E0403", "cannot be a type argument of 'of'")
    # Sessions and the request context carry strings the application chose:
    # an opaque value is not one outside its module.
    p.reject(OPAQUE + """.Server("/api")
export const Api = module (
    .[Endpoint("POST /in"), Public]
    export const enter = func(context: app.RequestContext) -> Result<Unit> =>
        context.login("staff", Tokens.make(1));
);""", "E0403", "expected string")


def imported_opaque(p):
    """An opaque alias read from a compiled .nir module keeps its identity in the importing compilation
    (module.public_type), so every crossing of a generated encoding is refused exactly as for a source
    import."""
    (p.app / "tokens.nra").write_text("""export const Tokens = module (
    .Opaque
    export const Token = int64;
    export const Pair = record (id: int64, token: Token);
    export const Page = enum (Home, Item { id: Token });
    export const make = func(value: int64) -> Token => value;
    export const pair = func(value: int64) -> Pair => Pair(id: value, token: value);
);
""", encoding="utf-8")
    run(p.neura, "emit-ir", p.app / "tokens.nra", "-o", p.app / "tokens.nir")
    prelude = 'import "tokens.nir" as t;\n' + PRELUDE
    crossing = "cannot cross an endpoint's wire schema"
    p.reject(""".Server("/api")
export const Api = module (
    .[Endpoint("GET /token"), Public]
    export const token = func() -> Result<t.Token> => Result<t.Token>.Ok(t.make(1));
);""", "E0403", crossing, prelude=prelude)
    p.reject("""const Wrapped = record (id: int64, token: t.Token);
.Server("/api")
export const Api = module (
    .[Endpoint("GET /wrapped"), Public]
    export const wrapped = func() -> Result<Wrapped> => Result<Wrapped>.Ok(Wrapped(id: 1, token: t.make(1)));
);""", "E0403", crossing, prelude=prelude)
    # A record the compiled module declares holds the opaque field too.
    p.reject(""".Server("/api")
export const Api = module (
    .[Endpoint("GET /pair"), Public]
    export const pair = func() -> Result<t.Pair> => Result<t.Pair>.Ok(t.pair(1));
);""", "E0403", crossing, prelude=prelude)
    p.reject("""const find = func(pool: sql.Pool, token: t.Token) -> Result<int64?> =>
    sql<int64?>(pool) { SELECT id FROM parts WHERE id = {token} };""", "E0403", "cannot be a SQL parameter",
             prelude=prelude)
    p.reject("""const Row = record (id: t.Token, code: string);
const rows = func(pool: sql.Pool) -> Result<Row> => sql<Row>(pool) { SELECT id, code FROM parts };""",
             "E0403", "cannot be read from a SQL row", prelude=prelude)
    p.reject("""const Page = enum (Home, Item { id: t.Token });
.Route
const Pages = table<Page, string> (Page.Home => "/", Page.Item => "/item/{id}");""",
             "E0403", "cannot be a route parameter", "--app-target=web", prelude=prelude)
    # An enum the compiled module declares keeps its opaque payload (module.public_payload).
    p.reject(""".Route
const Pages = table<t.Page, string> (t.Page.Home => "/", t.Page.Item => "/item/{id}");""",
             "E0403", "cannot be a route parameter", "--app-target=web", prelude=prelude)
    p.reject("""import Std.Reflect.Codec.JsonBridge as bridge;
import Std.Reflect.Dynamic.Variant as variants;
const Holder = class (
    export let token: t.Token;
    export const init = func(value: t.Token) {
        token = value;
    };
);
const text = func(item: Holder) -> string => bridge.encode(variants.of(item));""",
             "E0403", "cannot be reflected through 'of'", prelude=prelude)
    p.reject("""import Std.Encoding.Json as json;
let J = derive json.Codec<t.Pair>;""", "E0403", "cannot be encoded by Json.Codec", prelude=prelude)
    p.reject('last text = $"{t.make(1)}";', "E0403", "cannot be converted to text", prelude=prelude)
    p.reject("last boxed: any = t.make(1);", "E0403", "cannot be boxed in an 'any'", prelude=prelude)
    p.reject("last same = t.make(1) == t.make(2);", "E0403", "no binary operations", prelude=prelude)
    # The server build path refuses it as `check` does.
    path = p.write(""".Server("/api")
export const Api = module (
    .[Endpoint("GET /token"), Public]
    export const token = func() -> Result<t.Token> => Result<t.Token>.Ok(t.make(1));
);""", prelude)
    output = run(p.neura, "build", "--app-target=server", path, "-o", p.app / "opaque.nvr", fails="E0403")
    assert crossing in output, output


def query_writes(p):
    """A read-only endpoint (GET or HEAD) reaches a SQL write through a module parameter, a module handle or a
    handle of an injected contract: each call reaches every linked provider of the requirement (E1043)."""
    contract = """let Rule = module (
    export let apply = func(pool: sql.Pool) -> Result<int64>;
);
const Deleting = module:Rule (
    export const apply = func(pool: sql.Pool) -> Result<int64> => sql(pool) { DELETE FROM parts };
);
"""
    for declaration, call in [
        ("const Runner = module<R: Rule> (\n    export const run = func(pool: sql.Pool) -> Result<int64> => "
         "R.apply(pool);\n);\n", "Runner<Deleting>.run(context.sql_pool(\"main\")?)"),
        ("const pick = func() -> module<Rule> => Deleting;\n", "pick().apply(context.sql_pool(\"main\")?)"),
    ]:
        p.reject(contract + declaration + """.Server("/api")
export const Main = module (
    .[Endpoint("GET /"), Public]
    export const read = func(context: app.RequestContext) -> Result<int64> => """ + call + """;
);""", "E1043", "can write")
    p.reject("""import Std.Modules as modules;
.Injectable(id: "rule@1")
let Rule = module (
    export let apply = func(pool: sql.Pool) -> Result<int64>;
);
const Deleting = module:Rule (
    export const apply = func(pool: sql.Pool) -> Result<int64> => sql(pool) { DELETE FROM parts };
);
.Server("/api")
export const Main = module (
    .[Endpoint("GET /"), Public]
    export const read = func(context: app.RequestContext) -> Result<int64> =>
        match (modules.inject<module<Rule>>(new List<uint8>(), 100)) {
            modules.Injection.Ok(handle) => handle.apply(context.sql_pool("main")?),
            _ => Result<int64>.Ok(0),
        };
);""", "E1043", "can write")
    # The same calls are allowed from an action.
    p.accept(contract + """const Runner = module<R: Rule> (
    export const run = func(pool: sql.Pool) -> Result<int64> => R.apply(pool);
);
.Server("/api")
export const Main = module (
    .[Endpoint("POST /"), Public]
    export const clear = func(context: app.RequestContext) -> Result<int64> =>
        Runner<Deleting>.run(context.sql_pool("main")?);
);""")


def compile_time(p):
    """Server features never run at compile time (E1501): a SQL island, an endpoint call (a request to the
    server on a client target, so on every target), the request context, a session change, a host call. A
    compile-time value is an ordinary run-time constant in an endpoint and a SQL hole, and the discarded
    declaration check of a function template registers no endpoint or route."""
    p.reject("comptime count = func(pool: sql.Pool) -> Result<int64> => "
             "sql<int64>(pool) { SELECT count(*) FROM parts };", "E1501", "comptime function must be pure")
    p.reject("""import Std.Io.Console as console;
comptime shown = func() -> int64 {
    console.print_line("x");
    return 1;
};
comptime Value = shown();""", "E1501", "compile-time call to 'print_line' requires .Pure or comptime")
    endpoint = """.Server("/api")
export const Main = module (
    .[Endpoint("GET /one"), Public]
    export const one = func() -> Result<int64> => Result<int64>.Ok(1);
);
"""
    for flags in ((), ("--app-target=web",)):
        p.reject(endpoint + "comptime Called = Main.one();", "E1501", "compile-time call to endpoint 'one'", *flags)
        p.reject(endpoint + "comptime call = func() -> Result<int64> => Main.one();\ncomptime Called = call();",
                 "E1501", "compile-time call to endpoint 'one'", *flags)
        # A field's initializer runs with the construction, wherever the class is.
        holder = "let Holder = class (export let a: int = 1; let b: Result<int64> = Main.one(););\n"
        called = "comptime Called = new Holder().a;\n"
        for order in (holder + called, called + holder):
            p.reject(endpoint + order, "E1501", "compile-time call to endpoint 'one'", *flags)
    p.reject('comptime setting = func(context: app.RequestContext) -> string? => context.config("x");',
             "E1501", "makes the host request neura.app.config")
    p.reject('comptime enter = func(context: app.RequestContext) -> Result<Unit> => context.login("staff", "x");',
             "E1501", "makes the host request neura.app.session")
    values = p.accept("""comptime Limit: int32 = 5 * 4;
.Server("/api")
export const Main = module (
    .[Endpoint("GET /limit"), Public]
    export const limit = func() -> Result<int32> => Result<int32>.Ok(Limit);
    .[Endpoint("GET /rows"), Public]
    export const rows = func(context: app.RequestContext) -> Result<int64> =>
        sql<int64>(context.sql_pool("main")?) { SELECT count(*) FROM parts WHERE quantity < {Limit} };
);""")
    run(p.neura, "build", "--app-target=server", values, "-o", p.app / "values.nvr")
    template = p.accept(""".Server("/api")
export const Main = module (
    const scaled = func<comptime N: int>(context: app.RequestContext) -> Result<int64> =>
        sql<int64>(context.sql_pool("main")?) { SELECT count(*) FROM parts WHERE quantity < {N} };
    .[Endpoint("GET /scaled"), Public]
    export const twice = func(context: app.RequestContext) -> Result<int64> => scaled<2>(context);
);""")
    ir = run(p.neura, "emit-ir", "--app-target=server", template)
    assert ir.count('"Endpoint"') == 1 and "$check$scaled" in ir, ir
    run(p.neura, "build", "--app-target=server", template, "-o", p.app / "template.nvr")
    p.reject(""".Server("/api")
export const Main = module (
    .[Endpoint("GET /scaled/{value}"), Public]
    export const scaled = func<comptime N: int>(value: int64) -> Result<int64> => Result<int64>.Ok(value);
);""", "E1040", "an endpoint cannot be a function template")


def live_holes(p):
    """A factory with live (watched) holes subscribes to state when it renders, so it is not .Pure (E0917),
    allocates (E1410) and may trap (E1411). Inside a parameterized module it is allowed: the watched state is a
    parameter, and the module still holds no state of its own (E0404)."""
    ui = "import Std.Ui as ui;\n"
    factory = """    let page = html() { <p>{count.get()}</p> };
    return page();
};"""
    p.reject("let count = ui.signal<int>(1);\n.Pure\nconst view = func() -> ui.View {\n" + factory,
             "E0917", "is not pure", "--app-target=web", prelude=ui)
    p.reject(".NoAlloc\nconst view = func(count: ui.Signal<int>) -> ui.View {\n" + factory,
             "E1410", "cannot establish .NoAlloc", "--app-target=web", prelude=ui)
    p.reject(".NoTrap\nconst view = func(count: ui.Signal<int>) -> ui.View {\n" + factory,
             "E1411", "cannot establish .NoTrap", "--app-target=web", prelude=ui)
    source = """let Source = module (
    export let value = func() -> int;
);
const Fixed = module:Source (
    export const value = func() -> int => 4;
);
"""
    p.accept(source + """const Panel = module<S: Source> (
    export const view = func(count: ui.Signal<int>) -> ui.View {
        let page = html() { <p>{count.get() + S.value()}</p> };
        return page();
    };
);
const shown = func(count: ui.Signal<int>) -> ui.View => Panel<Fixed>.view(count);""",
             "--app-target=web", prelude=ui)
    p.reject(source + """const Panel = module<S: Source> (
    let count = ui.signal<int>(S.value());
    export const view = func() -> ui.View {
        let page = html() { <p>{count.get()}</p> };
        return page();
    };
);
const shown = func() -> ui.View => Panel<Fixed>.view();""",
             "E0404", "a parameterized module cannot have mutable state", "--app-target=web", prelude=ui)


def server_modules(p):
    """A server module is a complete closed module: `const`, no module parameters, and every member, each
    endpoint included, has a body (E1040, or E0434 for a requirement that is not an endpoint). It may fulfil a
    contract and be passed as a handle; that adds no endpoint."""
    rule = """let Rule = module (
    export let limit = func() -> int64;
);
"""
    endpoint = """    .[Endpoint("GET /one"), Public]
    export const one = func() -> Result<int64> => Result<int64>.Ok(1);
"""
    p.reject(rule + '.Server("/api")\nexport let Main = module (\n' + endpoint + ");",
             "E1040", "a server module must be a closed module")
    p.reject(rule + '.Server("/api")\nexport const Main = module<R: Rule> (\n' + endpoint + ");",
             "E1040", "a server module cannot take module parameters")
    p.reject('.Server("/api")\nexport const Main = module (\n    .[Endpoint("GET /one"), Public]\n'
             '    export let one = func() -> Result<int64>;\n);', "E1040", "an endpoint cannot be a bodiless requirement")
    p.reject('.Server("/api")\nexport const Main = module (\n    export let helper = func() -> int64;\n' + endpoint + ");",
             "E0434", "missing 'helper'")
    p.accept(rule + '.Server("/api")\nexport const Main = module:Rule (\n    export const limit = func() -> int64 => 3;\n'
             + endpoint + """);
const read = func(rule: module<Rule>) -> int64 => rule.limit();
const value = func() -> int64 => read(Main);""")


def versions(p, source):
    """A program without application features keeps its NeuraIR revision; one with a SQL island, application
    metadata or a budgeted endpoint scope is written as 1.27."""
    minor = lambda path: path.read_bytes()[6]
    plain = p.write("""import Std.Program as program;
let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode => program.ExitCode.Ok;
);""", prelude="")
    run(p.neura, "emit-ir", plain, "-o", p.app / "plain.nir")
    assert minor(p.app / "plain.nir") < 27, minor(p.app / "plain.nir")
    island = p.app / "island.nra"
    shutil.copyfile(source / "tests/server/fixtures/sql-islands.nra", island)
    run(p.neura, "emit-ir", "--no-optimize", island, "-o", p.app / "island.nir")
    assert minor(p.app / "island.nir") == 27, minor(p.app / "island.nir")
    budget = p.write(""".Server("/api")
export const Main = module (
    .[Endpoint("GET /one"), Public, MaxSteps(500)]
    export const one = func() -> Result<int64> => Result<int64>.Ok(1);
);""")
    run(p.neura, "emit-ir", "--app-target=server", budget, "-o", p.app / "budget.nir")
    assert minor(p.app / "budget.nir") == 27, minor(p.app / "budget.nir")
    # The reader accepts it, and the image carries the scope budget (NVR 1.20).
    run(p.neura, "build", "--app-target=server", "--no-optimize", p.app / "budget.nir", "-o", p.app / "budget.nvr")
    assert (p.app / "budget.nvr").read_bytes()[6] == 20


def main(neura, source):
    with tempfile.TemporaryDirectory(prefix="neura-cross-features-") as directory:
        app = Path(directory) / "app"
        shutil.copytree(source / "examples/server/checked-parts", app)
        probes = Probes(neura, app)
        opaque(probes)
        imported_opaque(probes)
        query_writes(probes)
        compile_time(probes)
        live_holes(probes)
        server_modules(probes)
        versions(probes, source)


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
