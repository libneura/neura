# `Std.App.Endpoints`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Compiler-generated HTTP handlers use this module to match paths, bind parameters and build responses.

Import this module as `Std.App.Endpoints`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra) defines the shipped declarations.

## API and shared contracts

- [Exported declarations for `Std.App.Endpoints`](#exported-declarations)
- [Detailed contracts](#detailed-contracts)
- [The server boundary](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md#the-server-boundary)
- [Endpoint sessions](Server-Host#endpoint-sessions)
- [Browser client](Stdlib-Net-EndpointClient)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Endpoints** · [`export const reply = func(status: int) -> Result<app.Response>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra#L12)
- **Endpoints** · [`export const success = func(request: app.Request, text: string, age: string, head: bool) -> Result<app.Response>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra#L15)
- **Endpoints** · [`export const matches = func(pattern: string, path: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra#L28)
- **Endpoints** · [`export const accepts = func(request: app.Request, version: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra#L61)
- **Endpoints** · [`export const same_origin = func(request: app.Request) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra#L64)
- **Endpoints** · [`export const principal = func(policy: string) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra#L72)
  Resolve the principal against the assigned request in the host. Fail closed.
- **Endpoints** · [`export const body = func(request: app.Request) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra#L81)
- **Endpoints** · [`export const field = func(value: json.JsonValue, name: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra#L84)
- **Endpoints** · [`export const parameter = func(request: app.Request, name: string, index: int, text: bool) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/endpoints.nra#L107)
<!-- END SOURCE API -->

## Detailed contracts

- `matches` requires a nonempty segment for each path parameter. `parameter` rejects a missing or repeated query parameter, and `field` requires exactly one occurrence of the named JSON field.
- `accepts` checks the request's `Neura-Version` header. `principal` asks the host to resolve a policy against the assigned request and returns an empty string on failure.
- `success` sends JSON and the request ID. For `HEAD` it puts the percent-encoded result in `Neura-Result` and leaves the response body empty.
