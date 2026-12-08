# `Std.Net.Tls.TlsAcceptor`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Tls.TlsAcceptor`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Tls.TlsAcceptor`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **TlsAcceptor** · [`export const TlsAcceptor = class implements Listener<SocketAddr, TlsStream>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L39)
  A listening socket that accepts TLS streams. Tagged `.NoDiscard(reason: "an acceptor must be closed")`, `.NotThreadSafe`.
- **TlsAcceptor.TlsAcceptor** · [`export last config: TlsConfig`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L45)
  The server configuration.
- **TlsAcceptor.TlsAcceptor** · [`export let max_unadopted: int = DefaultMaxUnadopted { get; set }`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L53)
  The most connections `accept_handle` keeps accepted and not yet adopted; at the limit it fails with `AcceptedConnection.LimitCode` and takes no connection. 64 by default; a value outside 1 through 65,536 traps with "invalid argument: max_unadopted". Since 0.3.1.
- **TlsAcceptor.TlsAcceptor** · [`export const init = func(opened: socket.Handle, address: SocketAddr, server: TlsConfig)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L63)
  Use `bind`; the handle comes from the library.
- **TlsAcceptor.TlsAcceptor** · [`export const address = func -> SocketAddr`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L70)
  The bound address; its port is the one the host chose for a bind to port 0.
- **TlsAcceptor.TlsAcceptor** · [`export const accept = func -> Result<TlsStream>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L75)
  Accepts one connection and completes the TLS handshake (`neura.net.tls.accept`); fails with Unsupported in a build without TLS, and with Closed after close. Tagged `.NoDiscard`.
- **TlsAcceptor.TlsAcceptor** · [`export const accept_handle = func -> Result<AcceptedConnection>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L98)
  Waits for the next TCP connection without a handshake and returns it as a handle for another task to adopt with `TlsStream.adopt`, which runs the handshake within this acceptor's `handshake_timeout` (30 seconds when it is zero). The wait overlaps and is cancellable, as `TcpListener.accept` is. Fails with `AcceptedConnection.LimitCode` at once, taking no connection, while `max_unadopted` connections it accepted are still unadopted and open. Tagged `.NoDiscard`. Since 0.3.1.
- **TlsAcceptor.TlsAcceptor** · [`export const close = func -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L128)
  Releases the listener. Closing again returns Ok.
- **TlsAcceptor.TlsAcceptor** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L139)
  Text such as "TlsAcceptor(127.0.0.1:8443)".
- **TlsAcceptor** · [`export let bind = func(address: SocketAddr, server: TlsConfig) -> Result<TlsAcceptor>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-acceptor.nra#L146)
  Listens on `address` (port 0 asks for a free port) for TLS connections with a server configuration; a client configuration traps with "invalid argument: a TLS acceptor needs a server configuration". Works today; accepting does not. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

An OpenSSL-enabled build accepts TLS 1.2 or 1.3 with the configured range. A client CA file requires mutual TLS. The network and file capabilities must permit the listener and credential access.

See [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) and the source comments for the complete module contract.
