# `Std.Net.Rpc.Grpc`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.Grpc`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.Grpc`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Grpc** · [`export let Protocol = enum (Http2, Http3)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L42)
  The HTTP version a host transport would use.
- **Grpc** · [`export let ServerStream = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L56)
  The server's side of one call: the request messages to read and the responses to send. A stream of an in-memory call (`handle`, `as_transport`, gRPC-Web) is buffered: `receive` reads the request's messages and `send` collects the responses. A stream of `serve_connection` is live: `receive` reads the next message from the wire as it arrives, and `send` writes each response when it is sent, the response headers (with `headers`) before the first. A live stream keeps no copy of what it sent. When the client resets the call, its deadline passes, or a message is malformed or too large, `receive` returns `None`, `send` does nothing, and the call ends with that status whatever the handler returns. Tagged `.Final`, `.NotThreadSafe`.
- **Grpc.ServerStream** · [`export last request: calls.RpcRequest`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L58)
  The request; a live stream's has no messages, which `receive` reads instead.
- **Grpc.ServerStream** · [`export last sent: uint8[list][list] = new`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L62)
  The responses sent so far, for a buffered stream.
- **Grpc.ServerStream** · [`export last headers: meta.Metadata = meta.empty()`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L64)
  Response header metadata.
- **Grpc.ServerStream** · [`export last trailers: meta.Metadata = meta.empty()`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L66)
  Custom trailing metadata.
- **Grpc.ServerStream** · [`export let init = func(call: calls.RpcRequest)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L86)
  A buffered stream over `call`.
- **Grpc.ServerStream** · [`export let receive = func -> optional.Optional<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L107)
  The next request message, or `None` after the client's last one (or once the call failed). Tagged `.NoDiscard`.
- **Grpc.ServerStream** · [`export let send = func(message: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L123)
  Sends one response message.
- **Grpc.ServerStream** · [`export let ended_early = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L146)
  Whether the call already ended for a reason of its own: a reset, the deadline, or a bad message. Tagged `.NoDiscard`. Since 0.3.1.
- **Grpc.ServerStream** · [`export let finish = func(seal: Seal, outcome: statuses.RpcStatus)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L150)
  Ends a live call with `outcome`, unless it already failed: Trailers-Only when nothing was sent, otherwise the trailers after the messages. Only the server's serving loop calls it.
- **Grpc.ServerStream** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L185)
  The method and the counts.
- **Grpc** · [`export let StreamHandler = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L285)
  A streaming handler: reads requests from and sends responses to a `ServerStream`, then ends with OK (`Ok`) or with the status of its error.
- **Grpc** · [`export let FunctionStreamHandler = class implements StreamHandler`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L292)
  A streaming handler that runs a function. Tagged `.Final`.
- **Grpc.FunctionStreamHandler** · [`export let init = func(run: func(ServerStream) -> Result<Unit>)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L297)
  Wraps `run`.
- **Grpc.FunctionStreamHandler** · [`export let handle = func(stream: ServerStream) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L302)
  Runs the function.
- **Grpc.FunctionStreamHandler** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L305)
  `FunctionStreamHandler`.
- **Grpc** · [`export let GrpcServer = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L315)
  Routes calls to handlers by method path. A unary handler is a `Service<RpcRequest, RpcResponse>` and gets exactly one request message (any other count is UNIMPLEMENTED, statuscodes.md "Request cardinality violation"); a stream handler gets every message. An unknown method is UNIMPLEMENTED; a non-gRPC content type is HTTP 415 (PROTOCOL-HTTP2.md); a handler error ends the call with `Status.of_error` of it. Tagged `.Final`, `.NotThreadSafe`.
- **Grpc.GrpcServer** · [`export let init = func(max_size: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L331)
  A server accepting messages up to `max_size` bytes; the messages of a whole request body (an in-memory or gRPC-Web call) decompress to at most `max_size` + 5 bytes together, or `total` bytes in the second form, past which the call fails with RESOURCE_EXHAUSTED. A live HTTP/2 stream reads one message at a time and has no total limit.
- **Grpc.GrpcServer** · [`export let add_unary = func(path: calls.MethodPath, handler: Service<calls.RpcRequest, calls.RpcResponse>)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L340)
  Registers a unary handler for `path`, replacing an earlier one.
- **Grpc.GrpcServer** · [`export let add_streaming = func(path: calls.MethodPath, handler: StreamHandler)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L348)
  Registers a streaming handler for `path`, replacing an earlier one.
- **Grpc.GrpcServer** · [`export let methods = func -> string[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L357)
  The registered method paths in registration order. Tagged `.NoDiscard`.
- **Grpc.GrpcServer** · [`export let handle = func(wire: calls.WireRequest) -> calls.WireResponse`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L369)
  Answers one native gRPC request. Tagged `.NoDiscard`.
- **Grpc.GrpcServer** · [`export let handle_web = func(wire: calls.WireRequest) -> calls.WireResponse`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L379)
  Answers one gRPC-Web request (`application/grpc-web[+fmt]` or `application/grpc-web-text[+fmt]`): the trailers travel as the body's last frame, and the text variant is base64 both ways. Tagged `.NoDiscard`.
- **Grpc.GrpcServer** · [`export let as_transport = func -> Service<calls.WireRequest, calls.WireResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L406)
  The server as an in-memory transport for a `GrpcChannel`. Tagged `.NoDiscard`.
- **Grpc.GrpcServer** · [`export let serve_connection = func(transport: Transport<uint8[list], uint8[list]>, settings: h2.H2Settings) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L420)
  Serves gRPC on one HTTP/2 connection over `transport`, one call at a time in stream order, until the client closes it (`H2.serve_streams`). Each call starts when its headers arrive. A stream handler gets a live `ServerStream`: it reads each request message as it arrives and sends each response as it goes, so client, server and bidirectional streaming run for real. A unary handler gets its one request message once it has arrived; a second one is UNIMPLEMENTED at once. A call's status travels in the trailers, or in the headers of a Trailers-Only answer. A received `grpc-timeout` is the call's deadline on the monotonic clock (`H2ServerStream.set_deadline`): every wait of the call, for the client's frames, for window to send, or for a write (TLS or h2c), ends when it passes, and so does any send after it (`ServerStream.ended_early` turns true); the call ends with DEADLINE_EXCEEDED. The handler's own computation is not interrupted. Tagged `.NoDiscard`. Since 0.3.1.
- **Grpc.GrpcServer** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L424)
  The number of methods.
- **Grpc** · [`export let ServerTransport = class implements Service<calls.WireRequest, calls.WireResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L594)
  A transport that calls a server's `handle`. Tagged `.Final`.
- **Grpc.ServerTransport** · [`export let init = func(handle: func(calls.WireRequest) -> calls.WireResponse)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L599)
  Wraps `handle`.
- **Grpc.ServerTransport** · [`export let call = func(request: calls.WireRequest) -> Result<calls.WireResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L604)
  Runs the handler.
- **Grpc.ServerTransport** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L608)
  `ServerTransport`.
- **Grpc** · [`export let GrpcChannel = class implements Service<calls.RpcRequest, calls.RpcResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L617)
  A client channel to one authority over a transport. `call` sends one request and returns the response whatever its status; `unary` and the streaming helpers turn a non-OK status into a `Status` error. A transport failure that is not a status error becomes UNAVAILABLE (statuscodes.md "Connection failure"). Tagged `.Final`, `.NotThreadSafe`.
- **Grpc.GrpcChannel** · [`export last authority: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L619)
  The `:authority`.
- **Grpc.GrpcChannel** · [`export last scheme: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L621)
  The `:scheme`.
- **Grpc.GrpcChannel** · [`export last subtype: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L623)
  The content subtype sent, such as `proto`.
- **Grpc.GrpcChannel** · [`export let init = func(host: string, uri_scheme: string, content_subtype: string, exchange: Service<calls.WireRequest, calls.WireResponse>, max_size: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L635)
  A channel with every part given. The messages of a whole response body (`call`, `unary`, `stream`) decompress to at most `max_size` + 5 bytes together, or `total` bytes in the second form, past which the call fails with RESOURCE_EXHAUSTED; a live call (`open_call` over HTTP/2) reads one message at a time and has no total limit.
- **Grpc.GrpcChannel** · [`export let call = func(request: calls.RpcRequest) -> Result<calls.RpcResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L654)
  Sends `request` and returns the response with its status.
- **Grpc.GrpcChannel** · [`export let open_call = func(path: calls.MethodPath, call_metadata: meta.Metadata, timeout: optional.Optional<Duration>) -> Result<ClientCall>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L680)
  Starts a call of any kind to `path`. Over HTTP/2 (a channel of `connect`, `connect_with` or `channel_over`) it is live on a stream of its own: each `send` writes a message as it goes and each `receive` reads the next response as it arrives, so the two interleave freely, as a ping-pong call needs. `timeout` is sent as `grpc-timeout` and is the call's deadline on the monotonic clock: every wait of the call ends when it passes (a read, a wait for flow-control window, a write over TLS or h2c), and the call ends with DEADLINE_EXCEEDED; a write it ended closes the connection, since part of a frame may have gone out. It does not interrupt computation between waits, such as encoding a message. Without the clock it bounds each read instead. A call made in a task whose scope is cancelled, by `cancel` or by its deadline, ends with CANCELLED, or with DEADLINE_EXCEEDED once the call's own timeout has passed on the clock: a caller who wants DEADLINE_EXCEEDED gives the call its own timeout. Either way the stream is reset; after a read or a wait for window the connection stays usable. Over another transport the call is whole-body: the messages are sent when the requests end (`ClientCall.close_send`, or the first `receive`). Tagged `.NoDiscard`. Since 0.3.1.
- **Grpc.GrpcChannel** · [`export let close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L707)
  Closes the channel's connection when it has one of its own (a channel of `connect`, `connect_with` or `channel_over`); an injected transport is left to its owner. Closing again does nothing. Tagged `.NoDiscard`. Since 0.3.1.
- **Grpc.GrpcChannel** · [`export let unary = func(path: calls.MethodPath, message: uint8[list], call_metadata: meta.Metadata, budget: optional.Optional<Duration>) -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L717)
  A unary call: exactly one response message on OK, otherwise the status as an error. A body of more than one message fails with UNIMPLEMENTED before any is decompressed. Tagged `.NoDiscard`.
- **Grpc.GrpcChannel** · [`export let stream = func(path: calls.MethodPath, messages: uint8[list][list], call_metadata: meta.Metadata, budget: optional.Optional<Duration>) -> Result<uint8[list][list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L730)
  A streaming call of any kind: sends every message of `messages`, then returns every response message on OK, otherwise the status as an error. Tagged `.NoDiscard`.
- **Grpc.GrpcChannel** · [`export let open = func(path: calls.MethodPath, call_metadata: meta.Metadata) -> ClientStream`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L738)
  Opens a client stream to `path`; messages are sent when it is closed. Tagged `.NoDiscard`.
- **Grpc.GrpcChannel** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L742)
  The authority and subtype.
- **Grpc** · [`export let ClientStream = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L748)
  The client's side of a streaming call over a whole-body exchange: `send` queues requests, `close_send` performs the call, then `receive` yields the responses and `status` the final status. Tagged `.Final`, `.NotThreadSafe`.
- **Grpc.ClientStream** · [`export last path: calls.MethodPath`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L752)
  The method.
- **Grpc.ClientStream** · [`export let init = func(run: func(calls.RpcRequest) -> Result<calls.RpcResponse>, method_path: calls.MethodPath, request_metadata: meta.Metadata)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L763)
  A stream that calls `run`.
- **Grpc.ClientStream** · [`export let send = func(message: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L771)
  Queues a request; after `close_send` it traps with "invalid state: stream closed".
- **Grpc.ClientStream** · [`export let close_send = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L780)
  Ends the requests and performs the call; fails only when the exchange fails. Tagged `.NoDiscard`.
- **Grpc.ClientStream** · [`export let receive = func -> optional.Optional<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L788)
  The next response message, or `None` at the end (or before `close_send`). Tagged `.NoDiscard`.
- **Grpc.ClientStream** · [`export let status = func -> optional.Optional<statuses.RpcStatus>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L805)
  The final status, `None` before `close_send`. Tagged `.NoDiscard`.
- **Grpc.ClientStream** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L811)
  The method and queued count.
- **Grpc** · [`export let ClientCall = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L822)
  The client's side of a call of any kind (`GrpcChannel.open_call`): `send` and `close_send` for the requests, `receive` for the responses, then `status`, `headers` and `trailers`. `receive` returns each response message, then `None` when the call ended with OK, or the status as an error when it ended otherwise. Response messages are checked one at a time against the channel's message size limit and decompressed by the response's `grpc-encoding`. Tagged `.Final`, `.NotThreadSafe`. Since 0.3.1.
- **Grpc.ClientCall** · [`export last path: calls.MethodPath`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L824)
  The method.
- **Grpc.ClientCall** · [`export last timeout: optional.Optional<Duration>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L832)
  The timeout sent as `grpc-timeout`.
- **Grpc.ClientCall** · [`export let init = func(method_path: calls.MethodPath, stream: h2.H2Stream, budget: optional.Optional<Duration>, max_size: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L854)
  A live call on `stream`, whose headers were sent.
- **Grpc.ClientCall** · [`export let send = func(message: uint8[list]) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L883)
  Sends one request message. After `close_send` it traps with "invalid state: call closed for sending". A call that already ended fails with its status, which `receive` then returns too. When the server answered the whole call before reading every request (RFC 9113 section 8.1), the message is dropped and `receive` returns that answer. Tagged `.NoDiscard`.
- **Grpc.ClientCall** · [`export let close_send = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L915)
  Ends the requests. Over another transport than HTTP/2 this makes the whole-body call. Closing again does nothing. Tagged `.NoDiscard`.
- **Grpc.ClientCall** · [`export let receive = func -> Result<optional.Optional<uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L954)
  The next response message; `None` once the call ended with OK, and the status as an error when it ended otherwise. Over another transport than HTTP/2 the first `receive` ends the requests. Tagged `.NoDiscard`.
- **Grpc.ClientCall** · [`export let finish = func -> Result<statuses.RpcStatus>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L976)
  Ends the requests if they are still open, reads the rest of the responses, discarding them, and returns the final status. Tagged `.NoDiscard`.
- **Grpc.ClientCall** · [`export let cancel = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L995)
  Cancels the call: the stream is reset with CANCEL, and the call ends with CANCELLED unless it had ended already.
- **Grpc.ClientCall** · [`export let status = func -> optional.Optional<statuses.RpcStatus>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1012)
  The final status, `None` while the call is still going. Tagged `.NoDiscard`.
- **Grpc.ClientCall** · [`export let headers = func -> meta.Metadata`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1016)
  The response header metadata, once the call ended. Tagged `.NoDiscard`.
- **Grpc.ClientCall** · [`export let trailers = func -> meta.Metadata`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1020)
  The custom trailing metadata, once the call ended. Tagged `.NoDiscard`.
- **Grpc.ClientCall** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1023)
  The method and whether the call ended.
- **Grpc** · [`export let call_unary = func<Req, Resp>(channel: GrpcChannel, path: calls.MethodPath, request: Req, request_codec: codecs.RpcCodec<Req>, response_codec: codecs.RpcCodec<Resp>, call_metadata: meta.Metadata, budget: optional.Optional<Duration>) -> Result<Resp>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1294)
  A typed unary call through `codec`s for the request and response. Tagged `.NoDiscard`.
- **Grpc** · [`export let unary_handler = func(body: func(uint8[list]) -> Result<uint8[list]>) -> Service<calls.RpcRequest, calls.RpcResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1307)
  A unary handler from a function over message bytes. Tagged `.NoDiscard`.
- **Grpc** · [`export let BytesHandler = class implements Service<calls.RpcRequest, calls.RpcResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1312)
  A unary handler over the request's one message. Tagged `.Final`.
- **Grpc.BytesHandler** · [`export let init = func(run: func(uint8[list]) -> Result<uint8[list]>)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1317)
  Wraps `run`.
- **Grpc.BytesHandler** · [`export let call = func(request: calls.RpcRequest) -> Result<calls.RpcResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1322)
  Runs the function on the first message.
- **Grpc.BytesHandler** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1326)
  `BytesHandler`.
- **Grpc** · [`export let H2Transport = class implements Service<calls.WireRequest, calls.WireResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1331)
  A gRPC transport over one `H2Client`: each call is one stream. Tagged `.Final`, `.NotThreadSafe`.
- **Grpc.H2Transport** · [`export last client: h2.H2Client`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1333)
  The connection.
- **Grpc.H2Transport** · [`export last max_body: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1335)
  The largest response body accepted, framing included.
- **Grpc.H2Transport** · [`export let init = func(connection: h2.H2Client, limit: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1338)
  A transport over `connection`, accepting response bodies of at most `limit` octets.
- **Grpc.H2Transport** · [`export let call = func(request: calls.WireRequest) -> Result<calls.WireResponse>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1346)
  Sends the request's headers and body on a new stream and reads the whole response. A response that ends after its headers is Trailers-Only: its status is in the headers. Tagged `.NoDiscard`.
- **Grpc.H2Transport** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1416)
  "H2Transport(CLIENT)".
- **Grpc** · [`export let channel_over = func(client: h2.H2Client, subtype: string, max_message_size: int) -> GrpcChannel`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1421)
  A channel over `client`, for the content subtype `subtype` (such as "proto"). Tagged `.NoDiscard`. Since 0.3.1.
- **Grpc** · [`export let connect = func(authority: string, protocol: Protocol, tls: bool, subtype: string) -> Result<GrpcChannel>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1429)
  A channel over a new HTTP/2 connection to `authority` (`host:port`, or `[ipv6]:port`): TLS with ALPN h2 and system trust when `tls`, h2c with prior knowledge otherwise, with a thirty-second TCP connect for h2c. `Protocol.Http3` fails with a typed `Unsupported`. Needs the net capability, and the clock for TLS. Tagged `.NoDiscard`.
- **Grpc** · [`export let connect_with = func(authority: string, config: tls_config.TlsConfig, subtype: string) -> Result<GrpcChannel>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1450)
  As `connect` over TLS, with an explicit client configuration offering exactly ALPN h2. Tagged `.NoDiscard`. Since 0.3.1.
- **Grpc** · [`export let as_status_error = func(problem: errors.Error) -> errors.Error`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/grpc.nra#L1494)
  The status error of a transport failure: a status error as is, otherwise UNAVAILABLE. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
