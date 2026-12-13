# `Std.Net.EndpointStreams`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Generated browser clients use `stream` for endpoints that return a channel of values encoded as newline-delimited JSON.

Import this module as `Std.Net.EndpointStreams`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-streams.nra) defines the shipped declarations.

## API and shared contracts

- [Exported declarations for `Std.Net.EndpointStreams`](#exported-declarations)
- [Detailed contracts](#detailed-contracts)
- [Endpoint hooks](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md#endpoint-hooks)
- [Channels](Stdlib-Concurrent-Channel)
- [Browser client](Stdlib-Net-EndpointClient)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **EndpointStreams** · [`export const stream = func<T>(method: string, path: string, version: string, body: json.JsonValue, name: string, decode: func(string) -> Result<T>, invalidate: (func() -> void)? = nil) -> channels.Receiver<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-streams.nra#L199)
  Opens one NDJSON endpoint. A live hook requests the next record only after the current one has been decoded and published.
- **EndpointStreams** · [`export const fetch_all = func<T>(method: string, path: string, version: string, body: json.JsonValue, name: string, decode: func(string) -> Result<T>, invalidate: (func() -> void)? = nil) -> Result<channels.Receiver<T>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-streams.nra#L230)
  A standalone call of an NDJSON endpoint: reads the whole response and returns its records in a closed channel. A failed request, a failed response or a record that does not decode is an Err, so a failure is never mistaken for a stream that ended.
- **EndpointStreams** · [`export const failed = func<T>(problem: errors.Error) -> channels.Receiver<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/endpoint-streams.nra#L252)
  The stream of a request that could not be made. Inside use_live it fails the hook's state with the error; the returned channel is closed and empty.
<!-- END SOURCE API -->

## Detailed contracts

- A mounted live hook reads one record at a time. Its component decodes and publishes each record before the next read starts. Cancelling the hook closes the receiver and stops the pending read.
- A standalone call fetches a bounded response and decodes its nonempty lines in order. Decoding stops at the first invalid record. The returned receiver contains the values decoded so far and closes after those values are drained.
