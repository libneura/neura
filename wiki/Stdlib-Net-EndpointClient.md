# `Std.Net.EndpointClient`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Generated browser clients use this module to encode typed HTTP calls and track which queries need refreshing.

Import this module as `Std.Net.EndpointClient`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra) defines the shipped declarations.

## API and shared contracts

- [Exported declarations for `Std.Net.EndpointClient`](#exported-declarations)
- [Detailed contracts](#detailed-contracts)
- [Calling an endpoint](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md#calling-an-endpoint)
- [HTTP dispatch](Stdlib-App-Endpoints)
- [Component tasks](Stdlib-Net-EndpointTasks)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **EndpointClient** · [`export const observe = func(name: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L28)
  Records a query dependency, including calls served from a cache.
- **EndpointClient** · [`export const invalidate = func(name: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L33)
  Schedules refreshes for the mounted queries that read this endpoint.
- **EndpointClient** · [`export const component = func(value: json.JsonValue, path: bool) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L45)
- **EndpointClient** · [`export const Wire = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L59)
  Keep the encoded exchange transferable. No component, codec, handler, cache table or mutable input/output list is accessed by a worker. Tagged `.Immutable`.
- **EndpointClient.Wire** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L66)
- **EndpointClient** · [`export const Reply = enum (Ok(string, bool), Failed(errors.PortableError))`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L69)
- **EndpointClient** · [`export const encode = func(method: string, path: string, version: string, body: json.JsonValue, name: string) -> Wire`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L71)
- **EndpointClient** · [`export const exchange = func(wire: Wire) -> Reply`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L107)
- **EndpointClient** · [`export const unpack = func(reply: Reply) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L156)
  Session changes affect every query, including those that have yet to receive a first answer.
- **EndpointClient** · [`export const call = func(method: string, path: string, version: string, body: json.JsonValue, name: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-client.nra#L171)
<!-- END SOURCE API -->

## Detailed contracts

- `encode` captures the method, path, version, body and revision in an immutable `Wire` value. `GET`, `HEAD` and `DELETE` carry their arguments in the URL.
- `exchange` may retry a `GET` or `HEAD` once after a transient failure. Actions are submitted once. An action timeout can leave the result unknown, reported as `http.OutcomeUnknown`.
- `observe` records a query dependency even on a cache hit. `invalidate` advances the endpoint's revision and schedules refreshes for its observers. When an action reports a session change, `unpack` invalidates all observed queries.
