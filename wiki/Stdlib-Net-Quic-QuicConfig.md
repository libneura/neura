# `Std.Net.Quic.QuicConfig`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Quic.QuicConfig`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Quic.QuicConfig`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **QuicConfig** · [`export let CongestionAlgorithm = enum (NewReno, Cubic, Ledbat, Bbr3)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L35)
  The congestion controllers.
- **QuicConfig** · [`export let QuicConfig = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L39)
  A validated QUIC configuration. Tagged `.Final`.
- **QuicConfig.QuicConfig** · [`export last tls_config: tls.TlsConfig`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L41)
  The TLS 1.3 configuration, with ALPN.
- **QuicConfig.QuicConfig** · [`export last max_bidirectional_streams: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L43)
  `initial_max_streams_bidi`: bidirectional streams the peer may open.
- **QuicConfig.QuicConfig** · [`export last max_unidirectional_streams: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L45)
  `initial_max_streams_uni`: unidirectional streams the peer may open.
- **QuicConfig.QuicConfig** · [`export last max_datagram_frame_size: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L47)
  `max_datagram_frame_size`; 0 refuses DATAGRAM frames.
- **QuicConfig.QuicConfig** · [`export last idle_timeout: Duration`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L49)
  `max_idle_timeout`; zero means none.
- **QuicConfig.QuicConfig** · [`export last max_datagram_size: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L51)
  The maximum UDP payload the endpoint sends.
- **QuicConfig.QuicConfig** · [`export last congestion: CongestionAlgorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L53)
  The congestion controller of new connections.
- **QuicConfig.QuicConfig** · [`export last early_data: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L55)
  True when a client sends, or a server accepts, 0-RTT data.
- **QuicConfig.QuicConfig** · [`export last read_timeout: Duration`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L59)
  The default timeout of a connection's waiting operations; zero, the default, waits without limit, as `TcpStream.read_timeout` does. Each waiting operation also has a form with its own timeout. Since 0.3.1.
- **QuicConfig.QuicConfig** · [`export last stream_lifetime: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L68)
  The most streams a connection takes over its life, those it opens and those it accepts together: 100,000 by default, 1 through 2^60 (`with_stream_lifetime`). Past it `QuicConnection.open` and `QuicConnection.accept` fail with `quic.stream_lifetime`, and the connection takes no more of the peer's streams, so the peer is granted no more (it sees its further streams unanswered, then its opens refused at its stream limit). The limit exists because the pinned QUIC stack (OpenSSL 4.1) keeps about 0.3 KiB of each closed stream that had a receive side until the connection is closed: 100,000 streams keep about 29 MiB. A program that needs more streams opens a new connection. Since 0.3.1.
- **QuicConfig.QuicConfig** · [`export last max_open_streams: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L73)
  The most streams a connection holds that are not closed (`QuicStream.close`), those it opened and those it accepted: 1,024 by default, 1 through 65,536 (`with_open_streams`). At the limit `QuicConnection.open` fails with `quic.stream_limit`, which names it. Since 0.3.1.
- **QuicConfig.QuicConfig** · [`export last max_handshakes: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L77)
  The most connections an endpoint holds whose handshake has not been accepted: 64 by default, 1 through 1,024 (`with_handshake_limits`). Further clients wait in the QUIC stack's own queue. Since 0.3.1.
- **QuicConfig.QuicConfig** · [`export last max_handshakes_per_source: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L82)
  The most of `max_handshakes` from one source (an IPv4 address or an IPv6 /64): 8 by default, 1 through `max_handshakes` (`with_handshake_limits`). A further client from that source is refused with an immediate close. Since 0.3.1.
- **QuicConfig.QuicConfig** · [`export let init = func(tls_settings: tls.TlsConfig, bidirectional: int64, unidirectional: int64, datagram_frame_size: uint64, idle: Duration, datagram_size: int64, algorithm: CongestionAlgorithm, zero_rtt: bool, default_timeout: Duration, lifetime: int64, open_streams: int64, handshakes: int64, per_source: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L85)
  Use `create`.
- **QuicConfig.QuicConfig** · [`export let with_stream_lifetime = func(limit: int64) -> Result<QuicConfig>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L107)
  This configuration with the stream lifetime limit `limit` (1 through 2^60), or a `quic.config` error. Tagged `.NoDiscard`. Since 0.3.1.
- **QuicConfig.QuicConfig** · [`export let with_open_streams = func(limit: int64) -> Result<QuicConfig>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L119)
  This configuration with the open-stream limit `limit` (1 through 65,536), or a `quic.config` error. Tagged `.NoDiscard`. Since 0.3.1.
- **QuicConfig.QuicConfig** · [`export let with_handshake_limits = func(total: int64, per_source: int64) -> Result<QuicConfig>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L141)
  This configuration with an endpoint's handshake limits: `total` handshakes in progress (1 through 1,024) and `per_source` of them from one source (1 through `total`); or a `quic.config` error. A source is an address (an IPv4 address or an IPv6 /64), not a client, so clients behind one NAT or proxy share its `per_source`. While a source holds that many, every further client from it is refused, and its `connect` fails at once with `ConnectionReset`. A handshake leaves the count when it fails, when the QUIC stack ends it (at `idle_timeout` for a client that falls silent), when `accept` takes it, or when it has not finished within the TLS configuration's handshake timeout (30 seconds when that is zero) from when the endpoint took it; a finished one keeps its place until it is accepted. So clients that stall their handshakes refuse the other clients from their address until the sooner of the two timeouts, and for as long as they keep starting new ones. Behind a proxy or load balancer that does not pass on clients' addresses, every client has the proxy's address: raise `per_source`, up to `total`. Tagged `.NoDiscard`. Since 0.3.1.
- **QuicConfig.QuicConfig** · [`export let new_controller = func -> Result<CongestionController>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L156)
  A new congestion controller of the configured algorithm as a library state machine: NewReno, since `create` refuses the others. Tagged `.NoDiscard`.
- **QuicConfig.QuicConfig** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L170)
  Text such as "QuicConfig(Cubic, alpn h3, 100/100 streams, datagrams 65535)".
- **QuicConfig** · [`export let create = func(tls_config: tls.TlsConfig, max_bidirectional_streams: int64, max_unidirectional_streams: int64, max_datagram_frame_size: uint64, idle_timeout: Duration, max_datagram_size: int64, congestion: CongestionAlgorithm, early_data: bool) -> Result<QuicConfig>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L184)
  A checked configuration (see the module documentation). Tagged `.NoDiscard`.
- **QuicConfig** · [`export const DefaultStreamLifetime: int64 = 100000`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L243)
  The default stream lifetime limit of a connection (`QuicConfig.stream_lifetime`). Since 0.3.1.
- **QuicConfig** · [`export const MaxStreamLifetime: int64 = 1152921504606846976`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L246)
  The largest stream lifetime limit, 2^60. Since 0.3.1.
- **QuicConfig** · [`export const DefaultOpenStreams: int64 = 1024`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L249)
  The default open-stream limit of a connection (`QuicConfig.max_open_streams`). Since 0.3.1.
- **QuicConfig** · [`export const MaxOpenStreams: int64 = 65536`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L252)
  The largest open-stream limit. Since 0.3.1.
- **QuicConfig** · [`export const DefaultHandshakes: int64 = 64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L255)
  The default limit on an endpoint's handshakes in progress (`QuicConfig.max_handshakes`). Since 0.3.1.
- **QuicConfig** · [`export const MaxHandshakes: int64 = 1024`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L258)
  The largest limit on an endpoint's handshakes in progress. Since 0.3.1.
- **QuicConfig** · [`export const DefaultHandshakesPerSource: int64 = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/quic-config.nra#L262)
  The default limit on an endpoint's handshakes in progress from one source (`QuicConfig.max_handshakes_per_source`). Since 0.3.1.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
