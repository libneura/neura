# `Std.Net.Quic.QuicConnection`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Quic.QuicConnection`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Quic.QuicConnection`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **QuicConnection** · [`export const StackStreamLimit: int64 = 100`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L47)
  The stream limit the pinned stack advertises; any other configured limit is unsupported. Since 0.3.1.
- **QuicConnection** · [`export let QuicConnection = class implements MultiplexedTransport<int64, uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L52)
  One QUIC connection. Made by `connect` of this module and `QuicEndpoint.accept`; its constructor is internal. Tagged `.Final`, `.Immutable`.
- **QuicConnection.QuicConnection** · [`export last client: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L58)
  True on the client side.
- **QuicConnection.QuicConnection** · [`export last alpn: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L60)
  The ALPN protocol the handshake selected.
- **QuicConnection.QuicConnection** · [`export let peer_address = func -> SocketAddr`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L96)
  The peer's address: on a client, the server address the connection reached (the resolved one for a name); on a server, the client's address as the endpoint received its packets. It is where the packets go, not an authenticated identity: after a resumption the server's identity is the one the ticket's original handshake verified. Since 0.3.1.
- **QuicConnection.QuicConnection** · [`export let resumed = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L102)
  True when the handshake resumed a session from a ticket instead of a full handshake, on either side. Never with 0-RTT early data. A resumed connection's identity facts come from the original handshake, which the ticket stands for. Since 0.3.1.
- **QuicConnection.QuicConnection** · [`export let timeout = func -> Duration`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L106)
  The default timeout of waiting operations; zero waits without limit. Since 0.3.1.
- **QuicConnection.QuicConnection** · [`export let open = func(bidirectional: bool) -> Result<QuicStream>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L116)
  Opens a stream of this side, bidirectional or send-only, without waiting. Fails with `quic.busy` at the peer's stream limit; with `quic.stream_limit`, which names the limit, while this connection holds `QuicConfig.max_open_streams` (1,024) streams that are not closed (`QuicStream.close`, `close_stream`); with `quic.stream_lifetime` once it has taken `QuicConfig.stream_lifetime` (100,000) streams over its life, opened and accepted, when the program must open a new connection for more; and with `quic.connection_closed` once the connection has ended, as a read does: a server that refused this client's certificate after the client's handshake completed is reported here with its TLS alert. Tagged `.NoDiscard`. Since 0.3.1.
- **QuicConnection.QuicConnection** · [`export let accept = func -> Result<QuicStream>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L130)
  Waits for the next stream the peer opens, with the default timeout or `timeout`. While this connection holds its open-stream limit of streams that are not closed it waits for a close, or, in a program without tasks (where nothing else could close one), fails at once with `quic.stream_limit`. Once the connection has taken its stream lifetime limit of streams it fails at once with `quic.stream_lifetime`, also when it is waiting as the limit is reached; the peer's further streams are left unanswered, and the peer is granted no more. Tagged `.NoDiscard`. Since 0.3.1.
- **QuicConnection.QuicConnection** · [`export let open_stream = func(bidirectional: bool) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L136)
  As `open`, returning the stream ID (`MultiplexedTransport`). Close the stream with `close_stream` once done with it. Tagged `.NoDiscard`.
- **QuicConnection.QuicConnection** · [`export let accept_stream = func -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L143)
  As `accept`, returning the stream ID (`MultiplexedTransport`). Tagged `.NoDiscard`.
- **QuicConnection.QuicConnection** · [`export let send_on = func(stream: int64, frame: uint8[list]) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L151)
  Sends `frame` on `stream`. A stream this side cannot send on (the peer's unidirectional stream) is a `quic.stream_state` error. Tagged `.NoDiscard`.
- **QuicConnection.QuicConnection** · [`export let receive_on = func(stream: int64) -> Result<Optional<uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L158)
  The next bytes of `stream`, or `None` once the peer finished it. Tagged `.NoDiscard`.
- **QuicConnection.QuicConnection** · [`export let close_stream = func(stream: int64) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L166)
  Closes `stream` (`QuicStream.close`), for a program that holds stream IDs: the provider holds a stream until it is closed, at most the open-stream limit per connection. Tagged `.NoDiscard`. Since 0.3.1.
- **QuicConnection.QuicConnection** · [`export let finish_stream = func(stream: int64) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L170)
  Finishes this side of `stream` (a STREAM frame with FIN). Tagged `.NoDiscard`.
- **QuicConnection.QuicConnection** · [`export let send = func(data: uint8[list]) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L179)
  Unsupported: the pinned QUIC stack has no RFC 9221 datagrams. Tagged `.NoDiscard`.
- **QuicConnection.QuicConnection** · [`export let receive = func -> Result<Optional<uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L184)
  Unsupported: the pinned QUIC stack has no RFC 9221 datagrams. Tagged `.NoDiscard`.
- **QuicConnection.QuicConnection** · [`export let migrate = func(local: SocketAddr) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L190)
  Unsupported: the pinned QUIC stack has no application-directed migration. Tagged `.NoDiscard`.
- **QuicConnection.QuicConnection** · [`export let session_ticket = func -> Result<Optional<SessionTicket>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L199)
  The newest session ticket the server sent this client, for a later `connect` to resume with: its bytes are the stack's serialized session, its lifetime and receipt time (whole seconds) the stack's, `age_add` 0 (the stack obfuscates the age itself) and `early_data` false. `None` on a server connection and before the server's ticket has arrived, which a client sees after its first exchange with the server. A ticket is a secret: it lets a later connection skip the server's certificate. Tagged `.NoDiscard`.
- **QuicConnection.QuicConnection** · [`export let close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L208)
  Closes the connection with application error 0 (CONNECTION_CLOSE).
- **QuicConnection.QuicConnection** · [`export let close_with = func(code: int64, reason: string) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L218)
  Closes the connection with an application error code (0 through 2^62 - 1) and a reason, after the streams' buffered data. Every handle of the connection fails with `Closed` from the start. `true` when the connection terminated within the default timeout (or two seconds without one), `false` when it was released before that. Since 0.3.1.
- **QuicConnection.QuicConnection** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L226)
  Text such as "QuicConnection(client, h3, 192.0.2.1:443)".
- **QuicConnection** · [`export let connect = func(address: SocketAddr, config: QuicConfig, ticket: Optional<SessionTicket>, early_bytes: uint8[list]) -> Result<QuicConnection>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L321)
  Opens a QUIC connection to `address`, or to `host_name` and `port`, with a client configuration: its TLS settings give the server name, CA file, ALPN and, for mutual TLS, the client certificate and key; its idle timeout and maximum datagram size are requested as transport parameters. A name is resolved by the system resolver (`Std.Net.Dns.SystemResolver`, which holds up every task while it waits), and its addresses are tried in the resolver's order until one connects; a failure that would repeat at every address (an invalid argument, a rejected certificate or name, a missing capability, a cancellation) stops at once, and any other moves on to the next. The server name verified is the configuration's, or `host_name` when the configuration has none. The TLS handshake timeout bounds the handshake of an address, and for a name it is split among the addresses ahead of time, without reading a clock: each attempt is allotted the timeout divided by the number of addresses, but at least one second; attempts are made in order while the allotments given so far total no more than the timeout, and the call fails with `TimedOut` when the next allotment would pass it (the first attempt always runs, within the timeout if that is under one second). The sum of the allotments bounds the handshakes; the resolver's own limit bounds the resolution. A zero timeout waits without limit at every address. Later waiting operations use the configuration's `read_timeout`. With a ticket from `session_ticket` the handshake resumes that session when the server accepts it (`resumed()`), and falls back to a full handshake when it does not or when the ticket was issued under another server name, CA bundle, client certificate or ALPN list; a ticket whose label names another server fails with `quic.ticket`. 0-RTT bytes, or a configuration the pinned stack cannot honour (see the module documentation), fail with `Unsupported` before any host call. A server configuration traps with "invalid argument: a QUIC connection needs a client configuration". Tagged `.NoDiscard`.
- **QuicConnection** · [`export let check_limits = func(config: QuicConfig) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-connection.nra#L482)
  `Ok` when the pinned QUIC stack can honour `config`, else the typed `Unsupported` of the first setting it cannot. `QuicConfig.create` makes the same check, so a configuration it returned passes. Tagged `.NoDiscard`. Since 0.3.1.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
