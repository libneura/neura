# `Std.Net.Realtime.Ws.Handshake`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Realtime.Ws.Handshake`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Realtime.Ws.Handshake`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Handshake** · [`export const Guid: string = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L25)
  The GUID a server appends to the client's key (RFC 6455 section 1.3).
- **Handshake** · [`export const Version: string = "13"`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L28)
  The only protocol version RFC 6455 defines (section 4.1).
- **Handshake** · [`export const ErrorCode: string = "ws.handshake"`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L31)
  The error code of a handshake failure.
- **Handshake** · [`export let Header = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L35)
  One header field: a name and its value. Tagged `.Final`, `.Immutable`.
- **Handshake.Header** · [`export last name: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L37)
  The field name as written.
- **Handshake.Header** · [`export last value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L39)
  The field value with surrounding whitespace removed.
- **Handshake.Header** · [`export let init = func(field: string, text: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L42)
  Stores the name and value.
- **Handshake.Header** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L48)
  Equal when the names match without ASCII case and the values match exactly.
- **Handshake.Header** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L56)
  Combines the lowercase name and the value.
- **Handshake.Header** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L60)
  `name: value`.
- **Handshake** · [`export let ClientRequest = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L65)
  The opening request a client sends (RFC 6455 section 4.1). Tagged `.Final`.
- **Handshake.ClientRequest** · [`export last host: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L67)
  The Host header value, `host` or `host:port`.
- **Handshake.ClientRequest** · [`export last path: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L69)
  The request target: the resource name of the WebSocket URI, starting with `/`.
- **Handshake.ClientRequest** · [`export last key: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L71)
  The base64 nonce sent as Sec-WebSocket-Key.
- **Handshake.ClientRequest** · [`export last protocols: string[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L73)
  The subprotocols offered, most preferred first.
- **Handshake.ClientRequest** · [`export last extensions: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L75)
  The Sec-WebSocket-Extensions offer, or the empty string for none.
- **Handshake.ClientRequest** · [`export let init = func(host_value: string, target: string, nonce: string, offered: string[list], extension_offer: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L78)
  Stores the fields; use `client_request` to make one with a fresh key.
- **Handshake.ClientRequest** · [`export let headers = func -> Header[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L89)
  The request headers in the order they are written. Tagged `.NoDiscard`.
- **Handshake.ClientRequest** · [`export let check = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L110)
  Checks the parts before they are written: the path is visible ASCII (origin or absolute form), the host a host and port without userinfo, each protocol a token (RFC 6455 section 4.1), and the extension offer the Sec-WebSocket-Extensions syntax (RFC 6455 section 9.1). A failure is the Custom error `ws.handshake`. Tagged `.NoDiscard`. Since 0.3.1.
- **Handshake.ClientRequest** · [`export let to_text = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L131)
  The HTTP/1.1 request head, ending with the empty line. Parts `check` refuses trap with "invalid argument: header value", as `request_text` does. Tagged `.NoDiscard`.
- **Handshake.ClientRequest** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L134)
  The host, path and offered protocols; the key is shown because it is a public nonce.
- **Handshake** · [`export let ClientOffer = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L140)
  What a server learned from a valid client request (RFC 6455 section 4.2.1). Tagged `.Final`.
- **Handshake.ClientOffer** · [`export last path: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L142)
  The request target.
- **Handshake.ClientOffer** · [`export last host: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L144)
  The Host header value.
- **Handshake.ClientOffer** · [`export last key: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L146)
  The Sec-WebSocket-Key value.
- **Handshake.ClientOffer** · [`export last origin: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L148)
  The Origin header value, or the empty string when absent.
- **Handshake.ClientOffer** · [`export last protocols: string[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L150)
  The offered subprotocols in the client's order.
- **Handshake.ClientOffer** · [`export last extensions: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L152)
  The Sec-WebSocket-Extensions offer, or the empty string.
- **Handshake.ClientOffer** · [`export last headers: Header[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L156)
  Every header field of the request, in order (cookies and credentials included); empty when the offer was made with the six-value form. Since 0.3.1.
- **Handshake.ClientOffer** · [`export let init = func(target: string, host_value: string, nonce: string, origin_value: string, offered: string[list], extension_offer: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L159)
  Stores the fields; `validate_client_request` makes one.
- **Handshake.ClientOffer** · [`export let accept_headers = func(protocol: Optional<string>, extension_response: string) -> Header[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L184)
  The response headers that accept this offer with the chosen subprotocol and extension response (each `None` or empty to choose none), status 101. Tagged `.NoDiscard`.
- **Handshake.ClientOffer** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L202)
  The path, host and offered protocols.
- **Handshake** · [`export let ServerAcceptance = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L208)
  What a client learned from a valid server response (RFC 6455 section 4.1). Tagged `.Final`, `.Immutable`.
- **Handshake.ServerAcceptance** · [`export last protocol: Optional<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L210)
  The subprotocol the server chose, if any.
- **Handshake.ServerAcceptance** · [`export last extensions: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L212)
  The Sec-WebSocket-Extensions response, or the empty string.
- **Handshake.ServerAcceptance** · [`export let init = func(chosen: Optional<string>, extension_response: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L215)
  Stores the fields.
- **Handshake.ServerAcceptance** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L221)
  Equal when the chosen protocol and the extension response are.
- **Handshake.ServerAcceptance** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L229)
  Combines the protocol and the extension response, consistent with equals.
- **Handshake.ServerAcceptance** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L233)
  The chosen protocol and extensions.
- **Handshake** · [`export let RequestHead = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L244)
  An HTTP/1.1 request head: method, target and headers. Tagged `.Final`.
- **Handshake.RequestHead** · [`export last method: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L246)
  The method token.
- **Handshake.RequestHead** · [`export last target: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L248)
  The request target.
- **Handshake.RequestHead** · [`export last version: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L250)
  The HTTP version, such as `HTTP/1.1`.
- **Handshake.RequestHead** · [`export last headers: Header[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L252)
  The header fields in order.
- **Handshake.RequestHead** · [`export let init = func(verb: string, request_target: string, http_version: string, fields: Header[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L255)
  Stores the fields.
- **Handshake.RequestHead** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L263)
  The request line.
- **Handshake** · [`export let ResponseHead = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L268)
  An HTTP/1.1 response head: status, reason and headers. Tagged `.Final`.
- **Handshake.ResponseHead** · [`export last status: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L270)
  The three-digit status code.
- **Handshake.ResponseHead** · [`export last reason: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L272)
  The reason phrase, possibly empty.
- **Handshake.ResponseHead** · [`export last headers: Header[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L274)
  The header fields in order.
- **Handshake.ResponseHead** · [`export let init = func(code: int, phrase: string, fields: Header[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L277)
  Stores the fields.
- **Handshake.ResponseHead** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L284)
  The status line.
- **Handshake** · [`export let sha1 = func(bytes: uint8[list]) -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L292)
  The 20-byte SHA-1 hash (FIPS 180-4) of the bytes. Exposed for the handshake and for tests of it. SHA-1 is not collision resistant; do not use it for new integrity or signature purposes. Tagged `.NoDiscard`, `.Pure`.
- **Handshake** · [`export let accept_key = func(key: string) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L296)
  The Sec-WebSocket-Accept value for a key: base64(SHA-1(key + Guid)) (RFC 6455 section 4.2.2). Tagged `.NoDiscard`, `.Pure`.
- **Handshake** · [`export let generate_key = func(random: RandomSource) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L304)
  A fresh Sec-WebSocket-Key: 16 bytes from `random`, base64 encoded (RFC 6455 section 4.1). RFC 6455 asks for a randomly selected nonce: pass `SecureRandom.create()` in production. A seeded `Random`, or one from `Random.from_entropy`, makes the key predictable; use it only in tests. Tagged `.NoDiscard`.
- **Handshake** · [`export let is_valid_key = func(key: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L308)
  Whether the key is base64 text that decodes to exactly 16 bytes. Tagged `.NoDiscard`, `.Pure`.
- **Handshake** · [`export let client_request = func(host: string, path: string, random: RandomSource, protocols: string[list], extensions: string) -> ClientRequest`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L316)
  A client request for `path` on `host` with a key from `random`, offering the protocols and the extension offer (empty for none). Tagged `.NoDiscard`.
- **Handshake** · [`export let header_value = func(headers: Header[list], name: string) -> Optional<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L322)
  The comma-joined value of every header named `name` (ASCII case ignored), or `None` when absent. Tagged `.NoDiscard`.
- **Handshake** · [`export let split_list = func(value: string) -> string[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L336)
  The trimmed, non-empty elements of a comma-separated header value. Tagged `.NoDiscard`, `.Pure`.
- **Handshake** · [`export let list_contains = func(value: string, token: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L349)
  Whether a comma-separated header value contains `token`, ASCII case ignored. Tagged `.NoDiscard`, `.Pure`.
- **Handshake** · [`export let validate_client_request = func(head: RequestHead) -> Result<ClientOffer>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L367)
  Checks a client's opening request as a server must (RFC 6455 section 4.2.1). Requires the GET method, HTTP/1.1 or later, exactly one Host header whose value is a host and port without userinfo, a request-target in origin form or in absolute form (`http`, `https`, `ws` or `wss`) naming the Host value's authority, without a fragment (RFC 9112 section 3.2), an Upgrade list containing `websocket` and a Connection list containing `Upgrade` (ASCII case ignored), a Sec-WebSocket-Key that decodes to 16 bytes, and Sec-WebSocket-Version 13. A wrong version fails with a message naming it; a server should then answer with `version_mismatch_headers` and status 426. Tagged `.NoDiscard`.
- **Handshake** · [`export let version_mismatch_headers = func -> Header[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L406)
  The headers of a 426 response to a request with an unsupported version (RFC 6455 section 4.4). Tagged `.NoDiscard`.
- **Handshake** · [`export let choose_protocol = func(offered: string[list], supported: string[list]) -> Optional<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L415)
  The first of the client's protocols that the server supports, in the client's order of preference, or `None`. Tagged `.NoDiscard`.
- **Handshake** · [`export let validate_server_response = func(request: ClientRequest, head: ResponseHead) -> Result<ServerAcceptance>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L432)
  Checks a server's response as a client must (RFC 6455 section 4.1, "the client MUST validate"). Requires status 101, an Upgrade list containing `websocket`, a Connection list containing `Upgrade`, a Sec-WebSocket-Accept equal to `accept_key(request.key)`, a Sec-WebSocket-Protocol (if any) that the request offered, and Sec-WebSocket-Extensions (if any) naming only extensions the request offered. Tagged `.NoDiscard`.
- **Handshake** · [`export let extension_names = func(value: string) -> string[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L476)
  The extension names of a Sec-WebSocket-Extensions value, in order (parameters dropped). Tagged `.NoDiscard`, `.Pure`.
- **Handshake** · [`export let request_text = func(method: string, target: string, headers: Header[list]) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L491)
  An HTTP/1.1 request head: request line, header lines and the empty line, each ending in CRLF. A method or header name that is not a token, a target that is not visible ASCII, or a header value with a control byte (CR, LF and NUL among them; HTAB is allowed) traps with "invalid argument: header value", as `Std.Net.Http.Headers` does, so no value can end a line or start another. Tagged `.NoDiscard`, `.Pure`.
- **Handshake** · [`export let response_text = func(status: int, reason: string, headers: Header[list]) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L503)
  An HTTP/1.1 response head with the status and reason, ending with the empty line. A status outside 100 through 999, a reason with a control byte, or a header `request_text` refuses traps with "invalid argument: header value". Tagged `.NoDiscard`, `.Pure`.
- **Handshake** · [`export let head_end = func(bytes: uint8[list]) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L544)
  The byte offset just past the first CRLF CRLF in `bytes` (the end of an HTTP head), or -1. Tagged `.NoDiscard`, `.Pure`.
- **Handshake** · [`export let parse_request_head = func(text: string) -> Result<RequestHead>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L556)
  Parses an HTTP/1.1 request head (request line and header lines, CRLF line ends; the final empty line may be present or not). Tagged `.NoDiscard`.
- **Handshake** · [`export let parse_response_head = func(text: string) -> Result<ResponseHead>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/realtime/ws/handshake.nra#L581)
  Parses an HTTP/1.1 response head (status line and header lines). Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
