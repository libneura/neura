# `Std.Net.Rpc.GrpcServer`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.GrpcServer`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.GrpcServer`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **GrpcServer** · [`export let serve = func(port: int, protocol: grpc.Protocol, make_server: func() -> grpc.GrpcServer) -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L32)
  Serves gRPC on every interface at `port` over h2c, each connection in a task of its own with a server built by `make_server`, until accepting fails. `Protocol.Http3` fails with a typed `Unsupported`. Needs the net capability. Tagged `.NoDiscard`.
- **GrpcServer** · [`export const DefaultMaxConcurrent: int = 1024`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L54)
  The default of `ServeSettings.max_concurrent`. Since 0.3.1.
- **GrpcServer** · [`export let ServeSettings = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L59)
  How `serve_on` and `serve_tls_on` serve: each connection's HTTP/2 settings, and how many connections are served at once. Tagged `.Final`, `.Immutable`. Since 0.3.1.
- **GrpcServer.ServeSettings** · [`export last connection: h2.H2Settings`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L61)
  The HTTP/2 settings of each connection.
- **GrpcServer.ServeSettings** · [`export last max_concurrent: int`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L65)
  The most connections served at once, each in a task of its own (1,024 by default). At the limit the accept loop waits for a connection's task to end before it accepts again; the kernel's listen backlog holds new connections meanwhile, and none is refused by the server.
- **GrpcServer.ServeSettings** · [`export let init = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L68)
  The defaults: `H2Settings`' own and 1,024 connections.
- **GrpcServer.ServeSettings** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L82)
  The fields by name.
- **GrpcServer** · [`export let serve_on = func(listener: listeners.TcpListener, make_server: func() -> grpc.GrpcServer, settings: ServeSettings, connections: int) -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L93)
  Serves gRPC over h2c on `listener`: accepts `connections` connections (0 for no limit), serves each in a task of its own that adopts it and builds its server with `make_server`, and returns once every connection's task has ended. At most `settings.max_concurrent` connections are served at once: at the limit the loop accepts again only once a connection's task has ended. A connection's own failure ends only that connection. Fails with the error of an accept that fails, and with an Io error of kind Cancelled when the task's scope is cancelled while the loop waits for a connection to end. Tagged `.NoDiscard`. Since 0.3.1.
- **GrpcServer** · [`export let serve_tls = func(port: int, config: tls_config.TlsConfig, make_server: func() -> grpc.GrpcServer) -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L128)
  Serves gRPC over TLS with ALPN h2 on every interface at `port`, as `serve` does. `config` is a server configuration that offers h2; each connection's handshake runs in its own task, within the configuration's handshake timeout. Needs the net and fs capabilities. Tagged `.NoDiscard`. Since 0.3.1.
- **GrpcServer** · [`export let serve_tls_on = func(acceptor: acceptors.TlsAcceptor, make_server: func() -> grpc.GrpcServer, settings: ServeSettings, connections: int) -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L139)
  As `serve_on`, over TLS on `acceptor`; a connection's handshake runs in its task and counts against `settings.max_concurrent`. Tagged `.NoDiscard`. Since 0.3.1.
- **GrpcServer** · [`export let AcceptBackoff = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L179)
  The pauses of an accept loop after accepts that failed (RULINGS-20 item 5). Retried, after a pause that starts at 10 ms for the listener's limit of unadopted connections (a connection's task has yet to adopt its connection) and at 100 ms for the transient errors ConnectionReset, ConnectionRefused, Interrupted, TimedOut and Other (which covers running out of descriptors), and doubles for each failure in a row up to one second. 100 Other errors in a row end serving. So does any other failure: a closed listener, a cancelled wait, a denied capability, invalid input, Unsupported. An accept that succeeds starts over. Tagged `.Final`, `.NotThreadSafe`. Since 0.3.1.
- **GrpcServer.AcceptBackoff** · [`export let init = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L184)
  A backoff that has seen no failure.
- **GrpcServer.AcceptBackoff** · [`export let next_pause = func(problem: errors.Error) -> int64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L188)
  The pause in milliseconds before accepting again after `problem`, or -1 when serving ends. Tagged `.NoDiscard`.
- **GrpcServer.AcceptBackoff** · [`export let succeeded = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L218)
  Starts over after an accept that succeeded.
- **GrpcServer.AcceptBackoff** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/grpc-server.nra#L224)
  The current pause.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under `Std.Net.Rpc`, together with the module's source comments. This module was added in 0.3.1, when the serving functions left `Std.Net.Rpc.Grpc` so that a program that only makes calls can use native bindings. The source and the [language status](Status) identify shipped behavior.
