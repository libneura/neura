# `Std.Net.Http.Fetch`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Http.Fetch`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Http.Fetch`](#exported-declarations)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)
- [The `neura.http.fetch` service: arguments, error codes, CORS and limits](Providers#http-fetch)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Fetch** · [`export const Credentials = enum (Omit, SameOrigin, Include)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L37)
  Whether the browser sends cookies and HTTP authentication with the request. Since 0.3.0.
- **Fetch** · [`export const FetchFailure = enum ( InvalidInput, TimedOut, Unsupported, CapabilityDenied, Cancelled, TooLarge, Busy, OutcomeUnknown, Other, RedirectDenied, NotProcessed )`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L41)
  Why a fetch produced no response. RedirectDenied and NotProcessed are new in 0.3.1. Since 0.3.0.
- **Fetch** · [`export const DefaultTimeoutSeconds: int64 = 30`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L55)
  The default timeout of a request, 30 seconds, as for generated clients.
- **Fetch** · [`export const Response = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L60)
  An HTTP response: the status, the header pairs the host exposes (in a browser, lowercase names, and for a cross-origin response only those CORS exposes), and the body bytes. Since 0.3.0.
- **Fetch.Response** · [`export last status: int`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L62)
  The HTTP status code.
- **Fetch.Response** · [`export last body: uint8[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L64)
  The response body.
- **Fetch.Response** · [`export const init = func(code: int, header_pairs: (string, string)[list], bytes: uint8[list])`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L68)
  Creates a response from its parts.
- **Fetch.Response** · [`export const ok = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L76)
  Whether the status is 200 to 299. Tagged `.Pure`.
- **Fetch.Response** · [`export const headers = func -> (string, string)[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L80)
  The header pairs in the host's order. Tagged `.Pure`.
- **Fetch.Response** · [`export const header = func(name: string) -> optional.Optional<string>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L90)
  The value of the first header with this name, compared without regard to ASCII case. Tagged `.Pure`.
- **Fetch.Response** · [`export const text = func -> result.Result<string>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L101)
  The body as UTF-8 text, or an Encoding error. Tagged `.NoDiscard`.
- **Fetch.Response** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L105)
  The status and the body's size. Tagged `.Pure`.
- **Fetch** · [`export const Request = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L112)
  A request to send: a method, a URL (absolute, or relative to the page in a browser), headers, a body, a timeout and a credentials mode. Each `with_` member returns a new request. Since 0.3.0.
- **Fetch.Request** · [`export last method: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L114)
  The method, such as GET or POST.
- **Fetch.Request** · [`export last url: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L116)
  The URL.
- **Fetch.Request** · [`export last body: uint8[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L118)
  The body; empty for none.
- **Fetch.Request** · [`export last timeout: Duration`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L120)
  The longest the exchange may take. Zero or less uses the host's default.
- **Fetch.Request** · [`export last credentials: Credentials`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L122)
  The credentials mode.
- **Fetch.Request** · [`export const init = func(verb: string, target: string, header_pairs: (string, string)[list], bytes: uint8[list], limit: Duration, mode: Credentials)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L126)
  Creates a request from all of its parts.
- **Fetch.Request** · [`export const headers = func -> (string, string)[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L138)
  The header pairs in the order they were added. Tagged `.Pure`.
- **Fetch.Request** · [`export const with_header = func(name: string, value: string) -> Request`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L142)
  The same request with one more header. Tagged `.Pure`.
- **Fetch.Request** · [`export const with_body = func(bytes: uint8[list]) -> Request`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L150)
  The same request with this body. Tagged `.Pure`.
- **Fetch.Request** · [`export const with_text = func(content_type: string, text: string) -> Request`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L155)
  The same request with a text body and a Content-Type header. Tagged `.Pure`.
- **Fetch.Request** · [`export const with_timeout = func(limit: Duration) -> Request`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L163)
  The same request with this timeout. Tagged `.Pure`.
- **Fetch.Request** · [`export const with_credentials = func(mode: Credentials) -> Request`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L167)
  The same request with this credentials mode. Tagged `.Pure`.
- **Fetch.Request** · [`export const send = func -> result.Result<Response>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L172)
  Sends the request and waits for the response. Tagged `.NoDiscard`.
- **Fetch.Request** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L185)
  The method and URL. Tagged `.Pure`.
- **Fetch** · [`export let request = func(method: string, url: string) -> Request`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L190)
  A request with no headers or body, the default timeout, and same-origin credentials. Tagged `.Pure`.
- **Fetch** · [`export let get = func(url: string) -> result.Result<Response>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L198)
  Sends a GET request with the defaults of `request`. Tagged `.NoDiscard`.
- **Fetch** · [`export let post_text = func(url: string, content_type: string, text: string) -> result.Result<Response>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L202)
  Sends a POST request with a text body of the content type, and the defaults of `request`. Tagged `.NoDiscard`.
- **Fetch** · [`export let failure_of = func(e: Error) -> FetchFailure`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/http/fetch.nra#L207)
  Classifies an error that `send` returned; any other error is Other. Tagged `.Pure`.
<!-- END SOURCE API -->
