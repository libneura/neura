# `Std.Net.Realtime.Ws.WebSocket`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Realtime.Ws.WebSocket`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Realtime.Ws.WebSocket`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **WebSocket** · [`export const MaxHeadBytes: int = 16384`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L52)
  The largest HTTP head `connect` and `accept` read, in bytes.
- **WebSocket** · [`export const CloseWait: Duration = of_seconds(5)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L55)
  How long `close_with` waits for the peer's close frame: 5 seconds. Since 0.3.1.
- **WebSocket** · [`export const CloseDrainLimit: int = 64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L58)
  How many data messages `close_with` discards while it waits for the peer's close frame. Since 0.3.1.
- **WebSocket** · [`export let ReadyState = enum (Open, Closing, Closed)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L61)
  The states of a connection (RFC 6455 section 4.1 and 7).
- **WebSocket** · [`export let WebSocketOptions = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L65)
  Size limits of a connection. Tagged `.Final`, `.Immutable`.
- **WebSocket.WebSocketOptions** · [`export last max_frame_size: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L67)
  The largest frame payload accepted.
- **WebSocket.WebSocketOptions** · [`export last max_message_size: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L69)
  The largest reassembled message accepted.
- **WebSocket.WebSocketOptions** · [`export last max_fragment_size: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L71)
  The largest payload of a frame `send` writes.
- **WebSocket.WebSocketOptions** · [`export last permessage_deflate: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L73)
  Whether to negotiate permessage-deflate (RFC 7692).
- **WebSocket.WebSocketOptions** · [`export let init = func(frame_limit: int, message_limit: int, fragment: int, deflate: bool = false)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L77)
  Stores the limits and whether to negotiate permessage-deflate. A frame limit below 125 or a fragment size below 1 traps with "invalid argument: WebSocketOptions".
- **WebSocket.WebSocketOptions** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L88)
  Equal when the three limits and the compression setting are.
- **WebSocket.WebSocketOptions** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L97)
  Combines the three limits and the compression setting, consistent with equals.
- **WebSocket.WebSocketOptions** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L102)
  The three limits, and permessage-deflate when it is on.
- **WebSocket** · [`export let default_options = func -> WebSocketOptions`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L110)
  1 MiB frames, 16 MiB messages, 64 KiB fragments, no compression. Tagged `.NoDiscard`.
- **WebSocket** · [`export let StreamTransport = class implements Transport<uint8[list], uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L115)
  A byte transport over read, write and close functions, such as the bound methods of a `Std.Net.TcpStream`. `receive` reads at most `chunk` bytes; an empty read is the end of the stream. Tagged `.Final`, `.NotThreadSafe`.
- **WebSocket.StreamTransport** · [`export let init = func(read: func(int) -> Result<uint8[list]>, write: func(uint8[list]) -> Result<Unit>, release: func() -> Result<Unit>, size: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L126)
  Stores the functions. A chunk below 1 traps with "invalid argument: chunk".
- **WebSocket.StreamTransport** · [`export let receive = func -> Result<Optional<uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L138)
  The next bytes, or `None` at the end of the stream.
- **WebSocket.StreamTransport** · [`export let send = func(data: uint8[list]) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L145)
  Writes the bytes.
- **WebSocket.StreamTransport** · [`export let close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L148)
  Releases the stream.
- **WebSocket.StreamTransport** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L151)
  The read size.
- **WebSocket** · [`export let over_tcp = func(stream: tcp.TcpStream) -> StreamTransport`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L156)
  A byte transport over a TCP stream, reading 16 KiB at a time. Tagged `.NoDiscard`.
- **WebSocket** · [`export let WebSocket = class implements FramedTransport<Message>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L161)
  One WebSocket connection. Tagged `.Final`, `.NotThreadSafe`.
- **WebSocket.WebSocket** · [`export last role: frames.Role`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L165)
  Which end this is.
- **WebSocket.WebSocket** · [`export last protocol: Optional<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L175)
  The subprotocol agreed in the handshake, if any.
- **WebSocket.WebSocket** · [`export let state: ReadyState = ReadyState.Open { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L177)
  The connection state.
- **WebSocket.WebSocket** · [`export let peer_close: Optional<close_status.CloseReason> = Optional<close_status.CloseReason>.None { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L181)
  The status and reason of the peer's close frame, once received.
- **WebSocket.WebSocket** · [`export let pongs: int = 0 { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L193)
  The number of pongs received, at most the largest `int`.
- **WebSocket.WebSocket** · [`export last deflate: Optional<permessage.DeflateParams>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L197)
  The agreed permessage-deflate parameters, if the extension is in use.
- **WebSocket.WebSocket** · [`export let init = func(bytes: Transport<uint8[list], uint8[list]>, endpoint: frames.Role, masks: RandomSource, limits: WebSocketOptions, agreed: Optional<string>, leftover: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L203)
  A connection whose handshake is done; `leftover` holds bytes read past the handshake, and `extension` the agreed permessage-deflate parameters, if any (none in the form without it).
- **WebSocket.WebSocket** · [`export let receive = func -> Result<Optional<Message>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L236)
  The next data message, `None` after the closing handshake, or the failure that ended the connection. An Io error of kind TimedOut from the transport (a TCP read timeout) is returned without closing anything: the caller may check the heartbeat and call `receive` again. Tagged `.NoDiscard`.
- **WebSocket.WebSocket** · [`export let send = func(data: Message) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L311)
  Sends a message, fragmented as the options say. Fails with an Io error of kind Closed once this end has started closing. Tagged `.NoDiscard`.
- **WebSocket.WebSocket** · [`export let ping = func(payload: uint8[list]) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L329)
  Sends a ping with the payload (at most 125 bytes, or it fails with status 1002). Tagged `.NoDiscard`.
- **WebSocket.WebSocket** · [`export let close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L338)
  The closing handshake with status 1000 and no reason.
- **WebSocket.WebSocket** · [`export let close_with = func(code: int, reason: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L347)
  The closing handshake (RFC 6455 section 7.1.2): sends a close frame with the status and reason, reads until the peer's close frame (data messages are discarded) or the end of the stream, and closes the transport. A status not valid on the wire or a reason over 123 bytes fails before anything is sent. If the wait fails (a read timeout included), the transport is closed and the failure returned. The wait ends after `CloseWait` (5 seconds) on the monotonic clock, or `CloseDrainLimit` messages discarded, whichever comes first (RFC 6455 section 7.1.1): then the transport is closed and the call fails with an Io error of kind TimedOut. Closing a closed connection returns Ok.
- **WebSocket.WebSocket** · [`export let close_within = func(code: int, reason: string, wait: Duration) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L354)
  As `close_with`, waiting at most `wait` for the peer's close frame; a negative wait traps with "invalid argument: negative timeout". The second form also sets after how many discarded data messages the wait ends (`CloseDrainLimit` in the first); a negative count traps with "invalid argument: messages", and 0 ends the wait without reading. Since 0.3.1.
- **WebSocket.WebSocket** · [`export let send_close = func(code: int, reason: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L415)
  Starts the closing handshake without waiting: sends a close frame with the status and reason and moves to Closing; `receive` then returns `None` once the peer's close frame arrives. Fails like `close_with` for an invalid status or reason, and with an Io error of kind Closed when a close frame was already sent. Tagged `.NoDiscard`.
- **WebSocket.WebSocket** · [`export let supervise = func(supervisor_value: heartbeat.Heartbeat, source: Clock)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L428)
  Attaches a heartbeat supervisor that reads `source`'s monotonic time. Every received frame counts as activity.
- **WebSocket.WebSocket** · [`export let check_heartbeat = func -> Result<heartbeat.HeartbeatAction>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L436)
  Runs the attached heartbeat once: sends the ping it asks for, or on `PeerDead` closes the transport without a closing handshake. Without a supervisor it answers `Wait`. Tagged `.NoDiscard`.
- **WebSocket.WebSocket** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L462)
  The role, state and protocol.
- **WebSocket** · [`export let over_upgraded = func(bytes: Transport<uint8[list], uint8[list]>, role: frames.Role, random: RandomSource, options: WebSocketOptions, protocol: Optional<string>) -> WebSocket`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L581)
  Wraps a transport whose opening handshake already happened (for instance an HTTP/2 or HTTP/3 stream opened by extended CONNECT), with the permessage-deflate parameters that handshake agreed, if any. Tagged `.NoDiscard`.
- **WebSocket** · [`export let connect = func(bytes: Transport<uint8[list], uint8[list]>, request: handshake.ClientRequest, random: RandomSource, options: WebSocketOptions) -> Result<WebSocket>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L595)
  The client opening handshake: writes the request, reads and validates the response (`Handshake.validate_server_response`), and returns the open connection. When the options enable permessage-deflate and the request offered it, a response that agrees to it is checked with `PermessageDeflate.validate_response`; a response that agrees to any other extension, or to permessage-deflate when the options do not enable it, fails with status 1010. A request that `ClientRequest.check` refuses fails before anything is sent. On failure the transport is closed. Tagged `.NoDiscard`.
- **WebSocket** · [`export let OfferDecision = enum ( Accept(Optional<string>), Refuse { status: int, reason: string } )`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L654)
  A program's answer to a client's opening request, for the form of `accept` that takes a decision: `Accept` with the subprotocol to use (one the client offered) or `None`, or `Refuse` with an HTTP status from 400 through 599 and its reason phrase. Since 0.3.1.
- **WebSocket** · [`export let accept = func(bytes: Transport<uint8[list], uint8[list]>, supported: string[list], random: RandomSource, options: WebSocketOptions) -> Result<WebSocket>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/web-socket.nra#L672)
  The server opening handshake. A server that browsers reach must check the request's Origin before it accepts (RFC 6455 section 10.2), or any web page can open a connection with the user's cookies: this form does not look at Origin, the path or the headers, so such a server uses the form that takes `decide`, for example `WebSocket.accept(bytes, func(offer: Handshake.ClientOffer) -> OfferDecision => if (offer.origin == "https://app.example") OfferDecision.Accept(Optional<string>.None) else OfferDecision.Refuse { status: 403, reason: "Forbidden" }, random, options)`. It reads and validates the request (`Handshake.validate_client_request`), chooses the first offered protocol in `supported`, agrees to permessage-deflate when the options enable it and the client offered it acceptably, writes the 101 response, and returns the open connection. An invalid request is answered with 400 (426 and Sec-WebSocket-Version for a wrong version), the transport is closed, and the validation error is returned. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
