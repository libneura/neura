# `Std.Net.Tls.TlsStream`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Tls.TlsStream`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Tls.TlsStream`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **TlsStream** · [`export const TlsStream = class implements StreamSocket<SocketAddr>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L55)
  One TLS stream. Tagged `.NoDiscard(reason: "a stream must be closed")`, `.NotThreadSafe`.
- **TlsStream.TlsStream** · [`export last alpn: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L63)
  The ALPN protocol the handshake selected; empty when none.
- **TlsStream.TlsStream** · [`export const init = func(opened: socket.Handle, dialed: Optional<SocketAddr>, selected: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L82)
  Use `TlsConnector` or `TlsAcceptor`; the handle comes from the library.
- **TlsStream.TlsStream** · [`export const read = func(max: int) -> Result<uint8[list]>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L101)
  Up to `max` decrypted bytes; an empty list once the peer has closed the stream. A maximum below 1 traps. Tagged `.NoDiscard`.
- **TlsStream.TlsStream** · [`export const write = func(data: uint8[list]) -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L117)
  Encrypts and writes every byte, repeating partial host writes. Tagged `.NoDiscard`.
- **TlsStream.TlsStream** · [`export const receive = func -> Result<Optional<uint8[list]>>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L144)
  The next decrypted bytes (at most `ReceiveChunk`), or `None` at the end of the peer's data. Tagged `.NoDiscard`.
- **TlsStream.TlsStream** · [`export const send = func(data: uint8[list]) -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L152)
  Sends every byte; the `Std.Net.Transport` form of `write`. Tagged `.NoDiscard`.
- **TlsStream.TlsStream** · [`export const read_timeout = func -> Duration`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L155)
  The longest a read waits; zero uses the thirty-second provider default.
- **TlsStream.TlsStream** · [`export const set_read_timeout = func(timeout: Duration)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L158)
  Sets the read timeout. A negative timeout traps with "invalid argument: negative timeout".
- **TlsStream.TlsStream** · [`export const set_write_timeout = func(timeout: Duration)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L164)
  Sets a positive timeout for each host write or write shutdown; zero or negative traps. Since 0.3.1.
- **TlsStream.TlsStream** · [`export const write_timeout = func -> Duration`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L174)
  The timeout of each host write or write shutdown (30 seconds unless `set_write_timeout` changed it). Tagged `.NoDiscard`. Since 0.3.1.
- **TlsStream.TlsStream** · [`export const peer_certificate_chain = func -> Result<uint8[list][list]>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L179)
  The verified peer chain as DER certificates, leaf first, including the trust anchor. A server stream without client certificate verification returns PermissionDenied. Tagged `.NoDiscard`. Since 0.3.1.
- **TlsStream.TlsStream** · [`export const peer_address = func -> Optional<SocketAddr>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L190)
  The dialed peer; for a stream adopted from `TlsAcceptor.accept_handle`, the peer its accept reported; `None` for a stream from `TlsAcceptor.accept`, whose host service reports no peer.
- **TlsStream.TlsStream** · [`export const local_address = func -> Result<SocketAddr>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L194)
  The underlying socket's local address. Tagged `.NoDiscard`.
- **TlsStream.TlsStream** · [`export const shutdown = func(how: Shutdown) -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L206)
  Sends authenticated `close_notify` for Write within the write timeout. Read and Both return Unsupported without changing state. Tagged `.NoDiscard`.
- **TlsStream.TlsStream** · [`export const enable_kernel_offload = func -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L231)
  Requires kernel record processing in both directions. Set `TlsConfigBuilder.set_kernel_offload` before the handshake. Returns Unsupported when the build, OS or negotiated cipher cannot offload. Tagged `.NoDiscard`.
- **TlsStream.TlsStream** · [`export const close = func -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L241)
  Releases the stream, sending `close_notify` if the record layer is still usable. Closing again returns Ok; the stream is closed even when the host reports an error.
- **TlsStream.TlsStream** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L253)
  Text such as "TlsStream(to 192.0.2.1:443, alpn h2)".
- **TlsStream** · [`export let adopt = func(connection: AcceptedConnection) -> Result<TlsStream>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/tls/tls-stream.nra#L271)
  The TLS server stream of a connection another task accepted with `TlsAcceptor.accept_handle` (Concurrency.md section 8.4). It claims the connection once, as `TcpStream.adopt` does, then runs the server handshake in the calling task with the acceptor's settings and within its handshake deadline; the wait overlaps and is cancellable. A failed handshake closes the connection and fails this call alone: with PermissionDenied when the client's certificate is missing or not trusted, TimedOut past the deadline, and the I/O error otherwise. A handle of `TcpListener.accept_handle` fails with `AcceptedConnection.KindCode` and stays unadopted. The stream uses the overlapped read, write and shutdown services, so its waits let other tasks run; a read timeout of zero means 30 seconds. Needs the net and fs capabilities. Tagged `.NoDiscard`. Since 0.3.1.
<!-- END SOURCE API -->

## Detailed contracts

`close` sends TLS `close_notify` and releases the stream. A write half-close sends `close_notify` and leaves the stream open for reading. `enable_kernel_offload` checks both directions after a handshake that requested offload. It returns typed `Unsupported` where the kernel, OpenSSL build or negotiated parameters cannot offload.

See [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) and the source comments for the complete module contract.
