# `Std.Ui.Routing`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Ui.Routing`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Ui.Routing`](#exported-declarations)
- [State and components](https://github.com/libneura/neura/blob/main/docs/apps/Components.md#routing)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Routing** · [`export const Params = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L18)
  The parameter values of a matched route, by name, percent-decoded. Tagged `.Immutable`.
- **Routing.Params** · [`export const get = func(name: string) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L29)
  The value of the parameter `name`; traps when the route has no such parameter.
- **Routing.Params** · [`export const has = func(name: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L38)
  Reports whether the route has a parameter `name`.
- **Routing.Params** · [`export const count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L41)
  The number of parameters.
- **Routing.Params** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L44)
  `{name=value, ...}` in the pattern's order.
- **Routing.Params** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L56)
  Other parameters with equal names and values in the same order.
- **Routing.Params** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L64)
  The hash of the text.
- **Routing** · [`export const Location = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L70)
  Where the router is: the path, the query after `?`, the pattern it matched (empty when none did) and the route's parameters. Tagged `.Immutable`.
- **Routing.Location** · [`export last path: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L71)
- **Routing.Location** · [`export last query: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L72)
- **Routing.Location** · [`export last route: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L73)
- **Routing.Location** · [`export last params: Params`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L74)
- **Routing.Location** · [`export const matched = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L85)
  Reports whether a route matched.
- **Routing.Location** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L88)
  The path, with `?` and the query when there is one.
- **Routing.Location** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L93)
  Another location with the same path, query and route.
- **Routing.Location** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L101)
  Combines the hashes of the path, query and route.
- **Routing** · [`export const PageRouter = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L122)
  The typed router behind `Router<Page>`. The compiler supplies both functions from the page enum's checked route table. The initial path is / until attached to a root. Tagged `.NotThreadSafe`.
- **Routing.PageRouter** · [`export last page: ui.Signal<T?>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L129)
  The current page, or nil when no pattern matches.
- **Routing.PageRouter** · [`export const init = func(parse_page: func(string) -> T?, page_path: func(T) -> string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L132)
  Starts with the page at the root path.
- **Routing.PageRouter** · [`export const attach = func(root: ui.Root)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L148)
  Follows the root's current location and subsequent back and forward events.
- **Routing.PageRouter** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L163)
  Unsubscribes from navigation. Repeated calls are harmless.
- **Routing.PageRouter** · [`export const navigate = func(next: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L172)
  Pushes a new history entry and updates the current page.
- **Routing.PageRouter** · [`export const replace = func(next: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L183)
  Replaces this history entry and updates the current page.
- **Routing.PageRouter** · [`export const link = func(destination: T) -> ui.Url`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L194)
  Returns the link in the attached host's routing mode, defaulting to hash routing.
- **Routing.PageRouter** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L204)
  Names the router.
- **Routing** · [`export const Router = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L210)
  Paths to components, and the location that chooses one. Build it, `add` the routes, and mount `component()` (or embed it with `ui.slot`). Tagged `.NotThreadSafe`.
- **Routing.Router** · [`export last location: ui.State<Location>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L215)
  The current location; the router's component renders it.
- **Routing.Router** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L226)
  A router with no routes, at `/`.
- **Routing.Router** · [`export const add = func(pattern: string, make: func(Params) -> ui.Component)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L235)
  Adds a route. `pattern` is absolute, with literal segments and `{name}` parameters of distinct names (`/`, `/parts`, `/parts/{id}`). An invalid pattern, or one with the same shape as an earlier route (`/{a}` after `/{b}`), traps. `make` is retained.
- **Routing.Router** · [`export const otherwise = func(make: func(string) -> ui.Component)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L249)
  Sets the component shown when no route matches; it receives the path. The default shows an empty, hidden element. `make` is retained.
- **Routing.Router** · [`export const component = func -> ui.Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L256)
  The router's component, made on the first call. It embeds the component of the current route.
- **Routing.Router** · [`export const navigate = func(path: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L279)
  Goes to `path`: adds a history entry when the router is mounted on a host that keeps history, and sets the location. `path` is absolute and may end with a query; an invalid path traps.
- **Routing.Router** · [`export const replace = func(path: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L289)
  As `navigate`, but replaces the current history entry.
- **Routing.Router** · [`export const link = func(path: string) -> ui.Url`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L300)
  The `href` of a link to `path`: the host's form when mounted on a host that keeps history (`#/parts/7` for hash routing), and the hash form otherwise.
- **Routing.Router** · [`export const href = func(path: string) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L303)
  The text of `link(path)`.
- **Routing.Router** · [`export const on_link = func(path: string) -> func(ui.ClickEvent) -> void`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L314)
  A click handler that navigates to `path`; bind it with `on:click(prevent_default)` on the link whose `href` is `link(path)`.
- **Routing.Router** · [`export const resolve = func(path: string) -> Location`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L324)
  The location `path` resolves to with the current routes: the route that matches it, a literal segment winning over a parameter, and its parameters.
- **Routing.Router** · [`export const route_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L363)
  The number of routes.
- **Routing.Router** · [`export const current_page = func -> ui.Component?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L366)
  The component of the current route as last rendered, or nil before the first render.
- **Routing.Router** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/routing.nra#L429)
  `Router(` the number of routes `, at ` the location `)`.
<!-- END SOURCE API -->

## Detailed contracts

- `Router` maps absolute path patterns with `{name}` parameters to components; a literal segment wins over a parameter, and two routes of one shape trap when added.
- Mounted on a `ui.HistoryHost` the router starts at the host's location, pushes and replaces entries, and follows back and forward as turns; `link(path)` is in the host's routing mode.
- Task safety: a router belongs to the task that made it.
