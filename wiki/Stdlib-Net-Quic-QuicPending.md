# `Std.Net.Quic.QuicPending`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Quic.QuicPending`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-pending.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Quic.QuicPending`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Std.Concurrent.Pending](Stdlib-Concurrent-Pending): what each operation returns
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **QuicPending** · [`export let start_read = func(stream: QuicStream, maximum: int) -> pending.Pending<Result<Optional<uint8[list]>>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-pending.nra#L28)
  Starts `stream.read(maximum)`, or `stream.read(maximum, timeout)`. Tagged `.NoDiscard`.
- **QuicPending** · [`export let start_write = func(stream: QuicStream, data: uint8[list]) -> pending.Pending<Result<Unit>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-pending.nra#L35)
  Starts `stream.write(data)`, or `stream.write(data, timeout)`. Tagged `.NoDiscard`.
- **QuicPending** · [`export let start_accept_stream = func(connection: QuicConnection) -> pending.Pending<Result<QuicStream>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-pending.nra#L42)
  Starts `connection.accept()`, or its form with a timeout: the next stream the peer opens. Tagged `.NoDiscard`.
- **QuicPending** · [`export let start_accept = func(endpoint: QuicEndpoint) -> pending.Pending<Result<QuicConnection>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-pending.nra#L49)
  Starts `endpoint.accept()`, or `endpoint.accept_within(timeout)`: the next connection. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments and [Concurrency, section 6.1](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md#61-waiting-for-a-host-request-in-a-select). This module was added in 0.3.1. The source and the [language status](Status) identify shipped behavior.
