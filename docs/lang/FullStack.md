# Full-stack applications

*Status: proposal for 0.3.1-rc.2. Nothing on this page is implemented in 0.3.1-rc.1 except where it says "today".*

## Summary

A Neura application has a browser part, a server part and the types they share. Today they are written as
separate programs that meet over HTTP: a page calls the server through `Std.Net.Http.Fetch` with paths and
JSON written by hand, the server dispatches on the request's path, and SQL is text checked when it runs. This page
proposes the language and compiler contract that lets one typed program hold all three parts:

- a server boundary: a module tagged `.Server` whose functions tagged `.Endpoint` are compiled into the server
  image and appear to the browser as typed calls, with the compiler checking what may cross;
- pages as an enum and a `.Route` table, checked when the program is compiled instead of when routes are added;
- components as functions tagged `.Component`, stylesheets tagged `.Scoped`, and a few additions to `html`;
- an `sql` island whose queries are checked against the project's migrations without a database.

The page reserves no word of its own; it uses the `table` form of [module interfaces](ModuleInterfaces.md).
Every new contract is a tag, and the only new expression is the `sql` island, recognised as `html` and `css`
are. The platform work these constructs need (serving, isolation, rendering on the server)
is listed as milestones, each with its gate.

## What exists today

| Area | Today | Owning page |
| --- | --- | --- |
| Templates | `html(parameters) { ... }` declares a factory that returns a `ui.View`. Holes, `@if`, `@for (... ; key: ...)`, `on:event={handler}` with a dot modifier such as `on:submit.prevent_default`, `prop:` and `var:`. A hole may not have effects ([E1010](../diagnostics/E1010.md)). | [HTML factories](../apps/Html.md) |
| Stylesheets | `css { ... }` and `css.module { ... }` are the whole initializer of a module-level `const`. A module renames its classes; `Local.class_name("row")` gives a renamed name and is checked ([E1012](../diagnostics/E1012.md)). | [Stylesheets](../apps/Css.md) |
| Components | `ui.component<T>(state, render)` ties one `ui.State<T>` to a render function, and `ui.slot(child)` embeds a child. A component is usually built by a `make_...` function. The render function of a component is not yet checked for effects. | [State and components](../apps/Components.md) |
| Routing | `Std.Ui.Routing` maps string patterns such as `/parts/{id}` to functions that build components. An invalid pattern, or one with the shape of an earlier route, traps when `router.add` runs; a literal segment beats a parameter; parameters reach the page as text through `routing.Params`. | [Routing](../apps/Components.md#routing) |
| Calls to a server | A page runs a `Std.Ui.Commands` command whose work sends an HTTP request and parses the answer. Typed contracts with generated clients are designed and not implemented. | [Components030](../design/Components030.md#contracts) |
| Server | `neura-server-host` runs a fresh worker process for each request; nothing a program holds survives between requests. A server image calls `Std.App.run` and handles one `app.Request`. | [Server host](../runtime/ServerHost.md) |
| SQL | `Std.Data.Sql` takes SQL as a string with `$1`, `$2` parameters and returns `Row` values read by column name. Statements do not overlap: one holds its execution until it ends. | [SQL](../runtime/Sql.md) |
| Projects | `neura new --template fullstack` writes `contracts`, `ui`, `server` and `desktop` packages. `neura build --target web` and `--target server` build separate bundles. An import outside a package's closure is [E1030](../diagnostics/E1030.md), and a host service outside a target's capability groups is [E1027](../diagnostics/E1027.md). `neura dev` runs one target. | [Projects and bundles](../apps/Projects.md) |
| Tags | An unregistered tag is an error. `.Sensitive` is informational: only `Std.Reflect.Codec` reads it. `.Idempotent` and `.MaxSteps` are reserved and rejected. | [Tags](Tags.md#catalogue) |

Expected failures are `Result<T>` values whose error is the library's `Error` enum ([Errors](Errors.md)). There
is no second type parameter for a domain error; a program that needs one returns an enum of outcomes.

## The running example

The page builds one application: a list of parts in stock, each with a button that adds twelve to its
quantity, and a page per part. The sections below show its parts.
The shared types are ordinary declarations of today:

<!-- example: check -->
```neura
export const Part = record (id: int64, code: string, quantity: int32);
export const Restock = enum (Restocked(Part), NotFound);
```

`Restock` is the outcome of a restock: `NotFound` is a refusal, and a refusal is a value, not an error.

## The server boundary

A module tagged `.Server(base)` holds endpoints. A function in it tagged `.Endpoint("METHOD path")` is one
endpoint, served at the module's base followed by its path.

<!-- example: fragment: proposed syntax, not implemented -->
```neura
import Std.App as app;
import { FrozenList } from Std.Collections.Frozen;
import * from Std.Core.Result;
import Std.Ui as ui;

.Server("/api/parts")
export const PartsApi = module (
    .[Endpoint("GET /"), Public, Cache(max_age: 10)]
    export const list = func(context: app.RequestContext) -> Result<FrozenList<Part>> =>
        sql<FrozenList<Part>>(context.sql_pool("main")?, limit: 100) {
            SELECT id, code, quantity FROM parts ORDER BY id
        };
    .[Endpoint("POST /{id}/restock"), Auth("staff"), Invalidates(list)]
    export const restock = func(context: app.RequestContext, id: int64, amount: int32) -> Result<Restock> {
        last updated = sql<Part?>(context.sql_pool("main")?) {
            UPDATE parts SET quantity = quantity + {amount} WHERE id = {id} RETURNING id, code, quantity
        }?;
        return Result<Restock>.Ok(if (updated == nil) Restock.NotFound else Restock.Restocked(updated));
    };
);
```

| Rule | |
| --- | --- |
| Targets | `.Server(base: string, version: integer = 1)` applies to a module; `.Endpoint(route: string)` to a function of a `.Server` module, and nowhere else (a new diagnostic). |
| Method | One of `GET`, `HEAD`, `POST`, `PUT`, `PATCH`, `DELETE`. `GET` and `HEAD` endpoints are queries: they may be cached, retried and fetched ahead, and they must not write: a body that can reach a `sql` island whose statement writes is a new diagnostic. SQL passed to `Std.Data.Sql` as text is not read by the compiler, so this rule does not cover it. Every other method is an action, which is never retried on its own. |
| Streams | An endpoint whose result is a `Std.Concurrent.Channel.Receiver<T>` is a stream of `T` values, which must be transferable ([Concurrency](Concurrency.md#6-channels-and-select)). A stream needs a server that keeps a request open, which the [isolation milestone](#platform-milestones) provides. |
| Context | The first parameter may be an `app.RequestContext`: the request, its principal, and the host services of today's `app.Context` (`sql_pool`, `config`, `log`). It is never part of the wire. |
| Binding | Every other parameter binds by name: from a path hole `{name}` first, then from the query for `GET`, `HEAD` and `DELETE`, else from the body. A path hole that names no parameter, a path or query parameter whose type is not `bool`, a fixed-width integer or `string`, and two endpoints of one module with the same method and path shape are errors at the tag. |
| Result | `Result<T>`, or a `Receiver<T>` for a stream. `T` has a wire schema: the types of the [contract design](../design/Components030.md#contracts) (`bool`, fixed-width integers, `float64`, `string`, records, enums, optional record fields, `FrozenList`), acyclic. |
| Headers and cookies | Read from `context.request`. They do not appear as parameters, so the browser's signature of an endpoint says only what the program passes. |

An expected refusal is a variant of the result, as `Restock.NotFound` is, so the browser can match it like any
value. `Err` means the call failed: on the server an internal error, which the host answers as today with 500
and no detail; in the browser any failure to complete the call (below).

### What the browser sees

Every target is built from one linked program. For the server target, endpoints are ordinary functions behind
a dispatch table the compiler builds from the tags. For the web target, the compiler keeps the `.Server`
module's signatures and replaces each body with a call:

```text
export const list = func() -> Result<FrozenList<Part>>;
export const restock = func(id: int64, amount: int32) -> Result<Restock>;
```

| Rule | |
| --- | --- |
| Context | The leading `app.RequestContext` parameter is dropped. |
| Failure | The type stays `Result<T>`; the set of `Err` values widens. A browser call can also fail with an `Io` error of kind `TimedOut`, `ConnectionRefused`, `ConnectionReset` or `Cancelled` (the calling component unmounted), or a `Custom` error whose code names a server failure, a version mismatch, or an action whose outcome is unknown because the connection ended after the request was sent ([Error](Stdlib.md#63-error)). Nothing is retried unless the endpoint is a query, or an action carries a checked `.Idempotent`. |
| What the web image may not contain | An endpoint body; the text of a `sql` island; any function, constant or import reached only from them. The web image is then checked by [E1027](../diagnostics/E1027.md) as today, so a body that survived would be refused by its `sql` or `app` services. |
| Server-only types | `app.RequestContext`, `sql.Pool`, `sql.Connection`, `sql.Transaction`, and any type whose module needs a capability group the web target cannot have, may appear in no signature the web target keeps. A new diagnostic at the type. |
| Secrets | A field or class tagged `.Sensitive` may not be part of an endpoint's result or parameters, at any depth. A new diagnostic at the field, naming the endpoint. |
| Packages | A web target may import a `.Server` module from a package outside its closure, such as the `server` package of the `fullstack` template, and receives only its signatures; every type in them must be in the web target's closure or `Std` (a new diagnostic). Every other import keeps the rule of [E1030](../diagnostics/E1030.md), so endpoint bodies may use the server's own modules and the web target still cannot. |

## Pages and routes

Pages are an enum. A table tagged `.Route` gives each page its URL pattern. The table is the
[`table<K, V>`](ModuleInterfaces.md#tables) of the module interfaces page: total over the enum's
variants, one arm per variant written without its payload, checked for missing and duplicate arms at the literal.

<!-- example: fragment: proposed syntax, not implemented -->
```neura
export const Page = enum (Home, Parts, Part { id: int64 }, PartEdit { id: int64, tab: string? });
.Route
export const Pages = table<Page, string> (
    Page.Home => "/",
    Page.Parts => "/parts",
    Page.Part => "/parts/{id}",
    Page.PartEdit => "/parts/{id}/edit?tab={tab}",
);
```

`.Route` applies to a `table<E, string>` whose key is an enum, at most one per enum (a new diagnostic for a
second). It checks every pattern against its variant when the program is compiled:

- the path is absolute, and its segments follow today's rules for literals and `{name}` holes;
- every hole names a payload member, and every member that is not optional is a path hole;
- an optional member may be a query parameter `name={name}`; no member is left out;
- every member's type is one a URL can carry: `bool`, a fixed-width integer, or `string`;
- no two patterns can match the same URL. The check uses the members' types: `/parts/{id}` and `/parts/new`
  do not overlap when `id` is an `int64`, since `new` is no `int64`, and do when `id` is a `string`.

These checks replace today's traps in `router.add`: a program whose routes are wrong does not build. The
literal-beats-parameter rule of today's router is not needed, because two patterns that can match the same URL
are an error.

**Link.** A link is a `Page` value. In a template, an `href` hole accepts a value of any enum that has a
`.Route` table; the router writes it through that table in the host's routing mode when the view is committed
(`#/parts/7` under hash routing, `/parts/7` under history routing), as `router.link` asks the page today. Outside a
template, `routing.path(page)` returns the path. `Page.PartEdit { id: 7, tab: "stock" }` is
`/parts/7/edit?tab=stock`; with `tab: nil` it is `/parts/7/edit`. A `string` member is percent-encoded and an
integer is written in decimal.

**Parse.** `routing.parse<Page>(path)` returns a `Page?`. `/parts/7/edit?tab=stock` gives
`Page.PartEdit { id: 7, tab: "stock" }`; `/parts/7/edit` gives `tab: nil`; `/parts/x` and `/parts/007` give
`nil`, because `x` is not an `int64` and `007` is not the decimal that a link would write. So parsing a link
gives back the page, and every page has exactly one path. Because the table is total and the check is
exhaustive, `parse` and `path` cannot trap.

**Render.** A router (`routing.Router<Page>`) holds the current page as a `Signal<Page?>`, which is `nil` when
the address matches no pattern. A component renders it with an exhaustive `@match`. Adding a page to the enum
makes the table and every such match incomplete, and both are errors:

<!-- example: fragment: proposed syntax, not implemented -->
```neura
.Component
export const App = func(page: ui.Signal<Page?>) -> ui.View {
    let screen = html() {
        @match (page.get()) {
            Page.Home => { <h1>Stock</h1> },
            Page.Parts => { <PartList /> },
            Page.Part { id } => { <PartDetail id={id} /> },
            Page.PartEdit { id, tab } => { <PartEditor id={id} tab={tab} /> },
            nil => { <p>No such page.</p> },
        }
    };
    return screen();
};
```

`PartDetail` and `PartEditor` are components like `PartList` below and are not shown. The table replaces the
string patterns of today's router: `routing.Router<Page>` takes its routes from the `.Route` table of `Page`, and
adding a route by a pattern string at run time is retired.

## Components

A component is a function tagged `.Component` that returns `ui.View`.

<!-- example: fragment: proposed syntax, not implemented -->
```neura
.Component
export const PartList = func() -> ui.View {
    last parts = ui.use_query(PartsApi.list);
    last restock = ui.use_action(PartsApi.restock);
    let list = html() {
        @match (parts.state.get()) {
            ui.RemoteState.Ready(items) => {
                <ul>
                    @for (const part in items; key: part.id) {
                        <li class:Styles.low={part.quantity < 5}>
                            <a href={Page.Part { id: part.id }}>{part.code}</a>
                            <button type="button" on:click={restock.handler(part.id, 12)}>Add 12</button>
                        </li>
                    } @empty { <li>No parts.</li> }
                </ul>
            },
            ui.RemoteState.Loading => { <p role="status">Loading</p> },
            ui.RemoteState.Failed(_) => { <p role="alert">The parts could not be loaded.</p> },
        }
    };
    return list();
};
```

| Rule | |
| --- | --- |
| Mount | The body runs once each time the component is mounted. The signals, effects, queries and actions it creates belong to that mount and are closed when it unmounts, as today's commands are cancelled with their owner. |
| Updates | A hole or control head that reads a signal is evaluated again when that signal changes, and only that part of the view is committed. The rest of the body does not run again. |
| Calls | A component is used as an element, `<PartList />`, or given to `mount`. A direct call is a new diagnostic. |
| Parameters | The parameters are the element's attributes, checked by name and type; a parameter with a default may be left out. A parameter of type `ui.View` named `children` receives the element's content, and other `ui.View` parameters receive named slots. |
| Effects | The body may have effects; the template's holes keep the rule of [E1010](../diagnostics/E1010.md). |
| Task | A component, like today's, stays in the task that mounted it ([E0602](../diagnostics/E0602.md)). |

The tag replaces `ui.component<T>(state, render)`, the `make_...` function that builds a component, and
`ui.slot(child)`. Each component holds as many signals as it needs instead of one `ui.State<T>`. The library is
sketched, not specified: `Signal<T>` with `signal`, `computed` and `effect` replaces `ui.State<T>` and keeps its
rules (deeply immutable values, [E0580](../diagnostics/E0580.md), notification order, the loop limit);
`use_query`, `use_action` and `use_live` wrap endpoint calls; an in-process test application runs the server
and the components together on the model host. Replay across browser and server is the observability
milestone: recording in the browser is still open ([Apps030](../design/Apps030.md)).

## Template additions

| Form | Meaning |
| --- | --- |
| `on:submit(prevent_default)={send}` | Event options in parentheses after the event name: `prevent_default`, `stop_propagation`, `capture`, `passive`, `once`. A duplicate, an option the event does not support, and `passive` with `prevent_default` are errors. Replaces today's dot form. |
| `@match (value) { Pattern => { ... }, ... }` | Exhaustive, with the patterns and coverage of `match`. |
| `@for (...) { ... } @empty { ... }` | The `@empty` branch renders when the source has no items. |
| `bind:value={signal}`, `bind:checked={signal}` | Two-way binding of a writable signal of the element's value type, on `input`, `textarea` and `select`. |
| `class:name={condition}` | Adds the class `name` while the condition holds. `class:Styles.low` names a member of a `.Scoped` stylesheet. |
| `<PartList />`, `<Card title="Bolts">...</Card>` | A tag that starts with an upper-case letter is a component in scope. Lower-case tags stay HTML and SVG elements. |
| `<slot:header>...</slot:header>` | Inside a component element: the content of the component's `ui.View` parameter `header`. |

## Scoped stylesheets

A `css` stylesheet tagged `.Scoped` is today's CSS module under a tag instead of a dot modifier:

<!-- example: fragment: proposed syntax, not implemented -->
```neura
.Scoped
const Styles = css {
    .low { color: #b91c1c; font-weight: 600; }
};
```

Renaming, `:global(...)`, keyframes and the build output follow [Stylesheets](../apps/Css.md#modules). A class
whose name is a Neura identifier is a member: `Styles.low` is the renamed name, a constant string, and a
misspelt member is an ordinary unknown-member error. `Styles.class_name("part-list")` and
`Styles.keyframes_name(...)` remain for names that are not identifiers. A `.Scoped` stylesheet may read a file
with `css from "./parts.css"`. The dot form `css.module` is retired, and `neura check --fix` rewrites it.

## The `sql` island

`sql<T>(source, arguments) { ... }` runs one statement on a `sql.Pool`, `sql.Connection` or
`sql.Transaction`. Its body is SQL; `{expression}` holes are values.

| Rule | |
| --- | --- |
| Holes | Each hole is a bound parameter (`$1`, `$2`, ... in hole order), never text. A hole stands where SQL allows a value; a hole in place of a name or keyword is a new diagnostic. Its type must match the column or operand it is compared with. |
| Schema | The query is checked when the program is compiled against a schema built by reading the migrations of the pool in `neura.toml`, with no database and no network. Unknown tables and columns, parameter types, result columns and their nullability are checked: a column that may be null needs an optional field. |
| Result | `T` a record: the first row, or `Err` of kind `NotFound`. `T?`: `nil` when there is none. `FrozenList<T>`: at most `limit:` rows, and `limit:` is required. A scalar such as `int64`: one column of the first row. Without `<T>`: the number of rows affected. Each is wrapped in `Result`. |
| Pools | The schema is that of the project's only pool, or of the pool named by a `pool: "name"` argument when there are several. |
| Limits | What the offline schema cannot model, such as an extension's function or a view over one, is reported as a diagnostic naming the construct, never assumed correct. `pool.query_page(text, ...)` stays for SQL built at run time and is not checked. |
| Lowering | An ordinary call of `Std.Data.Sql` with the statement as a string constant, the holes as parameters, and a generated function that reads each row into `T`. No new host service. |

`sql` is recognised as `html` and `css` are: the body starts at the `{` after the `)` that closes the argument
list following the identifier `sql`, when the token before `sql` is not `.`, as for `html(...) { ... }`. `sql` stays an ordinary name, so `import Std.Data.Sql as sql;` and `sql.Pool` keep their meaning.
Inside the body, SQL strings and comments do not end a hole or the body.

## Tags

| Tag | Applies to | Check |
| --- | --- | --- |
| `.Server(base: string, version: integer = 1)` | modules | The base is an absolute path; the module's endpoints are partitioned as above. `version` is the contract version a request carries. |
| `.Endpoint(route: string)` | functions of a `.Server` module | Method, path, parameter binding, wire schema, query rules. |
| `.Route` | `table<E, string>` bindings | The pattern rules of [Pages and routes](#pages-and-routes). |
| `.Component` | functions returning `ui.View` | Called only as an element or by `mount`. |
| `.Scoped` | `css` stylesheet constants | Renames classes and keyframes; identifier classes are members. |
| `.Auth(policy: name)` | `.Server` modules, endpoints | The request must satisfy the policy before the body runs; inside, `context.principal` is not optional. An endpoint of a module with `.Auth` that should be open says `.Public`. |
| `.Public` | endpoints | Opts out of the module's `.Auth`. An endpoint of a module without `.Auth` and without `.Public` is a new diagnostic, so no endpoint is open by omission. |
| `.Cache(max_age: integer)` | query endpoints | Seconds a response may be reused, written to `Cache-Control` and used by `use_query`. On an action it is an error. |
| `.Invalidates(targets: name...)` | action endpoints | Names query endpoints whose cached results a successful call makes stale. |
| `.Validate(validator: name)` | endpoints | Names a `.Pure` function of the endpoint's parameters, without the context, that returns a `T?` of the endpoint's result type. The server calls it before the body: `nil` lets the body run, and a value is the answer. The browser may call the same function before it sends. |
| `.Bridge(name: string)` | modules | The same partition for a desktop target: the web side calls through the [desktop bridge](../apps/Desktop.md) instead of HTTP. |
| `.Sensitive` | as today | Today informational. New: rejected in any endpoint's parameters or result. |
| `.Idempotent` | endpoints | Today reserved. New: checked as a law obligation ([module interfaces](ModuleInterfaces.md#laws-as-the-modules-contract), Laws Phase 4); an action that carries it may be retried. Until that check exists it stays reserved. |
| `.MaxSteps(steps: integer)` | endpoints | Today reserved. New: the server runs the endpoint's call with that step limit, and the call traps past it; for a function that is not an endpoint it stays reserved. |

Tag arguments stay literals and qualified names ([Tags](Tags.md#syntax)): a duration is a number of seconds.

## Wire, negotiation and compatibility

An endpoint's request and response use the JSON of each type's derived codec, as the contract design states.
There is one format, so nothing is negotiated. Integers are written in full and parsed by Neura code, so a
64-bit value never passes through a floating-point number. A request carries its module's `version`, and a
server built with another version answers 409 before any endpoint runs, which the browser reports as an `Err`.
Any HTTP client can call an endpoint, so the parameters are validated at the server whatever sent them.
`neura contracts --openapi` writes an OpenAPI description from the `.Server` modules, and a lock file pins each
endpoint's method, path and wire schema; a change that breaks it is an error unless `version` is raised, as in
the [contract design](../design/Components030.md#contracts). The `.Server` module replaces that design's
`contracts.toml` and generated files: the declaration is the contract. A binary wire format is deferred.

## Grammar delta

```ebnf
sql_island     = "sql" [ "<" type ">" ] "(" arguments ")" "{" sql_text "}" ;
sql_text       = { sql_token | "{" expression "}" } ;

event_attr     = "on:" name [ "(" name { "," name } ")" ] "=" hole ;
class_attr     = "class:" ( name | name "." name ) "=" hole ;
bind_attr      = "bind:" name "=" hole ;
match_block    = "@match" "(" expression ")" "{" match_node { "," match_node } [ "," ] "}" ;
match_node     = pattern "=>" "{" { node } "}" ;
for_block      = today_for_block [ "@empty" "{" { node } "}" ] ;
component_node = "<" upper_name { attribute } ( "/>" | ">" { node | slot_node } "</" upper_name ">" ) ;
slot_node      = "<slot:" name ">" { node } "</slot:" name ">" ;
```

Tags keep today's grammar. `table<K, V> ( ... )` is the grammar of [module interfaces](ModuleInterfaces.md#grammar-delta);
the dot form of event modifiers is retired with a fix that rewrites it.

## Stage contracts

| Stage | What it does | Hands on |
| --- | --- | --- |
| C import | Nothing. | |
| Lexer | Frames an `sql` body as one token, as it frames `html` and `css` bodies, with the brace-inclusive span; SQL strings and comments do not end it. Template directives stay inside the `html` token. | An `SqlIsland` token |
| Parser | Parses the `sql` form and the holes in its body, and in templates the directive and node forms of the grammar delta, with spans. No schema lookup, typing or name resolution. | Syntax nodes; the SQL text with hole positions |
| NeuraIR | Validates the new tags and checks routes, endpoints, components, scoped members and `sql` islands against the migration schema. For each target, partitions the linked program: the web target keeps endpoint signatures with call bodies and loses everything reached only from server bodies. The web target's NeuraIR holds no endpoint body, no `sql` island text, and no function, constant or import reached only from them. Lowers islands to `Std.Data.Sql` calls, components and templates to library calls. This is a change of contract: [Project](../Project.md) says that a tag never changes the operations lowering emits, and these tags do. Written as `.nir` with the tags; a `.nir` of a shared package keeps the bodies, and the partition happens when a target is built. | Per-target NeuraIR in which no operation needs a source-level rule |
| IR optimization | Nothing new. Preserves the call order, effects and traps of the endpoint stubs, the generated row readers and the dispatch. | |
| IRtoNeuronConversion | Nothing new: every construct is ordinary calls, branches and constants. | Images as today |
| Output | The route table, the endpoint dispatch table and the SQL text are constants of the image, executed by the router and the server; they are not optional metadata, and stripping metadata changes nothing. No new NVR version, section or host service. The server bundle records the digest of the migrations its queries were checked against, so the host can refuse different ones at start. | Server and web bundles that run without the source |

The decompiler sees ordinary calls and constants. It can show a route pattern or a statement as the string it
reads; that a constant was a `.Route` table or an island is recovered from optional metadata when present and
is otherwise an inference.

## Phases

| Phase | Scope | What must be demonstrated |
| --- | --- | --- |
| 1 | Template additions, `.Component`, `.Scoped`, `Signal<T>` | Each form accepted and each rejection reported at its span; the model host shows that a signal change re-renders only the holes that read it; the dot forms are rewritten by `neura check --fix`. |
| 2 | Pages and `.Route` | Every pattern rule rejected at the table; link then parse returns the page for each variant and for boundary integers; an unmatched path gives `nil`; exhaustive render checked. |
| 3 | `.Server`, `.Endpoint`, the partition, `.Auth`, `.Public`, `.Cache`, `.Invalidates`, `.Validate`, `.Bridge`, `.Sensitive`, `.MaxSteps` on endpoints | The web image of the example contains no endpoint body and no SQL text and passes E1027; calls round-trip 64-bit boundary values through browser and server; a version mismatch is refused before the endpoint runs. |
| 4 | `sql` island | A fixture for each schema error is caught with no database; the same queries run on SQLite and PostgreSQL; an unmodelled construct is reported. |
| 5 | Checked `.Idempotent` | Its law is proved for the endpoint, which needs Laws Phase 4 ([module interfaces](ModuleInterfaces.md#phases)); an action without it is never retried. |

## Platform milestones

| Milestone | Scope | Gate |
| --- | --- | --- |
| One origin | The server host serves a verified web bundle with history fallback beside the API; a `fullstack` target builds both. | The `fullstack` template's page and API answer on one origin in headless Chromium and Firefox, with no Python on the path. |
| Development server | `neura dev` runs the web and server targets together on one port. | An edit to a page, a stylesheet and an endpoint is picked up in one session, each checked in the browsers. |
| Standalone build | One executable holding the host, the server image, the web bundle and the migrations. | It runs on a clean container image and serves the example. |
| Isolation | Workers reused under a proved reset of the NVM, beside today's process per request; long-lived connections for streams. | Repeated runs under load, with injected traps, show no state from one request in the next and the same responses as process-per-request workers. |
| Server rendering | The server writes a page's first HTML; the browser takes it over without rendering it again. | The rendered HTML matches the browser's first commit for every page of the example. |
| Browser runtime | A smaller release runtime, and commits that touch only the holes a signal change reaches. | Budgets B-W1, B-W5 and B-W6 of [Apps030](../design/Apps030.md#budgets) are met in headless Chromium and Firefox. |
| Authentication | Sessions, cookies and principals behind `.Auth`. | A request without a principal never reaches an `.Auth` body; cross-site actions are refused. |
| Jobs and storage | Background jobs that a transaction enqueues; uploads streamed to storage. | A job enqueued in a rolled-back transaction never runs. |
| Observability | Trace context across browser, server and SQL. | One recorded browser action replays with its server request and queries. |
| Manifest | A `fullstack` target kind in `neura.toml`, with web and server capabilities listed apart. | E1027 checks each image against its own groups. |

## Decisions

1. **One endpoint tag.** The method in `.Endpoint` decides whether a call is a query or an action, and the
   result type decides a stream. Alternative: the draft's `.Query`, `.Action` and `.Stream`, a tag for each kind.
2. **`.Scoped` tag on `css`.** A tag states the contract and needs no new word. Alternative: the draft's `scoped css`, a new
   prefix word.
3. **Routes are an enum and a table.** A link is a value, and every route rule is checked before the program
   runs. Alternative: the draft's `routes ( name: "/pattern", ... )` form, a new word.
4. **Refusals are variants of the result.** `Result<T>` has one type parameter, so a domain error is a
   variant of `T`, as in the contract design, and `Err` is reserved for failures. *Open point:* whether
   `Result` should gain a typed error parameter; until then this is how the page's examples carry one.
5. **Components are tagged functions.** The tag is the contract (mount, ownership, use as an element).
   Alternative: the draft's `component(parameters) { ... }`, a new word.
6. **Event options in parentheses**, replacing the dot form, which a fix rewrites.
7. **The SQL check is offline only.** The build reads migrations and never a database. Alternative: an
   opt-in check against a live database, with a pinned schema snapshot.
8. **The partition happens when a target is built**, on the linked program, so a prebuilt `.nir` of a shared
   package serves both targets.
9. **Headers and cookies come from the context**, not from tagged parameters: parameters are what the browser
   passes, and the browser's signature should not mention transport fields.
10. **An endpoint is open only when it says `.Public`.**
11. **A web target imports a `.Server` module across packages** and receives its signatures, so endpoint
    bodies can use the server's own modules. Alternative: require `.Server` modules in a shared package whose
    bodies use only that package and `Std`.

## Deferred

| Construct | Reason |
| --- | --- |
| `.Layout` | Persistent layouts need nested routes, which the page enum does not model yet. |
| `.Island`, hydration modes | Depend on the server rendering milestone. |
| `.RateLimit` | A host policy, not a language contract; first needs long-lived server state. |
| `.Isolation`, `.Actor` | Depend on the isolation milestone; the execution boundary is a host setting until then. |
| `.ServerOnly`, `.ClientOnly` | The partition and E1030 already keep server code out of the web image. |
| `.Untrusted` | Reserved today; a taint check is a separate proposal. |
| `.Header`, `.Cookie` | Request fields stay on the context (decision 9). |
| `.Hydrate`, `.Job`, `.Cron`, `.MaxBody`, `.Secret` | Platform features of later milestones, not part of this contract. |
| Typed pool handles such as `sql.Pool<"main">` | The `pool:` argument names the schema. |
| The streaming cursor result of `sql` | `Connection.open_cursor` remains for streaming. |
| Binary wire format | JSON first; a second format needs its own compatibility rules. |
| Element references, `@for` with an index, keyframes as members | Not needed by the first phases. |
| Optimistic updates, form helpers | Library work after `use_action`. |
