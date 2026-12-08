# `Std.Net.Socket.TcpServer`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Socket.TcpServer`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Socket.TcpServer`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **TcpServer** · [`export const TcpServer = class implements Listener<SocketAddr, TcpSocket>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L30)
  A listening TCP socket that yields `TcpSocket`s. Tagged `.NoDiscard(reason: "a server must be closed")`, `.NotThreadSafe`.
- **TcpServer.TcpServer** · [`export last multipath: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L38)
  True when the listener uses Multipath TCP.
- **TcpServer.TcpServer** · [`export const init = func(opened: socket.Handle, address: SocketAddr, uses_multipath: bool)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L43)
  Use `bind`; the handle comes from the library.
- **TcpServer.TcpServer** · [`export const address = func -> SocketAddr`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L52)
  The bound address; its port is the one the host chose for a bind to port 0. Still available after close.
- **TcpServer.TcpServer** · [`export const local_port = func -> int`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L55)
  The bound port.
- **TcpServer.TcpServer** · [`export const accept = func -> Result<TcpSocket>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L60)
  Waits for the next connection. Fails with Closed after close, and with Cancelled when the task's scope is cancelled first. Tagged `.NoDiscard`.
- **TcpServer.TcpServer** · [`export const close = func -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L80)
  Releases the listener, as `TcpListener.close`. Closing again returns Ok.
- **TcpServer.TcpServer** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L86)
  Text such as "TcpServer(127.0.0.1:8080)".
- **TcpServer** · [`export let bind = func(address: SocketAddr) -> Result<TcpServer>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L101)
  Listens on `address` with no options. Port 0 asks the host for a free port. Tagged `.NoDiscard`.
- **TcpServer** · [`export let bind_with = func(address: SocketAddr, options: SocketOptions) -> Result<TcpServer>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/tcp-server.nra#L107)
  Listens on `address` with an option set built for `SocketKind.TcpListener` (another kind traps with "invalid argument"). Bind-time options are applied before the host creates the listener. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. The current API and host requirements are recorded above. The historical design note [`docs/design/Net030.md`](https://github.com/Kayyo321/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
