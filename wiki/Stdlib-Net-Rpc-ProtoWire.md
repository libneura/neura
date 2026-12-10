# `Std.Net.Rpc.ProtoWire`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.ProtoWire`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.ProtoWire`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **ProtoWire** · [`export const Varint: int = 0`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L22)
  Wire type 0: a base-128 varint.
- **ProtoWire** · [`export const Fixed64: int = 1`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L24)
  Wire type 1: 8 little-endian bytes.
- **ProtoWire** · [`export const LengthDelimited: int = 2`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L26)
  Wire type 2: a varint length and that many bytes.
- **ProtoWire** · [`export const StartGroup: int = 3`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L28)
  Wire type 3: start of a group (deprecated; rejected by the reader).
- **ProtoWire** · [`export const EndGroup: int = 4`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L30)
  Wire type 4: end of a group (deprecated; rejected by the reader).
- **ProtoWire** · [`export const Fixed32: int = 5`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L32)
  Wire type 5: 4 little-endian bytes.
- **ProtoWire** · [`export const MaxFieldNumber: int = 536870911`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L34)
  The largest field number (2^29 - 1).
- **ProtoWire** · [`export const MaxVarintBytes: int = 10`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L36)
  The longest varint in bytes.
- **ProtoWire** · [`export let append_varint = func(out: uint8[list], value: uint64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L46)
  Appends the varint encoding of `value` to `out`.
- **ProtoWire** · [`export let varint = func(value: uint64) -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L57)
  The varint encoding of `value`. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let varint_size = func(value: uint64) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L65)
  The number of bytes the varint encoding of `value` takes. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let int64_bits = func(value: int64) -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L77)
  The two's-complement bit pattern of `value`. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let bits_int64 = func(bits: uint64) -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L84)
  The `int64` whose two's-complement bit pattern is `bits`. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let low_int32 = func(bits: uint64) -> int32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L91)
  The `int32` held in the low 32 bits of `bits`, as protobuf reads an `int32` field. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let zigzag64 = func(value: int64) -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L99)
  The zigzag encoding of a 64-bit signed value: 0, -1, 1, -2 become 0, 1, 2, 3. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let unzigzag64 = func(encoded: uint64) -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L106)
  The 64-bit signed value of a zigzag encoding. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let zigzag32 = func(value: int32) -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L113)
  The zigzag encoding of a 32-bit signed value. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let unzigzag32 = func(encoded: uint32) -> int32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L117)
  The 32-bit signed value of a zigzag encoding. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let tag = func(field: int, wire_type: int) -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L122)
  The tag of field `field` with wire type `wire_type`. A field outside 1 to 536870911 traps with "invalid argument: field number"; a wire type outside 0 to 5 traps with "invalid argument: wire type". Tagged `.NoDiscard`.
- **ProtoWire** · [`export const ProtoWriter = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L134)
  Builds one protobuf message by appending fields. Tagged `.NotThreadSafe`.
- **ProtoWire.ProtoWriter** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L139)
  An empty writer.
- **ProtoWire.ProtoWriter** · [`export const to_bytes = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L144)
  The bytes written so far (the writer's own list). Tagged `.NoDiscard`.
- **ProtoWire.ProtoWriter** · [`export const size = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L148)
  The number of bytes written. Tagged `.NoDiscard`.
- **ProtoWire.ProtoWriter** · [`export const write_tag = func(field: int, wire_type: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L151)
  Writes a tag.
- **ProtoWire.ProtoWriter** · [`export const write_uint64 = func(field: int, value: uint64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L156)
  Writes a varint field holding `value` (`uint64`, or `uint32` widened).
- **ProtoWire.ProtoWriter** · [`export const write_uint32 = func(field: int, value: uint32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L162)
  Writes a `uint32` field.
- **ProtoWire.ProtoWriter** · [`export const write_int64 = func(field: int, value: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L165)
  Writes an `int64` field; a negative value takes 10 bytes.
- **ProtoWire.ProtoWriter** · [`export const write_int32 = func(field: int, value: int32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L168)
  Writes an `int32` field; a negative value is sign-extended to 10 bytes.
- **ProtoWire.ProtoWriter** · [`export const write_sint64 = func(field: int, value: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L171)
  Writes a `sint64` field (zigzag).
- **ProtoWire.ProtoWriter** · [`export const write_sint32 = func(field: int, value: int32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L174)
  Writes a `sint32` field (zigzag).
- **ProtoWire.ProtoWriter** · [`export const write_bool = func(field: int, value: bool)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L177)
  Writes a `bool` field as 0 or 1.
- **ProtoWire.ProtoWriter** · [`export const write_enum = func(field: int, value: int32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L180)
  Writes an enum field by its number.
- **ProtoWire.ProtoWriter** · [`export const write_fixed32 = func(field: int, value: uint32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L183)
  Writes a `fixed32` field.
- **ProtoWire.ProtoWriter** · [`export const write_fixed64 = func(field: int, value: uint64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L189)
  Writes a `fixed64` field.
- **ProtoWire.ProtoWriter** · [`export const write_sfixed32 = func(field: int, value: int32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L195)
  Writes an `sfixed32` field.
- **ProtoWire.ProtoWriter** · [`export const write_sfixed64 = func(field: int, value: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L199)
  Writes an `sfixed64` field.
- **ProtoWire.ProtoWriter** · [`export const write_float = func(field: int, value: float32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L202)
  Writes a `float` field (IEEE 754 binary32).
- **ProtoWire.ProtoWriter** · [`export const write_double = func(field: int, value: float64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L205)
  Writes a `double` field (IEEE 754 binary64).
- **ProtoWire.ProtoWriter** · [`export const write_bytes = func(field: int, value: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L208)
  Writes a length-delimited `bytes` field.
- **ProtoWire.ProtoWriter** · [`export const write_string = func(field: int, value: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L217)
  Writes a `string` field as its UTF-8 bytes.
- **ProtoWire.ProtoWriter** · [`export const write_message = func(field: int, message: ProtoWriter)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L226)
  Writes an embedded message field from another writer's bytes.
- **ProtoWire.ProtoWriter** · [`export const write_packed_uint64 = func(field: int, values: uint64[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L229)
  Writes a packed repeated varint field (`repeated uint64 [packed = true]`).
- **ProtoWire.ProtoWriter** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L238)
  The number of bytes written.
- **ProtoWire** · [`export const FieldKey = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L249)
  A field's number and wire type, as read from its tag.
- **ProtoWire.FieldKey** · [`export last field: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L251)
  The field number, 1 to 536870911.
- **ProtoWire.FieldKey** · [`export last wire_type: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L253)
  The wire type, 0, 1, 2 or 5.
- **ProtoWire.FieldKey** · [`export const init = func(number: int, kind: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L256)
  A key with both parts.
- **ProtoWire.FieldKey** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L262)
  Equal when the number and wire type are.
- **ProtoWire.FieldKey** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L270)
  Combines the number and wire type.
- **ProtoWire.FieldKey** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L274)
  `field N, wire type W`.
- **ProtoWire** · [`export const DefaultMaxNesting: int = 100`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L280)
  How deep `read_message` follows embedded messages unless a reader is made with another limit. Since 0.3.1.
- **ProtoWire** · [`export const ProtoReader = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L287)
  Reads the fields of one protobuf message in order. Call `has_next`, then `read_key`, then the reader that fits the key's wire type, or `skip` for a field the program does not know. Offsets in errors are relative to the start of the bytes given to `of`. Tagged `.NotThreadSafe`.
- **ProtoWire.ProtoReader** · [`export last depth: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L296)
  How many embedded messages enclose this reader's range. Since 0.3.1.
- **ProtoWire.ProtoReader** · [`export last max_nesting: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L299)
  How deep `read_message` may go. Since 0.3.1.
- **ProtoWire.ProtoReader** · [`export const init = func(bytes: uint8[list], start: int, stop: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L303)
  A reader over `data[start, stop)` that follows embedded messages `DefaultMaxNesting` deep; a range outside the list traps with "invalid argument: range".
- **ProtoWire.ProtoReader** · [`export const has_next = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L345)
  Whether bytes remain. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const position = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L349)
  The offset of the next unread byte. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_key = func -> Result<FieldKey>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L353)
  Reads a tag and checks its field number and wire type. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_varint = func -> Result<uint64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L370)
  Reads a varint of at most 10 bytes whose value fits 64 bits. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_uint64 = func -> Result<uint64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L393)
  Reads a `uint64` varint. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_uint32 = func -> Result<uint32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L397)
  Reads a `uint32` varint (the low 32 bits, as protobuf parsers do). Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_int64 = func -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L401)
  Reads an `int64` varint. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_int32 = func -> Result<int32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L405)
  Reads an `int32` varint (the low 32 bits as a signed value). Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_sint64 = func -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L409)
  Reads a `sint64` (zigzag) varint. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_sint32 = func -> Result<int32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L413)
  Reads a `sint32` (zigzag) varint. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_bool = func -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L418)
  Reads a `bool`: any nonzero varint is true. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_fixed32 = func -> Result<uint32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L422)
  Reads a `fixed32`. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_fixed64 = func -> Result<uint64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L426)
  Reads a `fixed64`. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_sfixed32 = func -> Result<int32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L430)
  Reads an `sfixed32`. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_sfixed64 = func -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L434)
  Reads an `sfixed64`. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_float = func -> Result<float32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L438)
  Reads a `float`. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_double = func -> Result<float64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L442)
  Reads a `double`. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_bytes = func -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L446)
  Reads a length-delimited field's bytes. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_string = func -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L457)
  Reads a length-delimited field as UTF-8 text; invalid UTF-8 is an Encoding error. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_message = func -> Result<ProtoReader>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L470)
  A reader over an embedded message field, without copying its bytes. A message deeper than `max_nesting` is a Parse error of kind `OutOfRange`. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const read_packed_uint64 = func -> Result<uint64[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L482)
  Reads a packed repeated varint field. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export const skip = func(wire_type: int) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L493)
  Skips the value of a field with wire type `wire_type`. Tagged `.NoDiscard`.
- **ProtoWire.ProtoReader** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L509)
  The position and the end.
- **ProtoWire** · [`export let reader = func(bytes: uint8[list]) -> ProtoReader`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L543)
  A reader over all of `bytes`. Tagged `.NoDiscard`.
- **ProtoWire** · [`export let writer = func -> ProtoWriter`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/proto-wire.nra#L547)
  A new empty writer. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
