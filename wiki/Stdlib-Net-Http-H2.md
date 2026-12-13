# `Std.Net.Http.H2`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Http.H2`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Http.H2`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **H2** · [`export const Preface: string = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L56)
  The client connection preface, "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" (section 3.4).
- **H2** · [`export const NoTimeout: duration.Duration = duration.of_nanos(9223372036854775807)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L60)
  The body-idle and stream-idle setting that waits without limit: the longest duration, named so that no limit is never set by a zero. Since 0.3.1.
- **H2** · [`export const FrameHeaderSize: int = 9`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L63)
  The size of a frame header in octets (section 4.1).
- **H2** · [`export const FrameData: int = 0`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L66)
  DATA, 0x00 (section 6.1).
- **H2** · [`export const FrameHeaders: int = 1`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L68)
  HEADERS, 0x01 (section 6.2).
- **H2** · [`export const FramePriority: int = 2`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L70)
  PRIORITY, 0x02 (section 6.3, deprecated).
- **H2** · [`export const FrameRstStream: int = 3`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L72)
  RST_STREAM, 0x03 (section 6.4).
- **H2** · [`export const FrameSettings: int = 4`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L74)
  SETTINGS, 0x04 (section 6.5).
- **H2** · [`export const FramePushPromise: int = 5`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L76)
  PUSH_PROMISE, 0x05 (section 6.6).
- **H2** · [`export const FramePing: int = 6`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L78)
  PING, 0x06 (section 6.7).
- **H2** · [`export const FrameGoaway: int = 7`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L80)
  GOAWAY, 0x07 (section 6.8).
- **H2** · [`export const FrameWindowUpdate: int = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L82)
  WINDOW_UPDATE, 0x08 (section 6.9).
- **H2** · [`export const FrameContinuation: int = 9`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L84)
  CONTINUATION, 0x09 (section 6.10).
- **H2** · [`export const FlagEndStream: int = 1`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L87)
  Flag END_STREAM (DATA, HEADERS) and ACK (SETTINGS, PING), 0x01.
- **H2** · [`export const FlagAck: int = 1`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L89)
  Flag ACK of SETTINGS and PING, 0x01 (sections 6.5, 6.7).
- **H2** · [`export const FlagEndHeaders: int = 4`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L91)
  Flag END_HEADERS, 0x04 (sections 6.2, 6.6, 6.10).
- **H2** · [`export const FlagPadded: int = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L93)
  Flag PADDED, 0x08 (sections 6.1, 6.2, 6.6).
- **H2** · [`export const FlagPriority: int = 32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L95)
  Flag PRIORITY of HEADERS, 0x20 (section 6.2).
- **H2** · [`export const SettingHeaderTableSize: int = 1`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L98)
  SETTINGS_HEADER_TABLE_SIZE, 0x01; initial value 4,096 (section 6.5.2).
- **H2** · [`export const SettingEnablePush: int = 2`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L100)
  SETTINGS_ENABLE_PUSH, 0x02; initial value 1, only 0 or 1.
- **H2** · [`export const SettingMaxConcurrentStreams: int = 3`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L102)
  SETTINGS_MAX_CONCURRENT_STREAMS, 0x03; initially unlimited.
- **H2** · [`export const SettingInitialWindowSize: int = 4`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L104)
  SETTINGS_INITIAL_WINDOW_SIZE, 0x04; initial value 65,535, at most 2^31-1.
- **H2** · [`export const SettingMaxFrameSize: int = 5`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L106)
  SETTINGS_MAX_FRAME_SIZE, 0x05; initial value 16,384, 16,384 through 16,777,215.
- **H2** · [`export const SettingMaxHeaderListSize: int = 6`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L108)
  SETTINGS_MAX_HEADER_LIST_SIZE, 0x06; initially unlimited.
- **H2** · [`export const SettingEnableConnectProtocol: int = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L110)
  SETTINGS_ENABLE_CONNECT_PROTOCOL, 0x08; only 0 or 1 (RFC 8441 section 3).
- **H2** · [`export const InitialHeaderTableSize: int64 = 4096`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L113)
  The initial SETTINGS_HEADER_TABLE_SIZE.
- **H2** · [`export const InitialWindowSize: int64 = 65535`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L115)
  The initial SETTINGS_INITIAL_WINDOW_SIZE, 2^16-1.
- **H2** · [`export const MinMaxFrameSize: int64 = 16384`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L117)
  The initial and smallest SETTINGS_MAX_FRAME_SIZE, 2^14.
- **H2** · [`export const MaxFrameLength: int64 = 16777215`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L119)
  The largest SETTINGS_MAX_FRAME_SIZE and frame length, 2^24-1.
- **H2** · [`export const MaxWindowSize: int64 = 2147483647`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L121)
  The largest flow-control window, 2^31-1.
- **H2** · [`export const ErrorNoError: int = 0`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L124)
  NO_ERROR, 0x00 (section 7).
- **H2** · [`export const ErrorProtocol: int = 1`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L126)
  PROTOCOL_ERROR, 0x01.
- **H2** · [`export const ErrorInternal: int = 2`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L128)
  INTERNAL_ERROR, 0x02.
- **H2** · [`export const ErrorFlowControl: int = 3`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L130)
  FLOW_CONTROL_ERROR, 0x03.
- **H2** · [`export const ErrorSettingsTimeout: int = 4`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L132)
  SETTINGS_TIMEOUT, 0x04.
- **H2** · [`export const ErrorStreamClosed: int = 5`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L134)
  STREAM_CLOSED, 0x05.
- **H2** · [`export const ErrorFrameSize: int = 6`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L136)
  FRAME_SIZE_ERROR, 0x06.
- **H2** · [`export const ErrorRefusedStream: int = 7`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L138)
  REFUSED_STREAM, 0x07.
- **H2** · [`export const ErrorCancel: int = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L140)
  CANCEL, 0x08.
- **H2** · [`export const ErrorCompression: int = 9`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L142)
  COMPRESSION_ERROR, 0x09.
- **H2** · [`export const ErrorConnect: int = 10`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L144)
  CONNECT_ERROR, 0x0a.
- **H2** · [`export const ErrorEnhanceYourCalm: int = 11`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L146)
  ENHANCE_YOUR_CALM, 0x0b.
- **H2** · [`export const ErrorInadequateSecurity: int = 12`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L148)
  INADEQUATE_SECURITY, 0x0c.
- **H2** · [`export const ErrorHttp11Required: int = 13`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L150)
  HTTP_1_1_REQUIRED, 0x0d.
- **H2** · [`export const FrameHeader = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L154)
  A frame header (section 4.1). Tagged `.Immutable`, `.ThreadSafe`.
- **H2.FrameHeader** · [`export last length: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L156)
  The payload length, 0 through 2^24-1.
- **H2.FrameHeader** · [`export last frame_type: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L158)
  The frame type, 0 through 255.
- **H2.FrameHeader** · [`export last flags: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L160)
  The flags, 0 through 255.
- **H2.FrameHeader** · [`export last stream_id: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L162)
  The stream identifier, 0 through 2^31-1.
- **H2.FrameHeader** · [`export const init = func(size: int, kind: int, flag_bits: int, stream: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L165)
  Stores the fields; `encode_frame_header` checks their ranges.
- **H2.FrameHeader** · [`export const has_flag = func(flag: int) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L173)
  Whether every bit of `flag` is set.
- **H2.FrameHeader** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L176)
  Equal fields.
- **H2.FrameHeader** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L185)
  Combines the fields.
- **H2.FrameHeader** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L188)
  The fields by name.
- **H2** · [`export const Settings = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L195)
  The identifiers and values of a SETTINGS frame, in order. Tagged `.NotThreadSafe`.
- **H2.Settings** · [`export last ids: List<int> = new`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L197)
  The identifiers, 0 through 65,535.
- **H2.Settings** · [`export last values: List<int64> = new`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L199)
  The values, 0 through 2^32-1, parallel to `ids`.
- **H2.Settings** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L202)
  An empty list.
- **H2.Settings** · [`export const add = func(id: int, value: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L207)
  Appends a setting. Traps with "invalid argument: setting" when the identifier or value does not fit 16 or 32 bits.
- **H2.Settings** · [`export const get_or = func(id: int, fallback: int64) -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L216)
  The last value of `id` (later entries override earlier ones, section 6.5.3), or `fallback`.
- **H2.Settings** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L227)
  Equal settings in the same order.
- **H2.Settings** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L235)
  The hash of the text form.
- **H2.Settings** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L238)
  "Settings{id=value, ...}".
- **H2** · [`export let preface_bytes = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L252)
  The preface as bytes. Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **H2** · [`export let encode_frame_header = func(header: FrameHeader) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L263)
  The 9 octets of `header`, the reserved bit unset. Traps with "invalid argument: frame header" when a field is out of range. Tagged `.NoDiscard`.
- **H2** · [`export let decode_frame_header = func(bytes: List<uint8>, offset: int) -> Result<FrameHeader>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L286)
  The frame header at `offset`; the reserved bit is ignored. Err (UnexpectedEnd) when fewer than 9 bytes remain. Tagged `.NoDiscard`.
- **H2** · [`export let encode_settings = func(settings: Settings) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L300)
  The SETTINGS payload holding `settings` in order (section 6.5.1). Tagged `.NoDiscard`.
- **H2** · [`export let decode_settings = func(payload: List<uint8>) -> Result<Settings>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L320)
  The settings of a SETTINGS payload. Errors are `error.custom` with the HTTP/2 error name as the code: FRAME_SIZE_ERROR for a length that is not a multiple of 6 (section 6.5); PROTOCOL_ERROR for ENABLE_PUSH or ENABLE_CONNECT_PROTOCOL other than 0 or 1, or MAX_FRAME_SIZE outside 16,384 through 16,777,215; FLOW_CONTROL_ERROR for INITIAL_WINDOW_SIZE above 2^31-1 (section 6.5.2). Tagged `.NoDiscard`.
- **H2** · [`export const H2Connection = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L366)
  A low-level HTTP/2 frame sender over a verified TLS connection. It does not read peer frames, acknowledge their settings, enforce stream lifecycle, or multiplex requests; `Http.Fetch` owns that driver. Made by `connect` of this module; its constructor is internal. Tagged `.NotThreadSafe`.
- **H2.H2Connection** · [`export last authority: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L368)
  The authority the connection was opened to.
- **H2.H2Connection** · [`export const send_frame = func(header: FrameHeader, payload: List<uint8>) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L386)
  Writes one complete frame within the connection's positive per-operation deadline. A write waiting on TLS lets other tasks run. Length/payload disagreements and fixed-size frame violations return FRAME_SIZE_ERROR; invalid stream identifiers return PROTOCOL_ERROR. Frames remain limited to 16,384 payload bytes. Tagged `.NoDiscard`. Since 0.3.1.
- **H2.H2Connection** · [`export const close = func(error_code: int) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L407)
  Sends GOAWAY with last-stream-id zero, sends close_notify and discards inbound data until peer close_notify, within one deadline. TLS waits let other tasks run. Releases TLS on success or failure. Closing again succeeds. A negative `error_code` returns InvalidInput without closing. Tagged `.NoDiscard`. Since 0.3.1.
- **H2.H2Connection** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L439)
  The authority.
- **H2** · [`export let connect = func(authority: string, settings: Settings) -> Result<H2Connection>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L509)
  Opens verified TLS with ALPN h2 and system trust, then writes the preface and SETTINGS. The complete connect operation has a thirty-second deadline. Network waits park the calling task while other tasks run. Needs net and clock capabilities. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export let connect_with = func(authority: string, settings: Settings, config: tls_config.TlsConfig) -> Result<H2Connection>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L520)
  As `connect`, with explicit trust/credentials and a positive total handshake/preface deadline. `config` must be a client configuration offering exactly h2. Later sends use the same duration as a fresh per-operation deadline. Explicit trust/credential files also require the fs capability. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export let hpack_encode = func(fields: header_map.Headers) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L595)
  Compresses regular header fields as an independent HPACK block. Names are lowercased. Unlike the former stub, encoding returns a Result. See `hpack_encode_fields` for limits and state. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export let hpack_decode = func(block: List<uint8>) -> Result<header_map.Headers>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L606)
  Decodes regular fields into Headers. A pseudo-header returns PROTOCOL_ERROR rather than reaching Headers' token-name trap; use `hpack_decode_fields` for complete HTTP/2 field sections. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export let hpack_encode_fields = func(fields: List<(string, string)>) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L624)
  Compresses lowercase name/value pairs, including pseudo-header names. Each call uses a new encoder with dynamic table size zero and no indexing. At most 256 fields and 65,536 total name/value bytes or encoded bytes; a conservative encoder allocation bound also applies. Invalid field text is PROTOCOL_ERROR, limits are hpack.limit, and an HTTP/2-disabled provider returns typed Unsupported. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export let hpack_decode_fields = func(block: List<uint8>) -> Result<List<(string, string)>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L643)
  Decodes a complete independent block with an initial 4,096-byte dynamic table, including RFC 7541 Huffman strings and table references created within this block. No table state survives a call. Bounds are those of `hpack_encode_fields`; malformed text/encoding is COMPRESSION_ERROR. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export const H2Settings = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L703)
  What an HTTP/2 connection of `H2Client` or `serve_connection` advertises and enforces. Tagged `.Immutable`. Since 0.3.1.
- **H2.H2Settings** · [`export last header_list_limit: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L707)
  SETTINGS_MAX_HEADER_LIST_SIZE: the largest header list accepted, measured as RFC 9113 section 6.5.2 does; 16,384 by default and at most `MaxHeaderListLimit`, so that gRPC metadata is not refused out of the box.
- **H2.H2Settings** · [`export last max_streams: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L709)
  SETTINGS_MAX_CONCURRENT_STREAMS of a server: the streams a client may open at once (100).
- **H2.H2Settings** · [`export last stream_window: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L711)
  SETTINGS_INITIAL_WINDOW_SIZE: how much the peer may send on a stream before it is read (65,535).
- **H2.H2Settings** · [`export last max_body: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L713)
  The largest request body a server buffers per stream (1 MiB); past it the stream is reset.
- **H2.H2Settings** · [`export last connection_buffer: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L721)
  The most body octets a connection buffers and has not handed on, over all its streams: 8 MiB by default; in the four-value form, four times `max_body` or `stream_window` × `max_streams`, whichever is more (at least 65,535). It is at most `MaxConnectionBuffer`, never less than `max_body`, so that one whole request always fits, and never less than `stream_window` × `max_streams`, so that the windows granted at once fit; a server's body limit is therefore at most 64 MiB. DATA that would pass it resets its stream: with REFUSED_STREAM on a server, before the handler runs, so the client may retry; with CANCEL on a client.
- **H2.H2Settings** · [`export last preface_timeout: duration.Duration`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L726)
  How long a server waits for the client's preface and first SETTINGS as a whole (10 seconds by default), so a client that sends nothing, or trickles its preface, gives its connection up. Without the clock it bounds each read, and the preface may take at most 16 reads. Since 0.3.1.
- **H2.H2Settings** · [`export last idle_timeout: duration.Duration`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L736)
  How long a connection may stay idle once the preface is done (5 minutes by default), on a `TcpTransport` or a `TlsStream`: the time counts from when the connection last had no stream open and only while it has none, as grpc-go's MaxConnectionIdle, so PINGs and SETTINGS do not reset it. Past it a server ends the connection with GOAWAY NO_ERROR, and a client's read fails with TimedOut. Without the clock it bounds each read made while no stream is open, and 64 such reads in a row end the connection. Zero waits without limit, which only an explicit `with_timeouts` sets. While streams are open the three stall timeouts below bound the reads instead, and a stream's own read timeout or deadline bounds the reads made for it. Since 0.3.1.
- **H2.H2Settings** · [`export last request_head_timeout: duration.Duration`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L742)
  How long the peer may take to finish a header block it began without END_HEADERS (10 seconds by default), counted from the first read after its HEADERS. The block holds the HPACK state, so past it the connection ends: a server's with GOAWAY NO_ERROR, the stream not processed, and a client's read fails with TimedOut. Zero waits without limit. Since 0.3.1.
- **H2.H2Settings** · [`export last body_idle_timeout: duration.Duration`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L749)
  How long a server waits for more of a request body it buffers for a handler (one minute by default): counted from the stream's opening or its last DATA with content, for each stream whose body has not ended, whose window lets the client send, and that is not queued behind a running handler. Past it the stream is reset with CANCEL and fails with `StalledCode`, and the connection goes on. `NoTimeout` waits without limit; zero is not a setting. Since 0.3.1.
- **H2.H2Settings** · [`export last stream_idle_timeout: duration.Duration`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L756)
  The same for a `serve_streams` stream (five minutes by default), counted from its opening or its last DATA with content in either direction, since a server that is sending is not idle. A stream whose handler set a read timeout or a deadline is left to those. A bidirectional stream that may stay quiet longer must raise this, send heartbeats, or set its own read timeout. `NoTimeout` waits without limit; zero is not a setting. Since 0.3.1.
- **H2.H2Settings** · [`export last window_stall_timeout: duration.Duration`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L762)
  How long `send` waits for the WINDOW_UPDATE it needs (one minute by default), counted from when it blocked or the last WINDOW_UPDATE that raised the window it waited for, on a client and a server. Past it the stream is reset with CANCEL and fails with `StalledCode`, and the connection goes on. Zero waits without limit. Since 0.3.1.
- **H2.H2Settings** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L765)
  The defaults.
- **H2.H2Settings** · [`export const with_timeouts = func(preface: duration.Duration, idle: duration.Duration) -> H2Settings`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L872)
  These settings with the preface and idle timeouts given; zero `idle` waits without limit. Tagged `.NoDiscard`. Since 0.3.1.
- **H2.H2Settings** · [`export const with_stall_timeouts = func(head: duration.Duration, body_idle: duration.Duration, stall: duration.Duration) -> H2Settings`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L880)
  These settings with the request-head, body-idle and window-stall timeouts given; a zero head or stall timeout waits without limit, `NoTimeout` is the body-idle timeout's no limit, and a negative timeout or a zero body-idle one traps with "invalid argument: h2 settings". Tagged `.NoDiscard`. Since 0.3.1.
- **H2.H2Settings** · [`export const with_idle_bodies = func(buffered: duration.Duration, streams: duration.Duration) -> H2Settings`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L888)
  These settings with the body-idle timeouts of buffered request bodies and of `serve_streams` streams given; `NoTimeout` waits without limit, and zero or a negative one traps with "invalid argument: h2 settings". Tagged `.NoDiscard`. Since 0.3.1.
- **H2.H2Settings** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L893)
  The fields by name.
- **H2** · [`export const MaxConnectionBuffer: int = 67108864`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L933)
  The hard cap of `H2Settings.connection_buffer`, 64 MiB. Since 0.3.1.
- **H2** · [`export const MaxHeaderListLimit: int = 65536`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L937)
  The documented hard cap of `H2Settings.header_list_limit`, 64 KiB. Since 0.3.1.
- **H2** · [`export const TcpTransport = class implements Transport<List<uint8>, List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L941)
  A `Transport` of bytes over a `TcpStream`, for `client_over` and `serve_connection`. Tagged `.NotThreadSafe`. Since 0.3.1.
- **H2.TcpTransport** · [`export last stream: tcp.TcpStream`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L943)
  The stream.
- **H2.TcpTransport** · [`export const init = func(connection: tcp.TcpStream)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L946)
  Wraps `connection`; closing the transport closes it.
- **H2.TcpTransport** · [`export const receive = func -> Result<List<uint8>?>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L951)
  Up to 16,384 bytes, or `None` once the peer closed its side.
- **H2.TcpTransport** · [`export const send = func(data: List<uint8>) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L959)
  Writes every byte.
- **H2.TcpTransport** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L962)
  Closes the stream.
- **H2.TcpTransport** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L965)
  "TcpTransport(STREAM)".
- **H2** · [`export const StreamEvent = enum ( Fields(List<(string, string)>), Data(List<uint8>), Trailers(List<(string, string)>), End )`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L971)
  What `H2Stream.next` returns: the response's header fields, a piece of its body, its trailers, or its end. Since 0.3.1.
- **H2** · [`export const H2Stream = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L978)
  One request stream of an `H2Client`, sent and read in parts. Tagged `.NotThreadSafe`. Since 0.3.1.
- **H2.H2Stream** · [`export const init = func(seal: Seal, owner: session.Session, opened: session.Stream)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L988)
  Created by `H2Client.open_stream`.
- **H2.H2Stream** · [`export const id = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1000)
  The stream identifier.
- **H2.H2Stream** · [`export const set_read_timeout = func(timeout: duration.Duration)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1009)
  Makes each read that `next` and `send` do for this stream wait at most `timeout`, on a connection over a `TcpTransport` or a `TlsStream`; other transports keep their own waits. A read that times out fails with an Io error of kind TimedOut and leaves the connection usable. Zero restores the transport's own read timeout: a TCP stream's when it is not zero (otherwise reads wait without limit), a TLS stream's, whose zero is its 30-second default; the transport's timeout is put back after each read. A negative timeout traps with "invalid argument: negative timeout". Since 0.3.1.
- **H2.H2Stream** · [`export const set_deadline = func(budget: duration.Duration)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1021)
  Ends the waits that `next` and `send` make for this stream `budget` from now, on the monotonic clock, as one deadline for the whole exchange: each read waits at most what is left of it, a write over a `TcpTransport` or a `TlsStream` too, and once it has passed `next` and `send` fail at once with an Io error of kind TimedOut, before any wait, leaving the connection usable. A write that the deadline ends closes the connection, as any failed write does. Data already received is still returned. Without the clock it bounds each read by `budget` instead, as `set_read_timeout`. A negative budget traps with "invalid argument: negative timeout". Since 0.3.1.
- **H2.H2Stream** · [`export const send = func(data: List<uint8>, end_stream: bool) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1030)
  Sends `data`, ending the request when `end_stream`; waits for flow control as needed. Tagged `.NoDiscard`.
- **H2.H2Stream** · [`export const next = func -> Result<StreamEvent>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1042)
  The next event of the response. Reading pumps the connection, so frames of the connection's other streams are processed too. After `End` every call returns `End`; a reset stream fails with `http.h2_reset`, a stream the server will not process with `http.NotProcessed`. Tagged `.NoDiscard`.
- **H2.H2Stream** · [`export const cancel = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1079)
  Resets the stream with CANCEL. The peer's late frames on it are discarded, so the connection's other streams go on.
- **H2.H2Stream** · [`export const reset_code = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1086)
  The error code of the server's RST_STREAM on the stream (RFC 9113 section 7), or -1 when it sent none. A code of 2^31 or more, which no specification defines, reads as INTERNAL_ERROR (2). Since 0.3.1.
- **H2.H2Stream** · [`export const response_complete = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1089)
  Whether the whole response arrived and the stream did not fail.
- **H2.H2Stream** · [`export const abandon = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1092)
  Gives the stream up after an error of this end: resets it while it is open, and drops it.
- **H2.H2Stream** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1101)
  "H2Stream(ID)".
- **H2** · [`export const H2StreamTransport = class implements Transport<List<uint8>, List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1108)
  A byte `Transport` over one `H2Stream` whose response has started: received DATA, then `None` at the end; `send` writes DATA, and `close` ends this end's side. Extended CONNECT tunnels, such as `ExtendedConnect.connect_http2`'s WebSocket, run over it. Tagged `.NotThreadSafe`. Since 0.3.1.
- **H2.H2StreamTransport** · [`export last stream: H2Stream`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1110)
  The stream.
- **H2.H2StreamTransport** · [`export const init = func(opened: H2Stream)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1116)
  Wraps `opened`.
- **H2.H2StreamTransport** · [`export const receive = func -> Result<List<uint8>?>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1127)
  The next received DATA, or `None` once the peer ended the stream; fields and trailers are skipped.
- **H2.H2StreamTransport** · [`export const send = func(data: List<uint8>) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1142)
  Sends `data` as DATA.
- **H2.H2StreamTransport** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1146)
  Ends this end's side with an empty END_STREAM, and closes the connection when the transport owns it. Closing again does nothing.
- **H2.H2StreamTransport** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1165)
  "H2StreamTransport(STREAM)".
- **H2** · [`export const H2Client = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1171)
  An HTTP/2 client connection, task-local. Its requests may run one after another, or as several `H2Stream`s at once read in any order. Tagged `.NotThreadSafe`. Since 0.3.1.
- **H2.H2Client** · [`export last authority: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1174)
  The authority requests name when they carry no `host` field.
- **H2.H2Client** · [`export last scheme: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1176)
  "https" or "http".
- **H2.H2Client** · [`export const init = func(seal: Seal, opened: session.Session, target: string, uri_scheme: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1179)
  Created by `connect_client`, `connect_cleartext` or `client_over`.
- **H2.H2Client** · [`export const await_settings = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1188)
  Reads frames until the server's first SETTINGS has arrived. A client may send before that, but its limits, and whether extended CONNECT is allowed, are known only after. Tagged `.NoDiscard`.
- **H2.H2Client** · [`export const extended_connect = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1199)
  Whether the server allows extended CONNECT (SETTINGS_ENABLE_CONNECT_PROTOCOL, RFC 8441 section 3), as far as its SETTINGS arrived.
- **H2.H2Client** · [`export const open_stream = func(fields: List<(string, string)>, end_stream: bool, max_body: int) -> Result<H2Stream>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1204)
  Opens a stream with `fields`, pseudo-fields first, all lowercase; it ends the request when `end_stream`. The response body is limited to `max_body` octets. Tagged `.NoDiscard`.
- **H2.H2Client** · [`export const open_streaming = func(fields: List<(string, string)>, end_stream: bool) -> Result<H2Stream>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1222)
  Opens a stream whose response is read as it arrives, for a streaming call: its body has no total limit, and its window comes back only as `H2Stream.next` takes its data, so at most one stream window of it is buffered. Otherwise as `open_stream`. Tagged `.NoDiscard`. Since 0.3.1.
- **H2.H2Client** · [`export const exchange = func(request: messages.HttpRequest<List<uint8>>, max_body: int) -> Result<messages.HttpResponse<List<uint8>>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1266)
  Sends `request` and reads its whole response, whose body may be at most `max_body` octets. The request's `host` field, or the client's authority, becomes `:authority`; fields an HTTP/2 message cannot carry (`connection`, `keep-alive`, `proxy-connection`, `transfer-encoding`, `upgrade`, and `te` other than `trailers`) are left out. Informational responses are skipped. Response fields that `Headers` cannot hold fail with `PROTOCOL_ERROR`; a body past `max_body` with `http.body_limit`. Each read waits at most the transport's own read timeout: a TCP stream's when it is not zero (otherwise without limit), a TLS stream's, whose zero is its 30-second default. The form with `timeout` bounds the whole exchange. Tagged `.NoDiscard`.
- **H2.H2Client** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1356)
  Sends GOAWAY, ends this end's writing side, reads and discards what the server still sends until it closes too, for at most `connection_buffer` octets and one second (64 reads without the clock), then closes the connection. The GOAWAY write itself is bounded by the transport's own write timeout: over TLS the stream's, 30 seconds by default; over h2c the `TcpStream`'s, none unless the program set one. So frames left unread, such as a RST_STREAM after a complete answer, do not make this end's system reset the connection under the server. Closing again does nothing. Tagged `.NoDiscard`.
- **H2.H2Client** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1365)
  "H2Client(SCHEME://AUTHORITY)".
- **H2** · [`export const H2Transport = class implements http.Transport`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1374)
  An `Http.Transport` over one `H2Client`, so that `Http.Client` runs over HTTP/2. It sends each request on a new stream of the connection; a request for another origin than the connection's fails with the Custom error `h2.authority`. A request's deadline, when it has one, bounds its exchange, and each read waits at most the connection transport's own read timeout, as `H2Client.exchange` says. Response bodies are limited to `max_body` octets. Tagged `.NotThreadSafe`. Since 0.3.1.
- **H2.H2Transport** · [`export last client: H2Client`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1376)
  The connection.
- **H2.H2Transport** · [`export last max_body: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1378)
  The largest response body accepted.
- **H2.H2Transport** · [`export const init = func(connection: H2Client, limit: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1381)
  A transport over `connection`.
- **H2.H2Transport** · [`export const fetch = func(request: http.ClientRequest) -> Result<http.Response>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1388)
  Sends `request` on a new stream and returns its response. Tagged `.NoDiscard`.
- **H2.H2Transport** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1410)
  "H2Transport(CLIENT)".
- **H2** · [`export let client_over = func(transport: Transport<List<uint8>, List<uint8>>, authority: string, scheme: string, settings: H2Settings) -> Result<H2Client>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1416)
  A client connection over `transport`, already connected to `authority` with prior knowledge of HTTP/2: it sends the preface and SETTINGS. `scheme` is "http" or "https". Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export let connect_cleartext = func(host: string, port: int, timeout: duration.Duration, settings: H2Settings) -> Result<H2Client>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1429)
  An h2c client connection to `host` and `port` with prior knowledge (RFC 9113 section 3.3), within `timeout` for the TCP connect. Needs the net capability. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export let connect_client = func(authority: string, settings: H2Settings) -> Result<H2Client>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1497)
  A TLS client connection to `authority` with ALPN h2 and system trust, within a thirty-second handshake. The TLS stream's waits let other tasks run. Needs the net and clock capabilities. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export let connect_client_with = func(authority: string, settings: H2Settings, config: tls_config.TlsConfig) -> Result<H2Client>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1507)
  As `connect_client`, with explicit trust and credentials. `config` must be a client configuration offering exactly h2, with a positive handshake timeout. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export let serve_connection = func(transport: Transport<List<uint8>, List<uint8>>, handler: func(messages.HttpRequest<List<uint8>>) -> Result<messages.HttpResponse<List<uint8>>>, settings: H2Settings) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L1553)
  Serves one HTTP/2 connection over `transport`: reads the client's preface, then answers each request with `handler`, one at a time in stream order, until the client closes the connection. A handler `Err` is answered with 500 and an empty body. A request whose header list is over the limit is answered with 431; one whose fields `Headers` cannot hold, or whose method is not a token, with 400; a body past `settings.max_body` resets the stream. A response's trailers, when it has any, follow its body. Returns `Ok` when the client closes the connection, and the connection error otherwise. A client that sent GOAWAY has closed the connection, even when its system then resets the connection under this end's late frames, on a write or on the next read; a reset that follows neither a GOAWAY nor the end of the client's data ends serving with the transport's error. On Windows, a reset discards the client's frames this end has not read yet, so a GOAWAY not yet read when the reset arrives is lost, and serving ends with the reset's error. Tagged `.NoDiscard`. Since 0.3.1.
- **H2** · [`export const H2ServerStream = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2247)
  The server's side of one stream of `serve_streams`, handed to the handler once the request's header fields arrived: the request body is read as it arrives, and the response is sent in parts. Tagged `.NotThreadSafe`. Since 0.3.1.
- **H2.H2ServerStream** · [`export const init = func(seal: Seal, owner: session.Session, opened: session.Stream)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2254)
  Created by `serve_streams`.
- **H2.H2ServerStream** · [`export const id = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2260)
  The stream identifier.
- **H2.H2ServerStream** · [`export const fields = func -> List<(string, string)>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2263)
  The request's header fields as received, pseudo-fields first, names lowercase.
- **H2.H2ServerStream** · [`export const set_read_timeout = func(timeout: duration.Duration)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2267)
  As `H2Stream.set_read_timeout`, for the reads that `receive` and the sends do. While a read timeout or a deadline is set, the connection's body-idle timeout leaves the stream to them.
- **H2.H2ServerStream** · [`export const set_deadline = func(budget: duration.Duration)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2275)
  As `H2Stream.set_deadline`, for `receive`, `send`, `send_headers` and `send_trailers`: once the deadline has passed each fails at once with an Io error of kind TimedOut. Since 0.3.1.
- **H2.H2ServerStream** · [`export const clear_deadline = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2286)
  Removes the deadline and the read timeout, so that the answer to a call whose deadline passed (its status) can still be sent. Since 0.3.1.
- **H2.H2ServerStream** · [`export const receive = func -> Result<List<uint8>?>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2296)
  The next piece of the request body, or `None` once the request ended; trailers are skipped. Reading pumps the connection, so frames of its other streams are buffered within their windows. A stream the client reset fails with `http.h2_reset`. Tagged `.NoDiscard`.
- **H2.H2ServerStream** · [`export const request_ended = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2321)
  Whether the client ended the request.
- **H2.H2ServerStream** · [`export const reset_by_client = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2324)
  Whether the client reset the stream.
- **H2.H2ServerStream** · [`export const send_headers = func(fields: List<(string, string)>, end_stream: bool) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2329)
  Sends the response's header fields, `:status` first, names lowercase; ends the stream when `end_stream`. Tagged `.NoDiscard`.
- **H2.H2ServerStream** · [`export const send = func(data: List<uint8>, end_stream: bool) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2342)
  Sends `data` as DATA, ending the stream when `end_stream`; waits for flow control as needed. Tagged `.NoDiscard`.
- **H2.H2ServerStream** · [`export const send_trailers = func(fields: List<(string, string)>) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2352)
  Sends the trailer fields, which end the stream. Tagged `.NoDiscard`.
- **H2.H2ServerStream** · [`export const cancel = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2355)
  Resets the stream with CANCEL; the client's late frames on it are discarded.
- **H2.H2ServerStream** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2360)
  "H2ServerStream(ID)".
- **H2** · [`export let serve_streams = func(transport: Transport<List<uint8>, List<uint8>>, handler: func(H2ServerStream) -> Result<Unit>, settings: H2Settings) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/http/h2.nra#L2389)
  Serves one HTTP/2 connection over `transport` stream by stream, for calls that stream: reads the client's preface, then hands each request to `handler` as an `H2ServerStream` as soon as its header fields arrive, one at a time in stream order, until the client closes the connection. The handler reads the request body as it arrives and sends the response in parts. A request body has no total limit; each stream buffers at most its window (`settings.stream_window`), and a request waiting behind the running handler at most its initial window, which it gets no more of until its handler starts, so the waiting ones never fill the connection buffer. Handlers run one at a time, so a long stream starves the connection's other calls until it ends, not merely delays them (head-of-line blocking, a limit of 0.3.1; open one connection per concurrent call). So a client that sends, from the task that holds a live call waiting for it, a request body longer than the stream window stalls until a read timeout passes: the queued request gets no window until the live call ends. The client's preface and first SETTINGS must arrive within `settings.preface_timeout`, a connection with no stream open may stay idle for `settings.idle_timeout`, and a header block must end within `settings.request_head_timeout`; past one of these the connection ends with GOAWAY NO_ERROR, as an orderly close. A live stream on which no DATA moves either way for `settings.stream_idle_timeout` (5 minutes by default), unless its handler set a read timeout or a deadline, or whose response waits `settings.window_stall_timeout` for window, is reset with CANCEL: a call that may stay quiet longer raises that timeout, sends heartbeats, or sets its own read timeout. When the handler returns, a response it did not end is reset with INTERNAL_ERROR, and a request it did not read to its end with NO_ERROR (RFC 9113 section 8.1). A handler `Err` resets the stream, unless the connection failed, which ends serving. A request whose header list is over the limit is answered with 431. Returns `Ok` when the client closes the connection, and the connection error otherwise. A client that sent GOAWAY has closed the connection, even when its system then resets the connection under this end's late frames, which this end may meet on a write or on its next read. A reset that follows neither a GOAWAY nor the end of the client's data ends serving with the transport's error, unless a handler met it and did not return it. On Windows, a reset discards the client's frames this end has not read yet, so a GOAWAY not yet read when the reset arrives is lost, and serving ends with the reset's error. Tagged `.NoDiscard`. Since 0.3.1.
<!-- END SOURCE API -->

## Detailed contracts

Connections use verified TLS with ALPN `h2` and expose raw frame writes. HPACK is stateless between calls and requires a build with nghttp2. [Native host services](NVM#http-client-services)
