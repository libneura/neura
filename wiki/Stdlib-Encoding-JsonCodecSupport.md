# `Std.Encoding.JsonCodecSupport`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [JSON](Stdlib-Encoding-Json)

Import this module as `Std.Encoding.JsonCodecSupport` for the primitive conversions used by codecs derived from `Json.Codec<T>`.

## Detailed contracts

- `parse` accepts at most 16,777,216 UTF-8 bytes. It preserves object member order and every occurrence of repeated names so the codec can apply its schema. Syntax, offsets, and the nesting limit follow `Json.parse`. An oversized input returns `json.codec.too_large` at `$` before parsing.
- The integer decoders require JSON number text in integer form and check the destination type's bounds. The encoders return exact decimal number text, including `uint64` values above the signed range.
- The float decoders round once to the destination format, ties to even. The encoders use that format's shortest round-trip text. Encoding NaN or an infinity and decoding a number that rounds to an infinity return `json.codec.not_finite`.
- Primitive conversions return `json.codec.type` if the JSON kind differs from the expected kind. A malformed numeric lexeme or an integer outside the required form or bounds returns `json.codec.range`. Each custom error message begins with the supplied path.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **JsonCodecSupport** · [`export let parse = func(text: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L24)
  Parses codec input with a 16 MiB bound and retains repeated member names in order. Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_bool = func(value: bool, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L55)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_bool = func(value: json.JsonValue, path: string) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L58)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_string = func(value: string, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L64)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_string = func(value: json.JsonValue, path: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L67)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_char = func(value: char, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L74)
  Encodes a `char` as a JSON string of that one character. Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`. Since 0.3.1.
- **JsonCodecSupport** · [`export let decode_char = func(value: json.JsonValue, path: string) -> Result<char>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L79)
  Decodes a JSON string that holds exactly one Unicode scalar value; any other value is a `json.codec.type` error. Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`. Since 0.3.1.
- **JsonCodecSupport** · [`export let encode_int8 = func(value: int8, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L92)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_int8 = func(value: json.JsonValue, path: string) -> Result<int8>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L95)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_int16 = func(value: int16, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L101)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_int16 = func(value: json.JsonValue, path: string) -> Result<int16>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L104)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_int32 = func(value: int32, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L110)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_int32 = func(value: json.JsonValue, path: string) -> Result<int32>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L113)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_int64 = func(value: int64, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L119)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_int64 = func(value: json.JsonValue, path: string) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L122)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_uint8 = func(value: uint8, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L128)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_uint8 = func(value: json.JsonValue, path: string) -> Result<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L131)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_uint16 = func(value: uint16, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L137)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_uint16 = func(value: json.JsonValue, path: string) -> Result<uint16>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L140)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_uint32 = func(value: uint32, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L146)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_uint32 = func(value: json.JsonValue, path: string) -> Result<uint32>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L149)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_uint64 = func(value: uint64, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L155)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_uint64 = func(value: json.JsonValue, path: string) -> Result<uint64>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L158)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_float16 = func(value: float16, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L164)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_float16 = func(value: json.JsonValue, path: string) -> Result<float16>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L170)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_bfloat16 = func(value: bfloat16, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L178)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_bfloat16 = func(value: json.JsonValue, path: string) -> Result<bfloat16>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L184)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_float32 = func(value: float32, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L192)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_float32 = func(value: json.JsonValue, path: string) -> Result<float32>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L198)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let encode_float64 = func(value: float64, path: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L206)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **JsonCodecSupport** · [`export let decode_float64 = func(value: json.JsonValue, path: string) -> Result<float64>`](https://github.com/libneura/neura/blob/main/stdlib/std/encoding/json-codec-support.nra#L212)
  Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
<!-- END SOURCE API -->
