# Full-stack applications

*Development status for 0.3.1-rc.2.* The four language phases have compiler, library and host implementations.
See [update boundaries](#update-boundaries), [endpoint hooks](#endpoint-hooks) and
[platform milestones](#platform-milestones) for the limits and outstanding qualification.

## Summary

A Neura application can share types between a browser page and a server. The compiler checks what crosses
the boundary and builds a separate image for each target. The language provides the following features.

- a server boundary: a module tagged `.Server` whose functions tagged `.Endpoint` are compiled into the server
  image and appear to the browser as typed calls, with the compiler checking what may cross;
- pages as an enum and a `.Route` table, checked when the program is compiled instead of when routes are added;
- components as functions tagged `.Component`, stylesheets tagged `.Scoped`, and a few additions to `html`;
- an `sql` island whose queries are checked against the project's migrations without a database.

The page reserves no word of its own; it uses the `table` form of [module interfaces](ModuleInterfaces.md).
Every new contract is a tag, and the only new expression is the `sql` island, recognised as `html` and `css`
are. The platform work these constructs need (serving, isolation, rendering on the server)
is listed as milestones, each with its gate.

## Background in 0.3.1-rc.1

| Area | Before this change | Owning page |
| --- | --- | --- |
| Templates | `html(parameters) { ... }` declares a factory that returns a `ui.View`. Holes, `@if`, `@for (... ; key: ...)`, `on:event={handler}` with a dot modifier such as `on:submit.prevent_default`, `prop:` and `var:`. A hole may not have effects ([E1010](../diagnostics/E1010.md)). | [HTML factories](../apps/Html.md) |
| Stylesheets | `css { ... }` and `css.module { ... }` are the whole initializer of a module-level `const`. A module renames its classes; `Local.class_name("row")` gives a renamed name and is checked ([E1012](../diagnostics/E1012.md)). | [Stylesheets](../apps/Css.md) |
| Components | `ui.component<T>(state, render)` ties one `ui.State<T>` to a render function, and `ui.slot(child)` embeds a child. A component is usually built by a `make_...` function. The render function of a component is not yet checked for effects. | [State and components](../apps/Components.md) |
| Routing | `Std.Ui.Routing` maps string patterns such as `/parts/{id}` to functions that build components. An invalid pattern, or one with the shape of an earlier route, traps when `router.add` runs; a literal segment beats a parameter; parameters reach the page as text through `routing.Params`. | [Routing](../apps/Components.md#routing) |
| Calls to a server | A page runs a `Std.Ui.Commands` command whose work sends an HTTP request and parses the answer. Typed contracts with generated clients are designed and not implemented. | [Components030](../design/Components030.md#contracts) |
| Server | `neura-server-host` runs a fresh worker process for each request; nothing a program holds survives between requests. A server image calls `Std.App.run` and handles one `app.Request`. | [Server host](../runtime/ServerHost.md) |
| SQL | `Std.Data.Sql` takes SQL as a string with `$1`, `$2` parameters and returns `Row` values read by column name. Statements do not overlap: one holds its execution until it ends. | [SQL](../runtime/Sql.md) |
| Projects | `neura new --template fullstack` writes `contracts`, `ui`, `server` and `desktop` packages. `neura build --target web` and `--target server` build separate bundles. An import outside a package's closure is [E1030](../diagnostics/E1030.md), and a host service outside a target's capability groups is [E1027](../diagnostics/E1027.md). `neura dev` runs one target. | [Projects and bundles](../apps/Projects.md) |
| Tags | An unregistered tag is an error. `.Sensitive` is informational and only `Std.Reflect.Codec` reads it. `.Idempotent` expresses a law. `.MaxSteps` bounds each call. | [Tags](Tags.md#catalogue) |

Expected failures are `Result<T>` values whose error is the library's `Error` enum ([Errors](Errors.md)). There
is no second type parameter for a domain error; a program that needs one returns an enum of outcomes.

## The running example

The page builds one application: a list of parts in stock, each with a button that adds twelve to its
quantity, and a page per part. The sections below show its parts.
The [checked parts project](../../examples/server/checked-parts/neura.toml) contains a working variation with
a [shared record](../../examples/server/checked-parts/contracts/parts.nra), a
[server](../../examples/server/checked-parts/server/main.nra) returning an affected-row count and
a [page](../../examples/server/checked-parts/ui/main.nra) with typed links. From its directory, with the
SDK and browser runtime installed, run these commands.

```sh
neura contracts --check
neura build --target fullstack --update-lock
neura dev --target fullstack
```

The sketch below uses an enum to distinguish two domain outcomes.

<!-- example: check -->
```neura
export const Part = record (id: int64, code: string, quantity: int32);
export const Restock = enum (Restocked(Part), NotFound);
```

`Restock` is the outcome of a restock: `NotFound` is a refusal, and a refusal is a value, not an error.

## The server boundary

A module tagged `.Server(base)` holds endpoints. A function in it tagged `.Endpoint("METHOD path")` is one
endpoint, served at the module's base followed by its path.

<!-- example: fragment: uses the shared types above and a project with a parts migration -->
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
| Method | One of `GET`, `HEAD`, `POST`, `PUT`, `PATCH`, `DELETE`. `GET` and `HEAD` endpoints are queries: they may be cached, retried and fetched ahead, and they must not write: a body that can reach a `sql` island whose statement writes, or a raw `execute` of `Std.Data.Sql`, is a new diagnostic ([E1043](../diagnostics/E1043.md)). The check is early and conservative: a call through a function value reaches every function value of its type, wherever it was made or stored. It does not read SQL text given to a query entry point such as `query_page`; the server host enforces the rule at run time by giving a `GET` or `HEAD` request read-only SQL connections ([Sql](../runtime/Sql.md#read-only-requests)). Every other method is an action, which is never retried on its own. |
| Streams | An endpoint whose result is a `Std.Concurrent.Channel.Receiver<T>` is a stream of `T` values, which must be transferable ([Concurrency](Concurrency.md#6-channels-and-select)). A stream needs a server that keeps a request open, which the [isolation milestone](#platform-milestones) provides. |
| Context | The first parameter may be an `app.RequestContext`: the request, its principal, and the host services of today's `app.Context` (`sql_pool`, `config`, `log`). It is never part of the wire. |
| Binding | Every other parameter binds by name: from a path hole `{name}` first, then from the query for `GET`, `HEAD` and `DELETE`, else from the body. A path hole that names no parameter, a path or query parameter whose type is not `bool`, a fixed-width integer or `string`, and two endpoints of one module with the same method and path shape are errors at the tag. |
| Routing | A request goes to the endpoint of its method whose path matches, and a hole matches any nonempty segment whatever its parameter type; a value the type refuses is a 400, not a reason to try another endpoint. When one path can match two endpoints, the more specific one wins: it has a literal segment wherever the other has one, with the same text, and a literal where the other has a hole, so `GET /parts/search` wins over `GET /parts/{id}`. Two endpoints that can match one path when neither is more specific, such as `GET /{a}/x` and `GET /y/{b}` (both match `/y/x`), are an error ([E1040](../diagnostics/E1040.md)) that names both and the path. |
| Result | `Result<T>`, or a `Receiver<T>` for a stream. `T` has a wire schema: the types of the [contract design](../design/Components030.md#contracts) (`bool`, fixed-width integers, `float64`, `string`, records, enums, optional record fields, `FrozenList`), acyclic. A `FrozenList` crosses an endpoint with at most 10,000 items: a longer one fails to encode, which the server answers with 500, and a `sql` island whose literal `limit:` exceeds 10,000 and whose value is the endpoint's result is an error ([E1041](../diagnostics/E1041.md)). The JSON Schema of the list says `maxItems: 10000`. |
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
| Failure | The type stays `Result<T>`; the set of `Err` values widens. A stream's result `Receiver<T>` becomes `Result<Receiver<T>>` in the browser: a standalone call reads the whole response, and a failed request, a failed response or a record that does not decode is an `Err`, never a stream that looks complete. Through `ui.use_live` the same failures set the hook's state to `Failed`. A browser call can also fail with an `Io` error of kind `TimedOut`, `ConnectionRefused`, `ConnectionReset` or `Cancelled` (the calling component unmounted), or a `Custom` error whose code names a server failure, a version mismatch, or an action whose outcome is unknown because the connection ended after the request was sent ([Error](Stdlib.md#63-error)). Only a query is ever retried; an action never is. |
| What the web image may not contain | An endpoint body; the text of a `sql` island; any function, constant or import reached only from them. The web image is then checked by [E1027](../diagnostics/E1027.md) as today, so a body that survived would be refused by its `sql` or `app` services. |
| Server-only types | `app.RequestContext`, `sql.Pool`, `sql.Connection`, `sql.Transaction`, and any type whose module needs a capability group the web target cannot have, may appear in no signature the web target keeps. A new diagnostic at the type. |
| Secrets | A field or class tagged `.Sensitive` may not be part of an endpoint's result or parameters, at any depth. A new diagnostic at the field, naming the endpoint. |
| Packages | A web target may import a `.Server` module from a package outside its closure, such as the `server` package of the `fullstack` template, and receives only its signatures; every type in them must be in the web target's closure or `Std` (a new diagnostic). Every other import keeps the rule of [E1030](../diagnostics/E1030.md), so endpoint bodies may use the server's own modules and the web target still cannot. |

## Pages and routes

Pages are an enum. A table tagged `.Route` gives each page its URL pattern. The table is the
[`table<K, V>`](ModuleInterfaces.md#tables) of the module interfaces page: total over the enum's
variants, one arm per variant written without its payload, checked for missing and duplicate arms at the literal.

<!-- example: check -->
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

`.Route` applies once per enum to a constant `table<E, string>` literal, the finite table of
[Collections](Collections.md#finite-tables): a missing arm is [E0410](../diagnostics/E0410.md) and a duplicate
arm [E0412](../diagnostics/E0412.md), as for any table. A `.Route` table names each variant: a `_` arm is
E1051. Each arm must name a variant and give a string literal. An invalid route,
ambiguous pattern or second table for the same enum is [E1051](../diagnostics/E1051.md). The compiler checks
each pattern against its variant.

- the path is absolute, and its segments follow today's rules for literals and `{name}` holes;
- every hole names a payload member, and every member that is not optional is a path hole;
- an optional member may be a query parameter `name={name}`; no member is left out;
- every member's type is one a URL can carry: `bool`, a fixed-width integer, or `string`;
- no two patterns can match the same URL. The check uses the members' types: `/parts/{id}` and `/parts/new`
  do not overlap when `id` is an `int64`, since `new` is no `int64`, and do when `id` is a `string`.

A typed router gets all its patterns from the table. It has no `add` method. The unparameterized
`routing.Router()` remains available for existing programs with dynamic routes.

**Link.** A link is a `Page` value. In a template, an `href` hole accepts a value of any enum that has a
`.Route` table; the router writes it through that table in the host's routing mode when the view is committed
(`#/parts/7` under hash routing, `/parts/7` under history routing), as `router.link` asks the page today. Outside a
template, `routing.path(page)` returns the path. `Page.PartEdit { id: 7, tab: "stock" }` is
`/parts/7/edit?tab=stock`; with `tab: nil` it is `/parts/7/edit`. A `string` member is percent-encoded and an
integer is written in decimal. A path field containing the empty string, `.` or `..` uses `!`, `!.` or `!..`
respectively, so browser path normalization preserves its value. A literal exclamation mark in a field
is `%21`. Query fields occur in pattern order, omitting `nil`. An empty string query value keeps its `=`.
Web projects with a route table preserve the encoded path when following a link or reading the address.

**Parse.** `routing.parse<Page>(path)` returns a `Page?`. `/parts/7/edit?tab=stock` gives
`Page.PartEdit { id: 7, tab: "stock" }`; `/parts/7/edit` gives `tab: nil`; `/parts/x` and `/parts/007` give
`nil`, because `x` is not an `int64` and `007` is not the decimal that a link would write. So parsing a link
gives back the page, and every page has exactly one path. Because the table is total and the check is
exhaustive, `parse` and `path` cannot trap.

**Render.** A router (`routing.Router<Page>`) holds the current page as a `Signal<Page?>`, which is `nil` when
the address matches no pattern. A component renders it with an exhaustive `@match`. Adding a page to the enum
makes the table and every such match incomplete, and both are errors:

<!-- example: fragment: the page enum, child components and ui import are declared separately -->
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

`PartDetail` and `PartEditor` are components like `PartList` below. Construct
`last router = new routing.Router<Page>();` during a component mount to follow that root's history until
unmount. Pass `router.page` to the view or read `router.page.get()` in the template.
`router.navigate(page)` pushes an entry and `router.replace(page)` replaces one. A router created outside a
mount starts at `/`. Call `router.attach(root)` to follow a host and `router.close()` to unsubscribe.
[The typed routes example](../../examples/apps/typed-routes.nra) opens an encoded deep link and renders
an exhaustive match on the model host.

## Components

A component is a function tagged `.Component` with a body and one fixed signature returning `ui.View`.
A generic, overloaded or variadic function is rejected ([E1016](../diagnostics/E1016.md)).
The [checked parts project](../../examples/server/checked-parts/ui/main.nra) uses the same list with
an `inventory` query and a detail page.

<!-- example: fragment: uses the PartsApi endpoints, Page routes and Styles declared on this page -->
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
| Calls | A component is used as an element, `<PartList />`, or given to `mount`. Calling it directly or taking an ordinary function value is [E1017](../diagnostics/E1017.md). |
| Parameters | The parameters are the element's attributes, checked by name and type; a parameter with a default may be left out. A parameter of type `ui.View` named `children` receives the element's content, and other `ui.View` parameters receive named slots. |
| Effects | The body may have effects; the template's holes keep the rule of [E1010](../diagnostics/E1010.md). |
| Task | A component, like today's, stays in the task that mounted it ([E0602](../diagnostics/E0602.md)). |

### Update boundaries

`ui.signal(initial)` holds a deeply immutable value ([E0580](../diagnostics/E0580.md)) with the update queue
and loop limit of `ui.State`. `ui.computed(read)` and `ui.effect(body)` track the signals read on the last run.
The original `ui.component` and `ui.slot` functions remain available.

A hole or control head tracks the signals read during its evaluation, including through helpers
and separately declared factories. Reading a signal in setup supplies a snapshot. An observer
replaces its dependencies as branches change. If the host refuses the commit, the old view and
its subscriptions survive. See the [indirect read tests](../../tests/stdlib/ui-state/indirect.nra).

When a control head changes, its branch or keyed loop is evaluated again. At the same component
site under the same key, equal integer, Boolean and string arguments and identical signal or computed sources retain the
mounted child, its state and listeners. Changed arguments and newly evaluated closures or projected content
can require a fresh setup. To update a child independently, pass a signal and read it in that
child. Projected content and live expressions use retained closures. Use a `FrozenList` for an
escaping collection because a local array cannot outlive its owner ([E0451](../diagnostics/E0451.md)).

The reconciler follows dirty descendants. A fixed-shape leaf at any depth can update its own
nodes and handlers. For a keyed permutation of retained components it checks membership by
component and key, keeps a longest increasing subsequence still and moves the other wrappers.
A change in membership or shape falls back to general reconciliation. A single replacement in
a `Controls.list` can retain unchanged item views when lowering proves the key and flat factory
depend only on immutable input. A changed key, an intervening edit or an unproved callback
takes the general path. The [list tests](../../tests/stdlib/ui-state/projections.nra) cover
duplicate keys, mutable reads and delivery to the updated closure.

### Endpoint hooks

Pass an endpoint directly, for example `ui.use_query(PartsApi.get, id)`, `ui.use_live(PartsApi.changes, id)`
or `ui.use_action(PartsApi.restock)`. Supply the action arguments to `run(...)` or `handler(...)`.
Mounted generated clients run transport as cancellable commands. The latest request owns the visible
result. An earlier successful action still invalidates its queries. Unmounting cancels pending work
and closes streams. Cancellation cannot undo an action that reached the server.

GET and HEAD can retry one transient failure. Actions never retry automatically. General callbacks and
direct calls outside hooks execute on the calling task. See [endpoint hooks](../apps/Components.md#endpoint-hooks)
for the supported callback form, retries, loading and cancellation states, and live stream behavior.

## Template additions

| Form | Meaning |
| --- | --- |
| `on:submit(prevent_default)={send}` | Event options in parentheses after the event name: `prevent_default`, `stop_propagation`, `capture`, `passive`, `once`. A duplicate, an option the event does not support, and `passive` with `prevent_default` are errors. `neura check --fix` migrates the old dot form ([E1018](../diagnostics/E1018.md)). |
| `@match (value) { Pattern => { ... }, ... }` | Exhaustive, with the patterns and coverage of `match`. |
| `@for (...) { ... } @empty { ... }` | The `@empty` branch renders when the source has no items. |
| `bind:value={signal}`, `bind:checked={signal}` | Bind a writable string signal to `value` on an `input`, `textarea` or `select`, or a Boolean signal to `checked` on an `input`. These supply their own `input` and `change` handlers respectively. |
| `class:name={condition}` | Adds the class `name` while the condition holds. `class:Styles.low` names a member of a `.Scoped` stylesheet. |
| `<PartList />`, `<Card title="Bolts">...</Card>` | A tag that starts with an upper-case letter is a component in scope. Lower-case tags stay HTML and SVG elements. |
| `<slot:header>...</slot:header>` | Inside a component element: the content of the component's `ui.View` parameter `header`. |

## Scoped stylesheets

Tag a stylesheet with `.Scoped` to rename its local selectors.

<!-- example: check -->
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
with `css from "./parts.css"`. `neura check --fix` rewrites the retired `css.module` form ([E1019](../diagnostics/E1019.md)).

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
| `.Sensitive` | classes, fields and values | Rejected at any depth in endpoint parameters or results ([E1041](../diagnostics/E1041.md)). |
| `.MaxSteps(steps: integer)` | functions, methods | The [per-call step budget](Tags.md#resource-management) on any function. On an endpoint it caps the steps of the application call, including all tasks running during its scope, through a [budgeted scope](../runtime/NVR.md#scheduler-operations-15) (NVR 1.20) instead of the per-call `STEP` section, so a server image keeps its tiers. A per-call limit on a function the endpoint calls still applies; each traps at its own limit. |

Tag arguments stay literals and qualified names ([Tags](Tags.md#syntax)): a duration is a number of seconds.

## With module interfaces and compile-time evaluation

These rules hold where application code meets [module interfaces](ModuleInterfaces.md) and
[compile-time evaluation](Comptime.md); `tests/server/cross_features.py` checks each one.

| Where | Rule |
| --- | --- |
| Server modules | A `.Server` or `.Bridge` module is a complete closed module: it is bound with `const` (an open module could be extended, which would change its endpoints), takes no module parameters and declares no requirement ([E1040](../diagnostics/E1040.md); a requirement that is not an endpoint is the incomplete module of E0434). An endpoint is neither a bodiless requirement nor a function template (E1040). A server module may fulfil a contract and be passed as a module handle; that adds no endpoint. The endpoint contracts in `contracts.lock` and a module's `module.digest` stay separate records. |
| Opaque types | An `.Opaque` value never crosses a generated encoding: an endpoint's wire schema, a SQL row or parameter, a route parameter, or a `Std.Reflect` generic whose type argument holds it at any depth, a class's fields included (E0403). The generated code would read and write the representation and publish it beyond the program, so the rule holds inside the declaring module too, except that a SQL parameter written there is the module's own representation. The module exports a conversion, and the converted value crosses. Session and context values are strings, which an opaque value is not outside its module. |
| Read-only queries | The write check of a `GET` or `HEAD` endpoint ([E1043](../diagnostics/E1043.md)) follows a call through a module parameter, a module handle or an injected handle to every linked provider of the requirement. An injected provider itself runs in its own session, which has no SQL pools. |
| Compile time | A SQL island, a call of an endpoint (a request to the server on a web or desktop target, so refused on every target), the request context, a session change and every other host request are E1501 at compile time. A `comptime` value is a constant at run time, usable in an endpoint and in a SQL hole. The declaration check of a function template (Comptime.md, Untaken branches) is a discarded copy without the application tags, so it registers no endpoint, route or component. |
| Live holes | A factory with live (watched) holes subscribes to state when it renders, so a function that renders one is not `.Pure` (E0917), allocates (E1410) and may trap (E1411). A parameterized module may render one over state it is given; it still holds no state of its own (E0404). |
| Build output | `neura build --project` forwards `--verbose` and `--progress` to the server and web builds of an application, and reports their stages as any other build. |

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

### Calling an endpoint

Send `Neura-Version` on every request. A missing, repeated or different version yields 409 before validation.
A GET of the sample inventory uses `/api/parts/` including the trailing slash. A POST to
`/api/parts/1/restock` takes a JSON object such as `{"amount":12}`. Each named input is required once.
Invalid parameters give 400. HEAD puts the whole percent-encoded JSON result in the `Neura-Result` response
header, which the header-size limits of clients and proxies bound (often 8 to 16 KiB) and which proxies
and access logs may record: keep a HEAD result small and free of private data. Streams use
`application/x-ndjson` and cannot use HEAD. The server host's request deadline and response limits still apply.
The client escapes the empty string, dot and double dot in a path as `!`, `!.` and `!..` to avoid URL normalization.
A literal exclamation mark is percent-encoded.

Every endpoint declares `.Public` or declares or inherits `.Auth`. An anonymous public call has an
empty principal. A protected call requires the policy's principal before its validator and body run.
Set the host's `origin` to the deployment's origins so that a state-changing call's `Origin` is checked
against them rather than against the request's `Host` ([Origins](../runtime/ServerHost.md#origins-and-host-names)).
A GET or HEAD handler's SQL connections are read-only at the database whatever its code does
([Sql](../runtime/Sql.md#read-only-requests)). For managed sessions configure `sessions.origin` in the host. The application supplies its verifier
to `context.login_with(policy, verify)`. The host issues and validates opaque HttpOnly cookies,
rotates them on login and renewal and revokes them on logout. The host checks the origin of cookie
actions. See [endpoint sessions](../runtime/ServerHost.md#endpoint-sessions) for HTTPS, loopback
development, storage, expiry, capabilities and the compatible `auth.staff.token` and
`auth.staff.principal` configuration. Provision credentials outside source control.

A cacheable public query sends `Cache-Control: private, max-age=N` and varies on the contract version,
query revision, cookie and authorization. Authenticated replies and session changes use
`private, no-store`. A successful action advances the revision of each named query in this client and
refreshes mounted observers. A session change refreshes all of them. Other clients keep their own HTTP
caches until expiry. A failed action can return `http.OutcomeUnknown`. Check application state before
submitting it again.

A desktop operation named `add` in `.Bridge("stock")` uses the operation id `stock.add`. List that id in
the desktop registry and grant the web target `bridge`. The compiler generates the native dispatcher and
sends the named arguments as JSON over the [desktop channel](../apps/Desktop.md#bridge-calls-in-the-child).
These operations use `.Public` and `Result<T>`. HTTP contexts, policies, caching and streams are unavailable
on this channel. The host still checks the registry and window origin.

### Checking a contract

A project build of a server, fullstack or desktop target whose program has endpoints requires
`contracts.lock` at the project root: when it is missing the build fails with
[E1042](../diagnostics/E1042.md) and names the command that creates it. `neura build --project <directory>
--target <name> --update-lock` creates or replaces it together with `neura.lock`, after checking the new
contracts against the old lock, so `--update-lock` cannot accept a breaking change either. Check the lock in.
Desktop `.Bridge` operations are pinned in the same lock.

`neura contracts --project <directory>` prints the contracts and writes nothing; `--write` replaces
`contracts.lock` after the same check, `--openapi` prints OpenAPI 3.1 and `-o api.json` writes it. Given
source files instead of a project, the lock is the one beside the first file, which only `--write` creates.
Use `--check` in CI to require an exact lock. A malformed lock is E1042 and names the entry and key. Newly optional record fields are
compatible. Removing a field or changing an endpoint's method, path, policy, binding or result needs a
higher module version ([E1042](../diagnostics/E1042.md)). A build of a shared `.nir` retains the
original declarations. To inspect the projection, use `neura emit-ir --app-target=web --no-optimize`
with the page file, or `--app-target=server` with the service entry.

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
| NeuraIR | Validates the new tags and checks routes, endpoints, components, scoped members and `sql` islands against the migration schema. For each target, partitions the linked program: the web target keeps endpoint signatures with call bodies and loses everything reached only from server bodies. The web target's NeuraIR holds no endpoint body, no `sql` island text, and no function, constant or import reached only from them. Lowers islands to `Std.Data.Sql` calls, components and templates to library calls. These tags affect emitted operations as described in [Project](../Project.md). Written as `.nir` with the tags; a `.nir` of a shared package keeps the bodies, and the partition happens when a target is built. | Per-target NeuraIR in which no operation needs a source-level rule |
| IR optimization | Nothing new. Preserves the call order, effects and traps of the endpoint stubs, the generated row readers and the dispatch. | |
| IRtoNeuronConversion | Calls, branches and constants implement the adapters. A budgeted task scope passes a `uint64` operand to `scope-enter`. The only budgeted task scope valid NeuraIR holds (the verifier refuses any other, also in a `.nir` file) is lowering's wrapper: the whole body of an `.Endpoint` function, without a handle, whose budget equals its `.MaxSteps` steps; only that wrapper replaces the function's per-call `STEP` limit. | Images as today |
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

## Platform milestones

The following table keeps the release gates. The [project tools](../apps/Projects.md) implement paired
builds, development reloads, standalone packaging and opt-in [server rendering](../apps/Projects.md#server-rendering).
The host runs the public web image up to its first commit. The browser validates a route- and image-bound
continuation, attaches handlers to matching nodes and resumes after the commit. A DOM mismatch rebuilds
the nodes from the saved commit. An incompatible continuation starts a fresh client. Unsupported initial
work, including network requests, falls back to the client. [Worker reuse](../runtime/ServerHost.md)
is opt-in and creates a fresh VM per assignment. [SQL-backed jobs and streamed uploads](../runtime/Sql.md#jobs-and-streamed-uploads)
use application transactions. [Browser traces](../runtime/Providers.md#browser-traces) connect permitted
host calls to server traces, including their SQL calls. Complete replay under concurrent scheduling
and native Windows deployment qualification remain open.

| Milestone | Scope | Gate |
| --- | --- | --- |
| One origin | The server host serves a verified web bundle with history fallback beside the API; a `fullstack` target builds both. | The `fullstack` template's page and API answer on one origin in headless Chromium and Firefox, with no Python on the path. |
| Development server | `neura dev` runs the web and server targets together on one port. | An edit to a page, a stylesheet and an endpoint is picked up in one session, each checked in the browsers. |
| Standalone build | One executable holding the host, the server image, the web bundle and the migrations. | It runs on a clean container image and serves the example. |
| Isolation | Workers reused under a proved reset of the NVM, beside today's process per request; long-lived connections for streams. Status: `--worker-requests` reuses workers opt-in with a fresh NVM per request but no proved reset, and gives up per-request process isolation ([ServerHost](../runtime/ServerHost.md#reusing-worker-processes)). | Repeated runs under load, with injected traps, show no state from one request in the next and the same responses as process-per-request workers. |
| Server rendering | The server writes a page's first HTML; the browser takes it over without rendering it again. | The rendered HTML matches the browser's first commit for every page of the example. |
| Browser runtime | A smaller release runtime, and commits that touch only the holes a signal change reaches. | Budgets B-W1, B-W5 and B-W6 of [Apps030](../design/Apps030.md#budgets) are met in headless Chromium and Firefox. |
| Authentication | Sessions, cookies and principals behind `.Auth`. | A request without a principal never reaches an `.Auth` body; cross-site actions are refused. |
| Jobs and storage | Background jobs that a transaction enqueues; uploads streamed to storage. | A job enqueued in a rolled-back transaction never runs. |
| Observability | Trace context across browser, server and SQL. | One recorded browser action replays with its server request and queries. |
| Manifest | A `fullstack` target kind in `neura.toml`, with web and server capabilities listed apart. | E1027 checks each image against its own groups. |

### Local verification

The [project browser test](../../tests/project/browser-check.py) runs the compiled parts application
with a temporary SQLite database. It navigates to both signed 64-bit ID limits, verifies a denied write,
then supplies a test session and checks that restocking updates the intended row in the page and database.
The same test exercises the template's page, stylesheet and API reloads on one origin.

The same browsers verified that a server-rendered history route and an empty client page reach the
same state after input, keyed moves and navigation. A separate probe clicks once before module evaluation
and once while loading. It checks element identity, stale or truncated continuations and mismatched markup.
The [session tests](../../tests/server/sessions.py) cover individual principals, renewal races, revocation,
isolation and cookie restrictions over local HTTP and HTTPS.

### Browser measurements

On December 12, 2026, [bench-web.py](../../tests/apps/web/bench-web.py) ran the pinned Emscripten 7.0.0
release runtime on a 12-core Apple M2 Pro, macOS 26.3.1 arm64. The browsers were headless Chrome
158.0.8127.109 and Firefox 162.0. Each workload measures 200 clicks on a 1,000-row list, from click
dispatch to `neura:commit-end`. The component list also reverses 50 times. Times are in milliseconds.
The machine was shared. The build's other test workers were paused during the final measurement.
Load averages ranged from 7 to 39 before and 15 to 21 after. The results depend on contention.

| Browser and run | Row median | Row p95 | List median | List p95 | Reverse median | Reverse p95 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Chrome before | 5.3 | 10.9 | 384.1 | 427.7 | 258.6 | 640.4 |
| Chrome after | 1.0 | 1.9 | 1.6 | 3.5 | 11.7 | 32.1 |
| Firefox before | 8 | 30 | 531 | 1,237 | 471 | 1,084 |
| Firefox after | 2 | 3 | 4 | 11 | 26 | 39 |

Both workloads met B-W5 and the reversals met B-W6 in the final run. Intermediate builds showed
substantial variance. While the repository suite was running, reversal p95 reached 96 ms in Chrome and
339 ms in Firefox. A later isolated run before the last move-encoding change measured 36 and 67 ms.
The budget is sensitive to the time the browser has available to run each slice.

Chrome reported the 80 ms positive control and
zero long tasks during the measured clicks and reversals. Firefox did not expose long-task entries.
The separate WebAssembly host test can still exceed 50 ms on an explicit proof of the clock fixture.

[Browser size checks](../../scripts/check-web-size.py) measured 1,367,711 bytes for `nvm.wasm`
(331,052 at Brotli level 11), 40,933 bytes for `nvm.js` (9,796 compressed), and 467,116 compressed
bytes across the 12 initial files of the stock web bundle. All three fit B-W1 through B-W3.
[Cold-load measurements](../../tests/apps/web/bench-load.py) use 30 fresh profiles per configuration.
The stock page measured just before the last move-encoding change used 467,325 compressed bytes.
With test workers paused, Chrome measured 243.7 ms median and 298.5 ms p95, or 773.9 and 1,001.3 ms
at four times CPU throttling. Firefox measured 230 and 274 ms. These met provisional B-W4. Under
heavy contention a separate Firefox run measured 2,509 and 4,340 ms, exceeding the target.
Safari and throttled Firefox were not measured.

The model counter at 100 updates used 56,403 steps and peaked at 2,359 heap cells. Its additional
observer and ownership checks cost 8.6% more steps than the recorded B-W8 baseline. The model list
at ten updates used 347,533 steps and peaked at 63,153 cells. The [browser soak](../../tests/apps/web/retained.py)
ran 10,000 mount and unmount cycles and 100,000 clicks per browser. At cycles 100 and 10,000 the
active root held four nodes, two listeners, one template, one subscriber and no queued events in each
browser. Both samples had 289 reachable VM handles. Reachable cells went from 3,704 to 3,706, including
3,033 and 3,035 bytes of text respectively. The displayed count grew from 1000 to 100000. This is
two additional text cells under the literal B-W9 comparison, with equal non-text storage.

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

## Departures from the proposal

The proposal as first written asked for the following, and this branch does not deliver it or does it
differently.

1. **Run-time string-pattern routing was to be retired and is kept.** `routing.Router()` and
   `Router.add(pattern, make)` of `Std.Ui.Routing` (`stdlib/std/ui/routing.nra`) still add a route by a
   pattern string at run time, with the trap on an invalid or ambiguous pattern. The typed page table is
   added beside it.
2. **`ui.component` and `ui.slot` were to be replaced and are kept.** `ui.component<T>(state, render)` and
   `ui.slot(child)` remain in `Std.Ui` (`stdlib/std/ui.nra`). The `.Component` tag is added beside them.
3. **The in-process test application is not implemented.** Nothing runs a server and components together on
   the model host. A component is tested on `Std.Ui.ModelHost`, and an endpoint through the server host or
   a browser.
4. **`.Auth` does not make `context.principal` non-optional.** `RequestContext.principal` is always a
   `string` (`stdlib/std/app.nra`), empty for an open endpoint. A body under `.Auth` can rely on the host
   having refused an anonymous request, but the type does not say so.
5. **A query is retried once, and an action is never sent again.** The proposal said only that a query is
   retried. `Std.Net.EndpointClient.exchange` (`stdlib/std/net/endpoint-client.nra`) sends a `GET` or `HEAD`
   a second time, once, after 100 ms, when the first attempt failed with a timeout, a refused or reset
   connection, an unknown outcome or a busy or unprocessed answer, or when the status was 502, 503 or 504.
   With `Retry-After` of a single digit from 0 to 5 it waits that many seconds, and with any other value it
   does not retry. Any other method is sent once: a timed-out action fails with the custom error
   `http.OutcomeUnknown`, and a lost reply refreshes the observers without submitting the action again
   (`stdlib/std/net/endpoint-tasks.nra`). `hosts/web/fetch.mjs` retries nothing.
6. **Running the same queries on SQLite and PostgreSQL is not demonstrated.** Phase 4's check asked for it.
   `tests/server/sql_islands.py` builds the program against PostgreSQL and compares the emitted SQL
   description with the SQLite one, but no test runs a query on both databases and compares the results.
7. **A `.nir` input is a trusted toolchain input.** `neura build x.nir` skips lowering, where the checks on
   endpoints run (for example the write check of a query, E1043, in `src/neura-ir/lowering.cpp`). A `.nir`
   without the `sql.write` attribute, with renamed route codecs, or carrying a `$endpoint_adapter` module is
   not checked again for those properties; only the NeuraIR verifier runs.
8. **Streams have no concurrency cap of their own.** An endpoint that returns a stream holds one worker of
   the server host until it ends or reaches the request deadline. The limits are the host's `--max-workers`
   and, for HTTP/2, `--max-streams` per connection. No limit applies to one client or principal, so a client
   can occupy every worker with open streams ([ServerHost](../runtime/ServerHost.md)).

## Deferred

| Construct | Reason |
| --- | --- |
| `.Layout` | Persistent layouts need nested routes, which the page enum does not model yet. |
| `.Island`, hydration modes | Depend on the server rendering milestone. |
| `.RateLimit` | A host policy, not a language contract; first needs long-lived server state. |
| `.Isolation`, `.Actor` | Depend on the isolation milestone; the execution boundary is a host setting until then. |
| `.ServerOnly`, `.ClientOnly` | The partition and E1030 already keep server code out of the web image. |
| `.Idempotent` on an action, to allow a retry | It stays reserved. An action has effects, such as a write through SQL, so it is not `.Pure` and no [law](ModuleInterfaces.md#laws-as-the-modules-contract) can state its idempotence; nothing checks the promise, so no action is retried. |
| `.Untrusted` | Reserved today; a taint check is a separate proposal. |
| `.Header`, `.Cookie` | Request fields stay on the context (decision 9). |
| `.Hydrate`, `.Job`, `.Cron`, `.MaxBody`, `.Secret` | Platform features of later milestones, not part of this contract. |
| Typed pool handles such as `sql.Pool<"main">` | The `pool:` argument names the schema. |
| The streaming cursor result of `sql` | `Connection.open_cursor` remains for streaming. |
| Binary wire format | JSON first; a second format needs its own compatibility rules. |
| Element references, `@for` with an index, keyframes as members | Not needed by the first phases. |
| Optimistic updates, form helpers | Library work after `use_action`. |
