#!/usr/bin/env python3
"""Compile both sides of a contract, then exercise the actual generated dispatch."""

import http.client
import json
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from types import SimpleNamespace

from sql_host_test import Host
from sql_islands import request, run

API = """import * from Std.Core.Result;
import Std.App as app;
import Impl as impl;
import Std.Concurrent.Channel as channel;

.[Server("/api"), Auth("staff")]
export const Api = module (
    .Pure
    const validate = func(id: int64, amount: int32) -> int64? =>
        if (amount < 0) 0 else nil;

    .[Endpoint("GET /{id}"), Public, Cache(max_age: 10), MaxSteps(10000)]
    export const get = func(context: app.RequestContext, id: int64) -> Result<int64> {
        last secret = impl.secret();
        return Result<int64>.Ok(id);
    };

    .[Endpoint("POST /{id}"), Invalidates(get), Validate(validate)]
    export const add = func(id: int64, amount: int32) -> Result<int64> =>
        Result<int64>.Ok(id + (amount as int64));

    .[Endpoint("DELETE /{id}")]
    export const remove = func(context: app.RequestContext, id: uint64, enabled: bool) -> Result<string> =>
        Result<string>.Ok(context.principal);

    .[Endpoint("HEAD /number/{id}"), Public]
    export const head = func(id: uint64) -> Result<uint64> => Result<uint64>.Ok(id);

    .[Endpoint("GET /echo/{text}"), Public]
    export const echo = func(text: string, suffix: string) -> Result<string> =>
        Result<string>.Ok(text + suffix);

    .[Endpoint("GET /feed"), Public]
    export const feed = func -> channel.Receiver<int64> {
        const (sender, receiver, closer) = channel.open<int64>(2);
        let _ = sender.try_send(9223372036854775807);
        let _ = sender.try_send(-9223372036854775808);
        closer.close();
        return receiver;
    };

    .[Endpoint("GET /budget"), Public, MaxSteps(1)]
    export const budget = func -> Result<string> => Result<string>.Ok(impl.secret());
);
"""
PAGE = """import Api as api;
import Std.Program as program;
let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last result = api.get(9223372036854775807);
        last next = api.add(-9223372036854775808, 0);
        return program.ExitCode.Ok;
    };
);
"""


def checks(neura, work, source):
    probe = work / "negative.nra"
    for old, new, error in [
        ("/api", "api", "E1040"),
        ('Server("/api")', 'Server("/api", version: 0)', "E1040"),
        ("GET /{id}", "get /{id}", "E1040"),
        ("GET /{id}", "GET /{other}", "E1040"),
        ("GET /{id}", "GET /{id}/{id}", "E1040"),
        ("GET /budget", "GET /{x}", "E1040"),
        ("GET /budget", "GET /foo/../bar", "E1040"),
        ("GET /feed", "HEAD /feed", "E1040"),
        (', Auth("staff")', "", "E1040"),
        ('Auth("staff")', 'Auth("' + "a" * 1025 + '")', "E1040"),
        ("Cache(max_age: 10)", "Cache(max_age: -1)", "E1040"),
        ("Invalidates(get)", "Cache(1)", "E1040"),
        ("Invalidates(get)", "Invalidates(remove)", "E1040"),
        ("Invalidates(get)", "Invalidates(get, get)", "E1040"),
        ("Invalidates(get)", 'Invalidates("")', "E1040"),
        ("Validate(validate)", "Validate(get)", "E1040"),
        (".Pure", "", "E1040"),
        ("MaxSteps(10000)", "MaxSteps(0)", "E0905"),
        ("enabled: bool", "enabled: float64", "E1040"),
        ("amount: int32", "amount: float32", "E1041"),
        ("amount: int32", "amount: List<int32>", "E1041"),
    ]:
        probe.write_text(API.replace(old, new))
        run(neura, "check", probe, fails=error)
    # Of two patterns one path can match, one must be more specific: a literal
    # beats a hole at the same place. Otherwise declaration order would choose.
    routes = """import * from Std.Core.Result;
.Server("/o")
export const Routes = module (
    .[Endpoint("GET FIRST"), Public]
    export const first = func(a: string) -> Result<int64> => Result<int64>.Ok(1);
    .[Endpoint("GET SECOND"), Public]
    export const second = func(b: string) -> Result<int64> => Result<int64>.Ok(2);
);
"""
    for first, second, expected in [("/{a}/x", "/y/{b}", "both match GET /o/y/x"),
                                    ("/{a}/x/y", "/p/{b}/y", "both match GET /o/p/x/y"),
                                    ("/search", "/{b}", ""), ("/x/search", "/x/{b}", ""), ("/{a}", "/x/{b}", ""),
                                    ("/y/{a}", "/{b}/x", "both match GET /o/y/x")]:
        probe.write_text(routes.replace("FIRST", first).replace("SECOND", second))
        if expected:
            assert expected in run(neura, "check", probe, fails="E1040"), (first, second)
        else:
            run(neura, "check", probe)
    probe.write_text(routes.replace("FIRST", "/y/{a}").replace("SECOND", "/y/{b}"))
    assert "'GET /o/y/{}'" in run(neura, "check", probe, fails="E1040")
    # A server build generates the dispatcher as its entry point.
    probe.write_text(routes.replace("FIRST", "/{a}").replace("SECOND", "/x/{b}") + """import Std.Program as program;
export const Main = module:program.Entry (
    export const main = func(args: string[]) -> program.ExitCode => program.ExitCode.Ok;
);
""")
    assert "endpoint dispatcher" in run(neura, "build", "--app-target=server", probe, "-o", work / "entry.nvr",
                                        fails="E0804")
    probe.write_text("""import * from Std.Core.Result;
const Secret = record (.Sensitive token: string);
const Reply = record (inner: Secret);
.Server("/")
const Service = module (
    .[Endpoint("POST /"), Public]
    const store = func(data: Reply) -> Result<Reply> => Result<Reply>.Ok(data);
);
""")
    assert "Sensitive" in run(neura, "check", probe, fails="E1041")
    probe.write_text("import Std.App as app;\nconst leak = func(value: app.RequestContext) {};\n")
    run(neura, "check", "--app-target=web", probe, fails="E1046")
    project = work / "checked"
    shutil.copytree(source / "examples/server/checked-parts", project, ignore=shutil.ignore_patterns("build", ".neura"))
    changed = project / "server/main.nra"
    changed.write_text("""import * from Std.Core.Result;
import Std.App as app;
const mutate = func(ctx: app.RequestContext) -> Result<int64> =>
    sql(ctx.sql_pool("main")?) { DELETE FROM parts };
.Server("/api")
export const Main = module (
    .[Endpoint("GET /"), Public]
    export const get = func(ctx: app.RequestContext) -> Result<int64> => mutate(ctx);
);
""")
    run(neura, "check", changed, fails="E1043")
    (changed.parent / "data.nra").write_text("""export const Data = module (
    export const PrivateData = record (quantity: int64);
);
""")
    changed.write_text("""import * from Std.Core.Result;
import { PrivateData } from Server.Data;
.Server("/api")
export const Main = module (
    .[Endpoint("POST /"), Public]
    export const echo = func(data: PrivateData) -> Result<PrivateData> => Result<PrivateData>.Ok(data);
);
""")
    page = project / "ui/main.nra"
    page.write_text("import Server.Main as Api;\n")
    options = ["check", "--app-target=web", f"--app-package={page.parent.resolve()}", "-I", project]
    run(neura, *options, page, fails="E1046")
    run(neura, *options, f"--app-package={changed.parent.resolve()}", page)


def schema_compatibility(neura, work):
    project = work / "compatibility"
    project.mkdir()
    api, lock = project / "identity.nra", project / "contracts.lock"

    def record(fields):
        api.write_text("""import * from Std.Core.Result;
const Payload = record (FIELDS);
.Server("/data")
export const Identity = module (
    .[Endpoint("POST /"), Public]
    export const echo = func(data: Payload) -> Result<Payload> => Result<Payload>.Ok(data);
);
""".replace("FIELDS", fields))

    record("id: int64")
    # Without --write the command describes the contract and leaves no lock.
    assert json.loads(run(neura, "contracts", api))["Identity.echo"]["method"] == "POST"
    assert not lock.exists()
    run(neura, "contracts", "--write", api)
    record("id: int64, note: string?")
    run(neura, "contracts", "--check", api, fails="E1042")
    run(neura, "contracts", "--write", api)
    run(neura, "contracts", "--check", api)
    saved = lock.read_bytes()
    for options in ([], ["--check"]):
        run(neura, "contracts", *options, "--openapi", "-o", lock, api, fails="E1042")
        assert lock.read_bytes() == saved
    for fields in ["id: int64", "id: int64, note: string", "id: int32, note: string?",
                   "id: int64, note: string?, active: bool"]:
        record(fields)
        run(neura, "contracts", "--write", api, fails="E1042")
        assert lock.read_bytes() == saved
    lock.write_text("{")
    run(neura, "contracts", "--write", api, fails="E1042")
    assert lock.read_text() == "{"
    lock.write_text('{"no_module":{"version":1}}')
    run(neura, "contracts", api, fails="E1042")
    # Every malformed shape is E1042 and names the offending key.
    entry = json.loads(saved)["Identity.echo"]
    for key, value in [("version", "1"), ("version", 1.5), ("version", 0), ("method", 1), ("stream", "no"),
                       ("parameters", []), ("result", None)]:
        lock.write_text(json.dumps({"Identity.echo": {**entry, key: value}}))
        assert f"'{key}'" in run(neura, "contracts", api, fails="E1042"), (key, value)
    lock.write_text(json.dumps({"Identity.echo": {k: v for k, v in entry.items() if k != "path"}}))
    assert "missing key 'path'" in run(neura, "contracts", api, fails="E1042")
    lock.write_bytes(saved)


def nested_schemas(neura, host, work):
    root = work / "nested"
    root.mkdir()
    api = root / "identity.nra"
    api.write_text("""import * from Std.Core.Result;
import Std.Collections.Frozen as frozen;
const Body = record (id: uint64, note: string?, state: bool??);
const Kind = enum (Absent, Here { item: Body }, Values(frozen.FrozenList<Body>));
.Server("/api")
export const Identity = module (
    .[Endpoint("POST /"), Public]
    export const echo = func(data: Kind) -> Result<Kind> => Result<Kind>.Ok(data);
);
""")
    emitted = root / "identity.nir"
    run(neura, "emit-ir", api, "-o", emitted)
    spec = json.loads(run(neura, "contracts", "--write", "--openapi", api))
    assert json.loads(run(neura, "contracts", "--check", "--openapi", emitted)) == spec
    projected = root / "server.nir"
    run(neura, "emit-ir", "--app-target=server", emitted, "-o", projected)
    run(neura, "build", "--app-target=server", "--contracts-lock=" + str(root / "contracts.lock"),
        projected, "-o", root / "server.nvr")
    for source, flags in [(api, []), (emitted, ["--no-optimize"])]:
        image = root / "echo.nvr"
        run(neura, "build", "--app-target=server", *flags, source, "-o", image)
        server = Host(SimpleNamespace(host=host, work=work), image)

        def send(raw, status=200):
            data, _ = request(server, "/api/", "POST", {"Neura-Version": "1"},
                              ('{"data":' + raw + '}').encode(), status)
            return json.loads(data) if data else None

        try:
            maximum = 18446744073709551615
            bodies = [{"id": maximum, "state": None}, {"id": 0}, {"id": 7, "note": "文", "state": False}]
            for item in [{"variant": "Absent"}, {"variant": "Here", "payload": {"item": bodies[0]}},
                         {"variant": "Values", "payload": [bodies]}]:
                assert send(json.dumps(item)) == item
            for invalid in ['{"variant":"Unknown"}', '{"variant":"Absent","payload":null}',
                            '{"variant":"Absent","variant":"Absent"}', '{"variant":"Values","payload":[]}',
                            '{"variant":"Values","payload":[[{"id":0,"id":1}]]}',
                            '{"variant":"Here","payload":{"item":{"id":-1}}}',
                            '{"variant":"Here","payload":{"item":{"id":18446744073709551616}}}',
                            '{"variant":"Here","payload":{"item":{"id":1,"state":0}}}']:
                send(invalid, 400)
        finally:
            server.stop()

    deep = root / "depth"
    deep.mkdir()
    source = deep / "types.nra"
    # The maximum depth is counted in types, not JSON Schema containers.
    chain = "import * from Std.Core.Result;\n"
    previous = "int64"
    for i in range(31):
        chain += f"const Choice{i} = enum (Other, Next {{ item: {previous} }});\n"
        previous = f"Choice{i}"
    endpoint = """.Server("/")
export const Data = module (
    .[Endpoint("POST /"), Public]
    export const echo = func(data: Choice30) -> Result<Choice30> => Result<Choice30>.Ok(data);
);
"""
    source.write_text(chain + endpoint)
    run(neura, "contracts", "--write", "--openapi", source)
    run(neura, "contracts", "--check", source)
    # A branch reaching an already computed shape must still count its depth.
    source.write_text(chain + "const Deeper = record (first: Choice0, second: Choice30);\n" +
                      endpoint.replace("Choice30", "Deeper"))
    run(neura, "check", source, fails="E1041")


def stream_result(neura, work):
    """In the browser a standalone stream call returns Result<Receiver<T>>: a failure is an Err."""
    root = work / "streams"
    root.mkdir()
    (root / "api.nra").write_text("""import Std.Concurrent.Channel as channels;
.Server("/api")
export const Api = module (
    .[Endpoint("GET /feed/{n}"), Public]
    export const feed = func(n: int64) -> channels.Receiver<int64> {
        const (_, receiver, closer) = channels.open<int64>(0);
        closer.close();
        return receiver;
    };
);
""")
    page = root / "page.nra"
    body = """import Api as api;
import Std.Concurrent.Channel as channels;
import * from Std.Core.Result;
const read = func -> int64 {
    STATEMENT
};
"""
    page.write_text(body.replace("STATEMENT", """match (api.feed(3)) {
        Result.Ok(stream) => {
            return 1;
        },
        Result.Err(problem) => {
            return 0;
        },
    }"""))
    run(neura, "check", "--app-target=web", page)
    page.write_text(body.replace("STATEMENT", "last stream: channels.Receiver<int64> = api.feed(3);\n    return 1;"))
    assert "Result<Receiver<int64>>" in run(neura, "check", "--app-target=web", page, fails="E0403")


def schema_partition(neura, work):
    root = work / "projection"
    root.mkdir()
    # The UI reaches the record through the endpoint result. It has no
    # dependency on the helper in the very same module or its initializer.
    (root / "impl.nra").write_text("""export const Impl = module (
    export const Body = record (id: int64);
    export const secret = func -> string => "SHARED_FILE_SECRET";
);
""")
    (root / "api.nra").write_text("""import * from Std.Core.Result;
import Impl as impl;
.Server("/api")
export const Api = module (
    .[Endpoint("GET /"), Public]
    export const fetch = func -> Result<impl.Body> {
        last hidden = impl.secret();
        return Result<impl.Body>.Ok(impl.Body(2));
    };
);
""")
    page, shared = root / "ui.nra", root / "shared.nir"
    page.write_text("""import Api as api;
import Std.Program as program;
let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last _ = api.fetch();
        return program.ExitCode.Ok;
    };
);
""")
    run(neura, "emit-ir", page, "-o", shared)
    assert b"SHARED_FILE_SECRET" in shared.read_bytes()
    for source in (page, shared):
        target = root / "web.nir"
        run(neura, "emit-ir", "--app-target=web", source, "-o", target)
        assert b"SHARED_FILE_SECRET" not in target.read_bytes()
        run(neura, "build", "--no-optimize", target, "-o", root / "web.nvr")
        assert b"SHARED_FILE_SECRET" not in (root / "web.nvr").read_bytes()
    run(neura, "build", "--no-optimize", "--app-target=web", target, "-o", root / "same.nvr")
    assert (root / "web.nvr").read_bytes() == (root / "same.nvr").read_bytes()
    run(neura, "build", "--app-target=server", target, "-o", root / "bad.nvr", fails="E0706")
    run(neura, "contracts", target, fails="E0706")
    # CSS and its manifest are materialized during a source build, outside
    # the executable IR. Only the page's stylesheet belongs in this bundle.
    impl = root / "impl.nra"
    impl.write_text("const Hidden = css { .SERVER_SECRET { color: red; } };\n" + impl.read_text())
    page.write_text("const Shown = css { .CLIENT_PAGE { color: blue; } };\n" + page.read_text())
    run(neura, "build", "--app-target=web", page, "-o", root / "app.nvr")
    manifest = json.loads((root / "app.nvr.styles.json").read_text())
    assert len(manifest["stylesheets"]) == len(manifest["files"]) == 1, manifest
    css = (root / manifest["stylesheets"][0]).read_text()
    assert "CLIENT_PAGE" in css and "SERVER_SECRET" not in css
    page.write_text(page.read_text().split("\n", 1)[1])
    run(neura, "build", "--app-target=web", page, "-o", root / "app.nvr")
    manifest = json.loads((root / "app.nvr.styles.json").read_text())
    assert not manifest["stylesheets"] and not manifest["files"], manifest


def exercise(host):
    def send(method, path, status, body=None, version="1", **headers):
        client = http.client.HTTPConnection("127.0.0.1", host.port, timeout=15)
        try:
            if version is not None:
                headers["Neura-Version"] = version
            client.request(method, "/api/" + path, body, {"Content-Type": "application/json", **headers})
            reply = client.getresponse()
            data = reply.read()
            assert reply.status == status, (method, path, status, reply.status, data, host.stderr())
            return data, reply
        finally:
            client.close()

    for value in ["9223372036854775807", "-9223372036854775808", "0"]:
        data, reply = send("GET", value, 200)
        assert data == value.encode() and reply.getheader("Cache-Control") == "private, max-age=10"
    for bad in ["-9223372036854775809", "9223372036854775808", "001", "false", "abc"]:
        send("GET", bad, 400)
    assert send("HEAD", "number/18446744073709551615", 200)[1].getheader("Neura-Result") == "18446744073709551615"
    assert json.loads(send("GET", "echo/a%2Fb?suffix=%E2%9C%93", 200)[0]) == "a/b✓"
    send("GET", "echo/one?suffix=&suffix=x", 400)
    send("GET", "echo/one", 400)
    stream, response = send("GET", "feed", 200)
    assert response.getheader("Content-Type") == "application/x-ndjson"
    assert stream == b"9223372036854775807\n-9223372036854775808\n"
    send("GET", "budget", 409, version=None)
    send("GET", "budget", 409, version="2")
    send("GET", "budget", 500)
    assert "step limit" in host.stderr()
    send("POST", "9", 401, "bad")
    send("POST", "9", 401, "{}", Cookie="neura_session=wrong")
    auth = {"Authorization": "Bearer known-static-token"}
    send("POST", "9", 403, "{}", Origin="https://unrelated.example", **auth)
    send("POST", "9", 403, "{}", **{"Sec-Fetch-Site": "cross-site", **auth})
    for bad in ["{}", "null", '{"amount":null}', '{"amount":2147483648}', '{"amount":5,"amount":6}']:
        send("POST", "9", 400, bad, **auth)
    assert send("POST", "9", 200, '{"amount":7}', **auth)[0] == b"16"
    assert send("POST", "9", 200, '{"amount":-7}', **auth)[0] == b"0"
    # The legacy cookie is an ambient credential: a state-changing request it
    # authorizes must prove its origin, as with the managed cookie.
    send("DELETE", "123?enabled=true", 403, Cookie="neura_session=known-static-token")
    own = f"http://127.0.0.1:{host.port}"
    send("DELETE", "123?enabled=true", 403, Cookie="neura_session=known-static-token", Origin="https://unrelated.example")
    assert send("DELETE", "123?enabled=true", 200, Cookie="neura_session=known-static-token", Origin=own)[0] == b'"alice"'
    send("DELETE", "123?enabled=1", 400, **auth)
    send("PUT", "9", 404)


STEPS = """import * from Std.Core.Result;

.MaxSteps(steps: 300)
const limited = func(count: int64) -> int64 {
    let v: int64 = 0;
    while (v < count) {
        v += 1;
    }
    return v;
};

.MaxSteps(steps: 100000)
const roomy = func(count: int64) -> int64 {
    let v: int64 = 0;
    while (v < count) {
        v += 1;
    }
    return v;
};

.Server("/steps")
export const Steps = module (
    // A per-call budget inside an endpoint's scope budget.
    .[Endpoint("GET /inner/{count}"), Public, MaxSteps(5000)]
    export const inner = func(count: int64) -> Result<int64> => Result<int64>.Ok(limited(count));

    // A scope budget smaller than the per-call budget it encloses.
    .[Endpoint("GET /outer/{count}"), Public, MaxSteps(400)]
    export const outer = func(count: int64) -> Result<int64> => Result<int64>.Ok(roomy(count));

    // An endpoint's scope inside a per-call budget: the endpoint function
    // called directly from a function under .MaxSteps.
    .[Endpoint("GET /scoped/{count}"), Public, MaxSteps(400)]
    export const scoped = func(count: int64) -> Result<int64> => Result<int64>.Ok(roomy(count));

    .[Endpoint("GET /via/{count}"), Public]
    export const via = func(count: int64) -> Result<int64> => Result<int64>.Ok(wrapped(count));

    .[Endpoint("GET /free/{count}"), Public]
    export const free = func(count: int64) -> Result<int64> {
        let v: int64 = 0;
        while (v < count) {
            v += 1;
        }
        return Result<int64>.Ok(v);
    };
);

.MaxSteps(steps: 2000)
const wrapped = func(count: int64) -> int64 => result_value(Steps.scoped(count));

const result_value = func(value: Result<int64>) -> int64 => match (value) {
    Result.Ok(number) => number,
    Result.Err(_) => -1,
};
"""


def step_budgets(neura, host, work):
    """An endpoint's .MaxSteps is a scope budget (NVR 1.20); a per-call .MaxSteps (NVR 1.19) nested in it, or
    around it, keeps its own limit. Each traps at its own limit and neither resets the other."""
    root = work / "steps"
    root.mkdir()
    source = root / "steps.nra"
    source.write_text(STEPS)
    image = root / "steps.nvr"
    run(neura, "build", "--app-target=server", source, "-o", image)
    data = image.read_bytes()
    assert data[6] == 20, data[:8]
    server = Host(SimpleNamespace(host=host, work=work), image, "--max-steps", "20000")
    try:
        def get(path, status=200, trap=""):
            before = len(server.stderr())
            body, _ = request(server, "/steps/" + path, "GET", {"Neura-Version": "1"}, None, status)
            if trap:
                deadline = time.time() + 10
                while trap not in server.stderr()[before:] and time.time() < deadline:
                    time.sleep(0.05)
                assert trap in server.stderr()[before:], (path, trap, server.stderr()[before:])
            return json.loads(body) if status == 200 else None
        assert get("inner/10") == 10
        # The function's own 300 steps end the call inside the endpoint's 5,000.
        get("inner/1000", 500, "step limit exceeded: 300 steps per call")
        # The endpoint's 400 steps end the call inside the function's 100,000.
        assert get("outer/10") == 10
        get("outer/1000", 500, "step limit exceeded: 400 steps of a scope budget")
        # Neither trap left a budget behind: the same requests still succeed.
        assert get("inner/10") == 10 and get("outer/10") == 10
        # A scope opened inside a per-call budget: the scope's 400 steps trap
        # first, and a call under the outer 2,000 still runs afterwards.
        assert get("via/10") == 10
        get("via/1000", 500, "step limit exceeded: 400 steps of a scope budget")
        assert get("via/10") == 10
        # The whole-run limit (--max-steps) still bounds a request.
        assert get("free/10") == 10
        get("free/100000", 500, "step limit exceeded: 20000 steps")
    finally:
        server.stop()


def main(neura, host, source, work):
    api, page = work / "api.nra", work / "page.nra"
    (work / "impl.nra").write_text('export const Impl = module (export const secret = func -> string => "SERVER_SENTINEL";);\n')
    api.write_text(API)
    page.write_text(PAGE)
    spec = json.loads(run(neura, "contracts", "--write", "--openapi", api))
    assert spec["paths"]["/api/{id}"]["get"]["responses"]["200"]["content"]["application/json"]["schema"]["format"] == "int64"
    assert spec["paths"]["/api/{id}"]["post"]["x-neura-policy"] == "staff"
    assert spec["components"]["securitySchemes"]["session"]["name"] == "__Host-neura_session"
    run(neura, "contracts", "--check", api)
    lock = work / "contracts.lock"
    initial = lock.read_bytes()
    api.write_text(API.replace("/api", "/v2"))
    run(neura, "contracts", "--write", api, fails="E1042")
    assert lock.read_bytes() == initial
    api.write_text(api.read_text().replace('Server("/v2")', 'Server("/v2", version: 2)'))
    run(neura, "contracts", "--write", api)
    assert initial != lock.read_bytes()
    api.write_text(API)
    image = work / "server.nvr"
    run(neura, "build", "--app-target=server", api, "-o", image)
    server = Host(SimpleNamespace(host=host, work=work), image, "--config", "auth.staff.token=known-static-token",
                  "--config", "auth.staff.principal=alice")
    try:
        exercise(server)
    finally:
        server.stop()
    run(neura, "emit-ir", "--no-optimize", api, "-o", work / "api.nir")
    run(neura, "build", "--app-target=server", work / "api.nir", "-o", work / "from-ir.nvr")
    for imported in ["Api", '"api.nir".Api']:
        page.write_text(PAGE.replace("import Api", "import " + imported))
        ir = run(neura, "emit-ir", "--app-target=web", "--no-optimize", page)
        for forbidden in ["SERVER_SENTINEL", "RequestContext", "impl.nra", "neura.sql.", "neura.app."]:
            assert forbidden not in ir, (imported, forbidden)
        run(neura, "build", "--app-target=web", page, "-o", work / "web.nvr")
        assert b"SERVER_SENTINEL" not in (work / "web.nvr").read_bytes()
    mixed = work / "mixed.nra"
    mixed.write_text(API + PAGE.replace("import Api as api;", "").replace("api.", "Api."))
    ir = run(neura, "emit-ir", "--app-target=web", "--no-optimize", mixed)
    assert "impl.nra" not in ir and "SERVER_SENTINEL" not in ir and "RequestContext" not in ir
    run(neura, "build", "--app-target=web", mixed, "-o", work / "mixed.nvr")
    checks(neura, work, source)
    schema_compatibility(neura, work)
    nested_schemas(neura, host, work)
    step_budgets(neura, host, work)
    schema_partition(neura, work)
    stream_result(neura, work)
    bridge, child = work / "bridge.nra", work / "desktop.nvr"
    bridge.write_text("""import * from Std.Core.Result;
.Bridge("stock")
export const Bridge = module (
    .[Endpoint("POST /add"), Public]
    export const add = func(id: int64, amount: int32) -> Result<int64> =>
        Result<int64>.Ok(id + (amount as int64));
);
""")
    run(neura, "build", "--app-target=desktop", bridge, "-o", child)
    # One project lock pins both kinds: a desktop build checks and updates only
    # the .Bridge operations, a server build only the HTTP endpoints.
    shared = work / "shared.lock"
    lock_flag = "--contracts-lock=" + str(shared)
    run(neura, "build", "--app-target=server", lock_flag, api, "-o", work / "shared.nvr", fails="E1042")
    run(neura, "build", "--app-target=server", lock_flag, "--contracts-lock-update", api, "-o", work / "shared.nvr")
    server_entries = json.loads(shared.read_text())
    assert "Api.add" in server_entries and "Bridge.add" not in server_entries, server_entries
    run(neura, "build", "--app-target=desktop", lock_flag, "--contracts-lock-update", bridge, "-o", child)
    merged = json.loads(shared.read_text())
    assert merged == {**server_entries, "Bridge.add": merged["Bridge.add"]}, merged
    run(neura, "build", "--app-target=server", lock_flag, api, "-o", work / "shared.nvr")
    bridge.write_text(bridge.read_text().replace("amount: int32", "amount: int64").replace(
        "(amount as int64)", "amount"))
    assert "Bridge.add" in run(neura, "build", "--app-target=desktop", lock_flag, bridge, "-o", child, fails="E1042")
    run(neura, "build", "--app-target=server", lock_flag, api, "-o", work / "shared.nvr")
    bridge.write_text(bridge.read_text().replace("amount: int64", "amount: int32").replace(
        "id + amount", "id + (amount as int64)"))
    run(neura, "build", "--app-target=desktop", bridge, "-o", child)
    if node := shutil.which("node"):
        subprocess.run([node, source / "tests/desktop/typed-bridge.js", neura.absolute(), child], check=True, timeout=45)
    page.write_text(PAGE.replace("import Api", "import Bridge").replace("api.get(9223372036854775807)", "api.add(1, 2)"))
    renderer = work / "window.nvr"
    run(neura, "build", "--app-target=web", page, "-o", renderer)
    assert b"neura.bridge.call" in renderer.read_bytes()
    assert b"neura.http.fetch" not in renderer.read_bytes()
    # A mounted bridge-only client must not acquire HTTP services from the
    # shared asynchronous task implementation.
    page.write_text("""import Bridge as api;
import * from Std.Core.Result;
import Std.Ui as ui;
import Std.Web as web;
import Std.Program as program;
.Component
const App = func -> ui.View {
    last action = ui.use_action(api.add);
    let view = html() { <button on:click={action.handler(1, 2)}>Add</button> };
    return view();
};
let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        scope (jobs) {
            match (web.mount("#app", App, jobs)) {
                Result.Ok(root) => { root.run(); },
                Result.Err(_) => { return program.ExitCode.Failure; },
            }
        }
        return program.ExitCode.Ok;
    };
);
""")
    run(neura, "build", "--app-target=web", page, "-o", renderer)
    assert b"neura.bridge.call" in renderer.read_bytes()
    assert b"neura.http.fetch" not in renderer.read_bytes()



if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        main(*map(Path, sys.argv[1:]), Path(temp))
