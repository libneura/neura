# `Std.Net.EndpointTasks`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Use a prepared endpoint call to run a request in a component's command loop or wait for it directly.

Import this module as `Std.Net.EndpointTasks`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-tasks.nra) defines the shipped declarations.

## API and shared contracts

- [Exported declarations for `Std.Net.EndpointTasks`](#exported-declarations)
- [Detailed contracts](#detailed-contracts)
- [Endpoint hooks](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md#endpoint-hooks)
- [UI commands](Stdlib-Ui-Commands)
- [Desktop bridge](Stdlib-Net-Bridge)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **EndpointTasks** · [`export const prepare = func<T>(method: string, path: string, version: string, body: json.JsonValue, name: string, decode: func(string) -> Result<T>, invalidate: func() -> void) -> ui.Prepared<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-tasks.nra#L85)
  Binds a generated request and decoder. A direct call waits for its result.
- **EndpointTasks** · [`export const prepare_exchange = func<T>(exchange: func() -> client.Reply, decode: func(string) -> Result<T>, invalidate: func() -> void) -> ui.Prepared<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-tasks.nra#L92)
  Binds a task-safe transport to its decoder and invalidations on the owning task.
- **EndpointTasks** · [`export const send = func<T>(request: ui.Prepared<T>) -> Result<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-tasks.nra#L100)
<!-- END SOURCE API -->

## Detailed contracts

- `prepare` encodes an HTTP request. `prepare_exchange` accepts a task-safe exchange function. Both bind a decoder and an invalidation callback to the resulting `Std.Ui.Prepared<T>`.
- A component can launch the exchange in a child task. Decoding and invalidation run on the owning UI task. A direct `send` waits for the result.
- Cancellation or a lost reply can follow a committed action. When the outcome is unknown the callback refreshes affected queries without resubmitting the action.
