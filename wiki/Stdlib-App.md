# `Std.App`

[Standard library index](Stdlib) · [Shared contracts and implementation decisions](Stdlib-Design) · [Language status](Status)

Import this module as `Std.App`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.App`](#exported-declarations)
- [Server host](Server-Host)
- [Endpoint sessions](Server-Host#endpoint-sessions)
- [HTTP endpoint dispatch](Stdlib-App-Endpoints)
- [Jobs and streamed uploads](Sql#jobs-and-streamed-uploads)
- [Implementation decisions and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **App** · [`export const LogLevel = enum (Trace, Debug, Info, Warn, Error)`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L42)
  The levels of `Context.log`, in increasing severity.
- **App** · [`export const RequestContext = class`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L45)
  The host services and request of one endpoint call. An open endpoint has an empty principal.
- **App.RequestContext** · [`export last request: Request`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L46)
- **App.RequestContext** · [`export last principal: string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L47)
- **App.RequestContext** · [`export const init = func(context: Context, incoming: Request, identity: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L50)
- **App.RequestContext** · [`export const config = func(key: string) -> string?`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L56)
- **App.RequestContext** · [`export const sql_pool = func(name: string) -> Result<sql.Pool>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L57)
- **App.RequestContext** · [`export const log = func(level: LogLevel, message: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L58)
- **App.RequestContext** · [`export const login = func(policy: string, identity: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L63)
  Issue a fresh cookie on success. The application must authenticate the user and authorize the policy before calling this with its own trusted principal identifier. Tagged `.NoDiscard`. Since 0.3.1.
- **App.RequestContext** · [`export const login_with = func(policy: string, verify: func(Request) -> Result<string>) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L70)
  Check the origin and protect the exchange before invoking the application's verifier. Return false for a rejected login (an empty identity). The verifier must authenticate the user and authorize the named policy. Tagged `.NoDiscard`. Since 0.3.1.
- **App.RequestContext** · [`export const renew = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L82)
  Rotate a live session and extend its expiry up to its original absolute limit. Tagged `.NoDiscard`. Since 0.3.1.
- **App.RequestContext** · [`export const logout = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L86)
  Revoke this browser session and expire its cookie on success. Tagged `.NoDiscard`. Since 0.3.1.
- **App** · [`export const Request = class`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L99)
  One HTTP request as the host received it. For `Context.serve` the body is complete: the context reads it, within the host's body limit (S-6), before it calls the handler. For `Context.serve_streamed` it is empty and the handler reads the body from a `BodyReader`.
- **App.Request** · [`export last method: string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L101)
  The method token, such as GET or POST.
- **App.Request** · [`export last target: string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L103)
  The request target in origin form, the path and, after `?`, the query: an absolute-form target (`http://h/p?q`) arrives as `/p?q`.
- **App.Request** · [`export last path: string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L105)
  The target up to its first `?`, starting with `/`: the path the `Std.Net.Http` router matches, undecoded.
- **App.Request** · [`export last query: string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L107)
  The target after its first `?`, without it; empty when there is none.
- **App.Request** · [`export last headers: List<(string, string)>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L109)
  Header fields in arrival order, with lowercase names.
- **App.Request** · [`export last body: List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L111)
  The body bytes; empty when the request has no body.
- **App.Request** · [`export last client: string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L113)
  The numeric address of the client, from the connection.
- **App.Request** · [`export last scheme: string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L115)
  "http" or "https", from the listener that accepted the connection.
- **App.Request** · [`export last request_id: string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L117)
  The host's identifier of this request, as in its log records.
- **App.Request** · [`export const init = func(method_value: string, target_value: string, header_list: List<(string, string)>, body_bytes: List<uint8>, client_value: string, scheme_value: string, id: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L120)
  Builds a request; the server host's values arrive through `Context.serve`.
- **App.Request** · [`export const header = func(name: string) -> string?`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L142)
  The value of the first field named `name`, compared without ASCII case. Tagged `.NoDiscard`.
- **App.Request** · [`export const body_text = func -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L154)
  The body as UTF-8 text; invalid UTF-8 is an error. Tagged `.NoDiscard`.
- **App.Request** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L157)
  The method and target, such as "GET /parts?page=2".
- **App** · [`export const BodyReader = class`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L162)
  Reads the body of a request handled by `Context.serve_streamed` as the client sends it. Tagged `.NotThreadSafe`.
- **App.BodyReader** · [`export const init = func()`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L167)
  Readers come from `Context.serve_streamed`.
- **App.BodyReader** · [`export const read = func(max: int) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L174)
  Up to `max` further body bytes, waiting for the client to send them; an empty list at the end of the body. Fails when the body cannot be read to its end: the client left, the request deadline (S-8) passed, or the body went past S-6. Tagged `.NoDiscard`.
- **App.BodyReader** · [`export const read_all = func -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L196)
  The rest of the body. Tagged `.NoDiscard`.
- **App.BodyReader** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L215)
  A fixed description.
- **App** · [`export const BodyWriter = class`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L220)
  Writes the body of a streamed response (`stream`) to the client as it is produced. Tagged `.NotThreadSafe`.
- **App.BodyWriter** · [`export const init = func()`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L222)
  Writers come from `Context.serve` for a streamed response.
- **App.BodyWriter** · [`export const write = func(content: List<uint8>) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L228)
  Sends `content` to the client now, as one chunk; waits while the client reads slowly (backpressure). Fails when the client left or the request deadline (S-8) passed. Tagged `.NoDiscard`.
- **App.BodyWriter** · [`export const write_text = func(content: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L240)
  Sends `content` as UTF-8. Tagged `.NoDiscard`.
- **App.BodyWriter** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L243)
  A fixed description.
- **App** · [`export const Response = class`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L249)
  An HTTP response: a status from 100 through 599, header fields, and the body bytes, or for a response made by `stream` a function that writes the body. The host writes Content-Length, Transfer-Encoding and Connection itself and ignores those fields here.
- **App.Response** · [`export last status: int`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L251)
  The status code.
- **App.Response** · [`export last headers: List<(string, string)>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L253)
  Header fields in the order they are sent.
- **App.Response** · [`export last body: List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L255)
  The body bytes, within the host's response limit (S-7); empty for a streamed response.
- **App.Response** · [`export const init = func(code: int, fields: List<(string, string)>, content: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L262)
  Builds a response from its parts.
- **App.Response** · [`export const with_header = func(name: string, value: string) -> Response`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L270)
  A copy with one more header field. Tagged `.NoDiscard`.
- **App.Response** · [`export const with_stream = func(function: func(BodyWriter) -> Result<Unit>) -> Response`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L283)
  A copy whose body is written by `function` while the client receives it, instead of `body`; `stream` builds one directly. Tagged `.NoDiscard`.
- **App.Response** · [`export const is_streamed = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L293)
  Whether the body is streamed by a function (`stream`). Tagged `.NoDiscard`.
- **App.Response** · [`export const write_stream = func(writer: BodyWriter) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L298)
  Writes a streamed body through `writer`; `Context.serve` calls it after sending the head. For a response that is not streamed it writes nothing. Tagged `.NoDiscard`.
- **App.Response** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L301)
  The status and the body size, such as "200 (5 bytes)".
- **App** · [`export let stream = func(status: int, fields: List<(string, string)>, producer: func(BodyWriter) -> Result<Unit>) -> Response`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L314)
  A response whose body `producer` writes while the client receives it, sent with chunked transfer coding: a large download, server-sent events, a long report. The status and fields are sent first; the body is not buffered and S-7 does not apply to it; the request deadline (S-8) bounds it. When `producer` fails, the connection is closed without the end of the body, so the client sees it truncated. Tagged `.NoDiscard`.
- **App** · [`export let StreamingHandler = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L322)
  What `Context.serve_streamed` calls with the request, whose `body` is empty, and the reader of its body.
- **App** · [`export const FunctionStreamingHandler = class implements StreamingHandler`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L328)
  A streaming handler that calls a function.
- **App.FunctionStreamingHandler** · [`export const init = func(function: func(Request, BodyReader) -> Result<Response>)`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L333)
  Wraps `function`.
- **App.FunctionStreamingHandler** · [`export const handle = func(request: Request, body: BodyReader) -> Result<Response>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L338)
  Calls the function.
- **App.FunctionStreamingHandler** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L341)
  A fixed description.
- **App** · [`export let streaming_handler_of = func(function: func(Request, BodyReader) -> Result<Response>) -> StreamingHandler`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L346)
  A streaming handler that calls `function` for each request. Tagged `.NoDiscard`.
- **App** · [`export let Handler = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L351)
  What `Context.serve` calls with the request. `Std.Net.Http.Router` implements it; `handler_of` adapts a function.
- **App** · [`export const FunctionHandler = class implements Handler`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L357)
  A handler that calls a function.
- **App.FunctionHandler** · [`export const init = func(function: func(Request) -> Result<Response>)`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L362)
  Wraps `function`.
- **App.FunctionHandler** · [`export const handle = func(request: Request) -> Result<Response>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L367)
  Calls the function.
- **App.FunctionHandler** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L370)
  A fixed description.
- **App** · [`export let handler_of = func(function: func(Request) -> Result<Response>) -> Handler`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L375)
  A handler that calls `function` for each request. Tagged `.NoDiscard`.
- **App** · [`export let text = func(status: int, content: string) -> Response`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L380)
  A response whose body is UTF-8 text, with Content-Type text/plain; charset=utf-8. Tagged `.NoDiscard`.
- **App** · [`export let html = func(status: int, content: string) -> Response`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L385)
  A response whose body is HTML, with Content-Type text/html; charset=utf-8. Tagged `.NoDiscard`.
- **App** · [`export let json = func(status: int, encoded: string) -> Response`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L390)
  A response whose body is JSON text the caller encoded, with Content-Type application/json. Tagged `.NoDiscard`.
- **App** · [`export let empty = func(status: int) -> Response`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L394)
  A response with no body, such as 204 or a redirect with a Location field added. Tagged `.NoDiscard`.
- **App** · [`export const Context = class`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L409)
  The execution's view of its host: the assigned request, configuration and the log. Tagged `.NotThreadSafe`.
- **App.Context** · [`export const init = func()`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L414)
  Contexts come from `run`.
- **App.Context** · [`export const config = func(key: string) -> string?`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L420)
  The host configuration value of `key`: from the host's --config options, its configuration file, or the environment under its prefix. None when it is not set or there is no host. Tagged `.NoDiscard`.
- **App.Context** · [`export const sql_pool = func(name: string) -> Result<sql.Pool>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L430)
  The SQL pool the host declares under `name` (docs/runtime/Sql.md). Err of kind NotFound when the host has no such pool, and CapabilityDenied when it has none at all. Tagged `.NoDiscard`.
- **App.Context** · [`export const log = func(level: LogLevel, message: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L434)
  Writes a JSON log record through the host, with this request's identifier. Without a host the record is dropped.
- **App.Context** · [`export const count = func(name: string, amount: int64) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L446)
  Adds `amount` (zero or more) to the host counter `name`, shown on the admin listener's /metrics. A name is [A-Za-z_:][A-Za-z0-9_:]*, at most 128 bytes, and keeps the kind it was first used with. Tagged `.NoDiscard`.
- **App.Context** · [`export const gauge = func(name: string, value: int64) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L450)
  Sets the host gauge `name` to `value`, shown on the admin listener's /metrics. Tagged `.NoDiscard`.
- **App.Context** · [`export const serve_streamed = func(handler: StreamingHandler) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L464)
  Like `serve`, but calls `handler` at once with an empty `Request.body` and a `BodyReader`, so the handler reads the body as the client sends it: a large upload is processed without holding it whole. What the handler leaves unread is discarded. Tagged `.NoDiscard`.
- **App.Context** · [`export const serve = func(handler: Handler) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L494)
  Receives the request the host assigned, calls `handler` and sends its response. A startup check is answered with 204 without calling the handler. A handler error is answered with status 500 and the body {"error":"internal"}, and the error is logged with the request identifier; it does not make `serve` fail. `serve` fails when there is no assigned request (for example under `neura run`), when it is called a second time, and when the response cannot be sent. Tagged `.NoDiscard`.
- **App.Context** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L599)
  A fixed description.
- **App** · [`export let run = func(serve: func(Context) -> Result<Unit>) -> program.ExitCode`](https://github.com/libneura/neura/blob/main/stdlib/std/app.nra#L634)
  Builds the context, calls `serve` and turns its result into the exit code: Ok for Ok; for an error, Failure after the error's message is written to the log (or, without a host, to the console's error stream). Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

`Std.App` is the entry of a server image. By default, `neura-server-host` runs each request in a fresh worker process. With [worker reuse](Server-Host#reusing-worker-processes) enabled, each request still gets a fresh NVM. `Context.serve` receives the request, calls the handler and sends its response. Under `neura run` there is no assigned request and `serve` fails with `CapabilityDenied`.

`RequestContext.principal` holds the identity resolved for a protected endpoint. It is empty on an open endpoint. For a managed session, supply `login_with` with an application verifier that authenticates the user and authorizes the requested policy. Return an empty identity to reject the login. `renew` rotates a live session within its absolute lifetime, and `logout` revokes it.
