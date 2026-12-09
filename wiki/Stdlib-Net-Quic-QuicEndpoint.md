# `Std.Net.Quic.QuicEndpoint`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Quic.QuicEndpoint`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-endpoint.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Quic.QuicEndpoint`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **QuicEndpoint** · [`export const QuicEndpoint = class implements Listener<SocketAddr, QuicConnection>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-endpoint.nra#L29)
  A listening QUIC endpoint. Made by `bind` of this module; its constructor is internal. Tagged `.Immutable`.
- **QuicEndpoint.QuicEndpoint** · [`export const address = func -> SocketAddr`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-endpoint.nra#L50)
  The bound address.
- **QuicEndpoint.QuicEndpoint** · [`export const accept = func -> Result<QuicConnection>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-endpoint.nra#L55)
  Waits for the next connection and completes its handshake within the configured handshake timeout (`Listener`). Tagged `.NoDiscard`.
- **QuicEndpoint.QuicEndpoint** · [`export const accept_within = func(timeout: Duration) -> Result<QuicConnection>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-endpoint.nra#L60)
  As `accept`, within `timeout` (zero: none). A separate name, because `accept` implements `Listener` and an overload group cannot. Tagged `.NoDiscard`. Since 0.3.1.
- **QuicEndpoint.QuicEndpoint** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-endpoint.nra#L64)
  Closes the endpoint and every connection it accepted, and releases the port.
- **QuicEndpoint.QuicEndpoint** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-endpoint.nra#L72)
  Text such as "QuicEndpoint(0.0.0.0:443)".
- **QuicEndpoint** · [`export let bind = func(address: SocketAddr, config: QuicConfig) -> Result<QuicEndpoint>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-endpoint.nra#L104)
  Listens for QUIC on `address` (port 0 asks for a free port) with a server configuration. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
