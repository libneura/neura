#!/usr/bin/env python3
"""Offline SQL diagnostics, NIR round trip and a checked API served beside a web bundle."""

import hashlib
import http.client
import json
import shutil
import sqlite3
import subprocess
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace

from sql_host_test import Host


def run(*command, fails=""):
    result = subprocess.run(command, capture_output=True, encoding="utf-8", timeout=120)
    output = result.stdout + result.stderr
    if fails:
        assert result.returncode != 0 and f"[{fails}]" in output, (command, output)
    else:
        assert result.returncode == 0, (command, output)
    return output


def diagnostics(neura, app):
    probe = app / "query.nra"
    prefix = """import Std.Data.Sql as sql;
import { FrozenList } from Std.Collections.Frozen;
const Row = record (id: int64, code: string);
const probe = func(pool: sql.Pool, id: int64, code: string) {
    last rows = """
    def check(query, expected=""):
        probe.write_text(prefix + query + ";\n};\n")
        output = run(neura, "check", probe, fails="E1045" if expected else "")
        assert expected in output, (query, expected, output)

    for query, expected in [
        ("sql<int64>(pool) { SELECT id FROM part }", "unknown table 'part'"),
        ("sql<int64>(pool) { SELECT idx FROM parts }", "unknown column 'idx'"),
        ("sql<int64>(pool) { SELECT id FROM parts WHERE code = {id} }", "parameter $1"),
        ("sql<Row>(pool) { SELECT id FROM parts }", "missing result column 'code'"),
        ("sql<Row>(pool) { SELECT * FROM parts }", "unexpected result column"),
        ("sql<Row>(pool) { SELECT id, quantity AS code FROM parts }", "expected string"),
        ("sql<Row>(pool) { SELECT id, note AS code FROM parts }", "nullable result column"),
        ("sql<string>(pool) { SELECT note FROM parts }", "nullable result column"),
        ("sql<int64>(pool) { SELECT id, code FROM parts }", "exactly one column"),
        ("sql<int64>(pool) { SELECT id, id FROM parts }", "duplicate result column"),
        ("sql<int64>(pool) { SELECT id / quantity FROM parts }", "nullable result column"),
        ("sql<int64>(pool) { SELECT id % 00 FROM parts }", "nullable result column"),
        ("sql<int64>(pool) { SELECT id / 0 FROM parts }", "nullable result column"),
        ("sql<int64>(pool) { SELECT b.id FROM parts FULL JOIN parts AS b ON b.id = 1 }", "'full'"),
        ("sql<string>(pool) { SELECT 'a\x00b' }", "NUL byte"),
        ("sql<int64>(pool) { SELECT id FROM {code} }", "never a name"),
        ("sql<int64>(pool) { SELECT id FROM parts ORDER BY {code} }", "sort column"),
        ("sql<int64>(pool) { SELECT id FROM parts ORDER BY id {code} }", "never a name"),
        ("sql<int64>(pool) { SELECT id FROM parts WHERE id = $1 }", "raw parameter"),
        ("sql<int64>(pool) { SELECT id FROM parts; DELETE FROM parts }", "one statement"),
        ("sql<int64>(pool) { WITH gone AS (DELETE FROM parts RETURNING id) SELECT id FROM gone }", "'with'"),
        ("sql<int64>(pool) { SELECT id INTO backup FROM parts }", "'into'"),
        ("sql<int64>(pool) { SELECT unknown_extension(id) FROM parts }", "unknown_extension"),
        ("sql<FrozenList<Row>>(pool) { SELECT id, code FROM parts }", "requires limit"),
        ("sql<Row>(pool, limit: 1) { SELECT id, code FROM parts }", "only meaningful"),
        ("sql(pool) { SELECT id FROM parts }", "requires a result type"),
        ("sql(pool) { UPDATE parts SET code = NULL }", "nullable value"),
        ("sql(pool) { INSERT INTO parts (id, id) VALUES (1, 2) }", "duplicate insert"),
        ("sql(pool) { INSERT INTO parts (id, code) VALUES (1, 'a') }", "missing required insert column"),
        ("sql<bool>(pool) { SELECT {id} = {code} }", "cannot be inferred"),
        ('sql<int64>(pool, pool: "other") { SELECT 1 }', "unknown SQL pool"),
        ("sql<int64>(pool, pool: code) { SELECT 1 }", "string literal"),
        ("sql<int64>(pool, extra: 1) { SELECT 1 }", "expected limit"),
        ("sql<int64>(code) { SELECT 1 }", "expected sql.Pool"),
    ]:
        check(query, expected)
    check("sql<int64>(pool) { SELECT id FROM parts WHERE code = {code} /* } */ }")
    check("sql<int64>(pool) { SELECT id / 2 FROM parts }")
    check("sql<int64>(pool) { SELECT coalesce(id % quantity, 0) FROM parts }")
    check("sql<int64?>(pool) { SELECT id / quantity FROM parts }")
    check("sql<Row>(pool) { SELECT {id} AS id, {code} AS code }")
    check("sql<string?>(pool) { SELECT note FROM parts }")
    check("sql<string>(pool) { SELECT $quoted$}'{ignored}$quoted$ }", "not supported by SQLite")
    check("sql<int64>(pool) { SELECT a.id FROM parts a LEFT JOIN parts b ON a.id=b.id }")
    check("sql<int64>(pool) { SELECT b.id FROM parts a LEFT JOIN parts b ON a.id=b.id }", "nullable")
    # SQLite sums a BIGINT column as a 64-bit integer; an empty table sums to NULL.
    check("sql<int64?>(pool) { SELECT sum(id) FROM parts }")
    check("sql<int64>(pool) { SELECT sum(id) FROM parts }", "nullable")
    # An unterminated island names the construct that is still open.
    for query, expected in [("sql<int64>(pool) { SELECT id FROM parts WHERE code = 'x }", "no closing quote"),
                            ("sql<int64>(pool) { SELECT id FROM parts /* open }", "no closing '*/'")]:
        probe.write_text(prefix + query + ";\n};\n")
        output = run(neura, "check", probe, fails="E1045")
        assert "unterminated SQL island" in output and expected in output, output
    migration = app / "server/migrations/0003_extension.sql"
    migration.write_text("CREATE VIEW popular AS SELECT code FROM parts;")
    check("sql<int64>(pool) { SELECT id FROM parts }", "view")
    migration.write_bytes(b"SELECT 1; -- embedded \x00 in a comment")
    assert "NUL byte" in run(neura, "check", probe, fails="E1044")
    migration.unlink()
    migration.mkdir()
    assert "regular file" in run(neura, "check", probe, fails="E1044")
    migration.rmdir()
    migration = migration.with_name("0004_missing.sql")
    migration.write_text("DROP TABLE parts;")
    assert "0003" in run(neura, "check", probe, fails="E1044")
    migration.unlink()
    manifest = app / "neura.toml"
    original = manifest.read_text()
    manifest.write_text(original.replace('provider = "sqlite"', 'provider = "tls"'))
    check("sql<int64>(pool) { SELECT id FROM parts }", "unsupported SQL provider 'tls'")
    run(neura, "build", "--project", app, "--target", "server", "--update-lock", fails="E1031")
    manifest.write_text(original.replace('"sqlite"', '"postgresql"'))
    check("sql<string>(pool) { SELECT $quoted$}'{ignored}$quoted$ }")
    check("sql<int64>(pool) { SELECT id / quantity FROM parts }")
    # PostgreSQL sums a BIGINT column as numeric, which arrives as text.
    check("sql<string?>(pool) { SELECT sum(id) FROM parts }")
    check("sql<int64?>(pool) { SELECT sum(id) FROM parts }", "string")
    run(neura, "build", app / "console.nra", "-o", app / "postgres.nvr")
    postgres = json.loads((app / "postgres.nvr.sql.json").read_bytes())["main"]
    assert postgres != json.loads((app / "console.nvr.sql.json").read_bytes())["main"]
    manifest.write_text(original)
    manifest.write_text(manifest.read_text() + """
[targets.server.sql.archive]
provider = "sqlite"
migrations = "server/migrations"
""")
    check("sql<int64>(pool) { SELECT id FROM parts }", "several SQL pools")
    check('sql<int64>(pool, pool: "archive") { SELECT id FROM parts }')
    manifest.write_text(original)
    return postgres


def query_writes(neura, app):
    probe = app / "indirect-write.nra"
    write = 'sql(new sql.Pool("main")) { DELETE FROM parts }'
    imports = """import Std.Data.Sql as sql;
import * from Std.Core.Result;
"""
    for declaration, body in [
        ("", f"last call = new func() -> Result<int64> => {write}; return call();"),
        (f"const Store = class (export last changed = {write};);",
         "last store = new Store(); return store.changed;"),
        (f"last callback = new func() -> Result<int64> => {write};", "return callback();"),
    ]:
        probe.write_text(imports + declaration + """
.Server("/api")
export const Main = module (
    .[Endpoint("HEAD /"), Public]
    export const write = func() -> Result<int64> { """ + body + """ };
);
""")
        assert "can write" in run(neura, "check", probe, fails="E1043")
    # A call through a function value reaches every function value of its
    # type, and the raw execute entry points of Std.Data.Sql count as writes.
    imports = "import Std.App as app;\n" + imports
    delete = 'func(pool: sql.Pool) -> Result<int64> => sql(pool) { DELETE FROM parts }'
    for declaration, members, expected in [
        ("const noop = func(pool: sql.Pool) -> Result<int64> => Result<int64>.Ok(0);\n"
         "let writer: func(sql.Pool) -> Result<int64> = noop;",
         f""".[Endpoint("POST /arm"), Public]
    export const arm = func() -> Result<int64> {{ writer = {delete}; return Result<int64>.Ok(0); }};
    .[Endpoint("GET /"), Public]
    export const write = func(context: app.RequestContext) -> Result<int64> => writer(context.sql_pool("main")?);""",
         "a call through a function value"),
        (f"let hooks: List<func(sql.Pool) -> Result<int64>> = new;\nhooks.append({delete});",
         """.[Endpoint("GET /"), Public]
    export const write = func(context: app.RequestContext) -> Result<int64> => hooks[0](context.sql_pool("main")?);""",
         "a call through a function value"),
        ("", """.[Endpoint("GET /{id}"), Public]
    export const write = func(context: app.RequestContext, id: int64) -> Result<int64> =>
        (context.sql_pool("main")?).execute("DELETE FROM parts WHERE id = $1", id);""",
         "can write through Pool.execute"),
    ]:
        probe.write_text(imports + declaration + """
.Server("/api")
export const Main = module (
    """ + members + """
);
""")
        assert expected in run(neura, "check", probe, fails="E1043")
    # Reading through a function value and through the raw query API builds,
    # beside an action that writes through a closure.
    probe.write_text(imports + """const count = func(pool: sql.Pool) -> Result<int64> => sql<int64>(pool) { SELECT count(*) FROM parts };
let reader: func(sql.Pool) -> Result<int64> = count;
.Server("/api")
export const Main = module (
    .[Endpoint("GET /"), Public]
    export const read = func(context: app.RequestContext) -> Result<int64> {
        last pool = context.sql_pool("main")?;
        last rows = pool.query_page("SELECT id FROM parts", 10)?;
        last first = (pool.query_one("SELECT count(*) AS n FROM parts")?).int64("n")?;
        return Result<int64>.Ok(reader(pool)? + first + rows.size() as int64);
    };
    .[Endpoint("POST /"), Public]
    export const clear = func(context: app.RequestContext) -> Result<int64> =>
        sql.in_transaction<int64>(context.sql_pool("main")?, func(transaction: sql.Transaction) -> Result<int64> =>
            transaction.execute("DELETE FROM parts"));
);
""")
    run(neura, "check", probe)


def contracts_lock(neura, source, work):
    """A project build of a server target requires contracts.lock; only --update-lock writes it."""
    project, out = work / "locked", work / "locked-out"
    shutil.copytree(source / "examples/server/checked-parts", project)
    lock = project / "contracts.lock"
    build = [neura, "build", "--project", project, "--target", "server", "--out", out]
    run(*build, "--update-lock")
    created = lock.read_bytes()
    assert json.loads(created), created
    lock.unlink()
    output = run(*build, fails="E1042")
    assert "contracts.lock is missing" in output and "--update-lock" in output, output
    assert not lock.exists()
    run(*build, "--update-lock")
    assert lock.read_bytes() == created
    run(*build)
    # A breaking change fails the build, and --update-lock does not accept it.
    main = project / "server/main.nra"
    original = main.read_text()
    assert 'Endpoint("GET /")' in original, original
    main.write_text(original.replace('Endpoint("GET /")', 'Endpoint("GET /all")'))
    for flags in ([], ["--update-lock"]):
        assert "breaking change" in run(*build, *flags, fails="E1042")
        assert lock.read_bytes() == created
    main.write_text(original)
    lock.write_text('{"Main.inventory": {"version": "1"}}')
    assert "'Main.inventory'" in run(*build, fails="E1042")
    # A list crosses an endpoint with at most 10,000 items (E1041).
    main.write_text(original.replace("limit: 100", "limit: 20000"))
    assert "10,000" in run(neura, "check", main, fails="E1041")
    main.write_text(original)
    lock.write_bytes(created)
    # The contracts command writes a lock only when asked.
    lock.unlink()
    assert json.loads(run(neura, "contracts", "--project", project)) == json.loads(created)
    assert not lock.exists()
    run(neura, "contracts", "--project", project, "--write")
    assert lock.read_bytes() == created


def console(neura, app, source):
    probe = app / "console.nra"
    shutil.copyfile(source / "tests/server/fixtures/sql-islands.nra", probe)
    ir = app / "console.nir"
    run(neura, "emit-ir", "--no-optimize", probe, "-o", ir)
    for unit, flags in ((probe, []), (ir, ["--no-optimize"])):
        image = app / "console.nvr"
        run(neura, "build", *flags, unit, "-o", image)
        output = run(neura, "run", "--sql-pool", "main=sqlite::memory:", "--sql-pool",
                     f"main.migrations={app / 'server/migrations'}", image)
        assert output.splitlines() == ["1 true true 9223372036854775807", "1 12 true", "1 2 true true"], output
        digest = json.loads((app / "console.nvr.sql.json").read_bytes())["main"]
        assert len(digest) == 64
    return digest


def make_web(neura, work, source):
    # The host serves and verifies these bytes. It does not execute the browser runtime.
    app = work / "counter"
    shutil.copytree(source / "tests/project/build/app", app)
    manifest = app / "neura.toml"
    manifest.write_text(manifest.read_text().replace('kind = "web"', 'kind = "web"\nrouting = "history"'))
    runtime = work / "runtime"
    runtime.mkdir()
    (runtime / "nvm.wasm").write_bytes(b"\0asm\x01\0\0\0stand-in runtime")
    (runtime / "nvm.mjs").write_text("export default async function () {}\n")
    for module in ("ui-wire.mjs", "dom.mjs", "nvm.js", "ui.mjs", "fetch.mjs", "early.js", "boot.mjs"):
        shutil.copy(source / "hosts/web" / module, runtime)
    web = work / "web"
    run(neura, "build", "--project", app, "--target", "web", "--out", web, "--web-runtime", runtime, "--update-lock")
    return web


def request(host, path, method="GET", headers=None, body=None, status=200):
    client = http.client.HTTPConnection("127.0.0.1", host.port, timeout=20)
    try:
        client.request(method, path, body=body, headers=headers or {})
        response = client.getresponse()
        data = response.read()
        assert response.status == status, (path, response.status, data[:300], host.stderr())
        return data, response.headers
    finally:
        client.close()


def serving(args, server, web, digest, postgres):
    image = next(server.glob("*.nvr"))
    pool = json.loads((server / "server.json").read_bytes())["sql"]["main"]
    assert pool["migrations_sha256"] == digest
    sql = ["--sql-pool", "main=sqlite::memory:", "--config", "sql.main.max_connections=1",
           "--config", "sql.main.migrate=on_start", "--config", f'sql.main.migrations={server / pool["migrations"]}',
           "--config", "auth.staff.token=test-secret-token-01", "--config", "sql.main.migrations_sha256=" + digest]
    def refused(options, expected):
        host = Host(args, image, *options, expect_ready=False)
        assert host.stop() != 0 and expected in host.stderr(), host.stderr()

    untouched = server / "untouched.sqlite"
    refused([*sql[:-1], "sql.main.migrations_sha256=" + "0" * 64,
             "--sql-pool", f"first=sqlite:{untouched}"], "differ from the schema")
    # The same files can describe different types across providers.
    refused([*sql[:-1], "sql.main.migrations_sha256=" + postgres,
             "--sql-pool", f"first=sqlite:{untouched}"], "provider or migrations differ")
    assert not untouched.exists()
    manifest = web / "bundle.json"
    ui = json.loads(manifest.read_bytes())
    web_args = [f"--web-bundle={web}", "--web-digest=" + hashlib.sha256(manifest.read_bytes()).hexdigest()]
    refused([*sql, web_args[0], "--web-digest=" + "0" * 64], "SHA-256 mismatch")
    host = Host(args, image, *sql, *web_args, "--worker-requests=8", "--ready-workers=1", "--max-workers=1")
    try:
        path = "/api/parts/"
        version = {"Neura-Version": "1"}
        before = json.loads(request(host, path, headers=version)[0])
        assert before == [{"id": 1, "code": "bolt", "quantity": 0}], before
        action = path + "1/restock"
        request(host, action, "POST", version, b'{"amount":10}', status=401)
        auth = {**version, "Authorization": "Bearer test-secret-token-01", "Content-Type": "application/json"}
        request(host, action, "POST", {**auth, "Neura-Version": "2"}, b'{"amount":99}', status=409)
        assert request(host, action, "POST", auth, b'{"amount":12}')[0] == b"1"
        assert json.loads(request(host, path, headers=version)[0])[0]["quantity"] == 12
        page, headers = request(host, "/")
        # The header policy adds what a <meta> policy cannot carry.
        assert page == (web / "index.html").read_bytes()
        assert headers["Content-Security-Policy"] == ui["csp"] + "; frame-ancestors 'none'"
        assert headers["X-Frame-Options"] == "DENY" and headers["ETag"]
        cached, again = request(host, "/", headers={"If-None-Match": headers["ETag"]}, status=304)
        assert cached == b"" and again["ETag"] == headers["ETag"]
        request(host, "/", headers={"If-None-Match": '"other"'})
        assert request(host, "/parts/42?view=history")[0] == page
        for path in ("/files/a.b", "/files/foo%2Fbar"):
            assert request(host, path, headers={"Accept": "text/html"})[0] == page
        request(host, "/api%2Fmissing", headers={"Accept": "text/html"}, status=404)
        assert request(host, "/index.html", "HEAD")[0] == b""
        for missing in ("/api/missing", "/assets/missing", "/none.css", "/%2e%2e/index.html", "/__neura/dev"):
            request(host, missing, status=404)
        request(host, "/parts/42", headers={"Accept": "application/json"}, status=404)
        request(host, "/parts/42", headers=version, status=404)
        wasm = next(item["path"] for item in ui["files"] if item["path"].endswith(".wasm"))
        block, headers = request(host, "/" + wasm)
        assert block == (web / wasm).read_bytes() and headers["Content-Type"] == "application/wasm"
        (web / wasm).write_bytes(b"!" + block[1:])
        request(host, "/" + wasm, status=500)
        (web / wasm).write_bytes(block)
    finally:
        host.stop()
    ui["dev"] = True
    manifest.write_text(json.dumps(ui, separators=(",", ":"), sort_keys=True))
    refused([*sql, web_args[0]], "neura dev")
    host = Host(args, image, *sql, web_args[0], "--web-dev")
    try:
        reload = json.loads(request(host, "/__neura/dev")[0])
        assert reload["version"] and not reload["stylesOnly"] and reload["styles"] == []
    finally:
        host.stop()


def read_only(neura, args, source):
    """A GET or HEAD request's SQL leases are read-only at the database."""
    image, database = args.work / "read-only.nvr", args.work / "read-only.sqlite3"
    run(neura, "build", "--app-target=server", source / "tests/server/fixtures/read-only.nra", "-o", image)
    with sqlite3.connect(database) as db:
        db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY)")
        db.executemany("INSERT INTO items VALUES (?)", [(1,), (2,), (3,)])

    def rows():
        with sqlite3.connect(database) as db:
            return [row[0] for row in db.execute("SELECT id FROM items ORDER BY id")]

    host = Host(args, image, "--sql-pool", f"main=sqlite:{database}", "--config", "sql.main.max_connections=1",
                "--worker-requests=4", "--ready-workers=1")
    try:
        version = {"Neura-Version": "1"}
        for path in ("/api/raw/1", "/api/stored/1", "/api/pragma/1"):
            request(host, path, headers=version, status=500)
        request(host, "/api/head/1", "HEAD", headers=version, status=500)
        assert rows() == [1, 2, 3], rows()
        assert request(host, "/api/read", headers=version)[0] == b"3"
        # The connection the GETs used is writable again for an action.
        assert request(host, "/api/remove/1", "POST", version)[0] == b"1"
        assert rows() == [2, 3], rows()
        request(host, "/api/raw/2", headers=version, status=500)
        assert rows() == [2, 3], rows()
    finally:
        host.stop()


def main(neura, host, source):
    with tempfile.TemporaryDirectory(prefix="neura-sql-islands-") as directory:
        work = Path(directory)
        app, server = work / "app 編", work / "server Ä"
        shutil.copytree(source / "examples/server/checked-parts", app)
        run(neura, "build", "--project", app, "--target", "server", "--out", server, "--update-lock")
        digest = console(neura, app, source)
        postgres = diagnostics(neura, app)
        query_writes(neura, app)
        web = make_web(neura, work, source)
        args = SimpleNamespace(host=host, work=work)
        serving(args, server, web, digest, postgres)
        read_only(neura, args, source)
        contracts_lock(neura, source, work)


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
