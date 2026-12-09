# `Std.Net.Rpc.CapnProtoWire`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.CapnProtoWire`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.CapnProtoWire`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **CapnProtoWire** · [`export const MaxDepth: int = 64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L33)
  The deepest nesting a reader follows.
- **CapnProtoWire** · [`export const DefaultTraversalWords: int64 = 8388608`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L35)
  The words a reader visits at most, by default: 8 Mi (64 MiB).
- **CapnProtoWire** · [`export const MaxSegments: int = 512`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L37)
  The most segments a framed message may have.
- **CapnProtoWire** · [`export const CapnpBuilder = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L41)
  Builds one single-segment message. Tagged `.NotThreadSafe`.
- **CapnProtoWire.CapnpBuilder** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L46)
  An empty message with its root pointer word.
- **CapnProtoWire.CapnpBuilder** · [`export const init_root = func(data_words: int, pointer_count: int) -> CapnpStructBuilder`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L52)
  The root struct, with `data_words` words of data and `pointer_count` pointers. Setting the root again traps with "invalid argument: root".
- **CapnProtoWire.CapnpBuilder** · [`export const to_bytes = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L61)
  The message framed for a stream: the segment table and the segment. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpBuilder** · [`export const to_segment = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L73)
  The segment alone, without the table (the form of Cap'n Proto's `flat` test data). Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpBuilder** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L82)
  `CapnpBuilder(N words)`.
- **CapnProtoWire** · [`export const CapnpStructBuilder = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L88)
  One struct of a message being built. Tagged `.NotThreadSafe`.
- **CapnProtoWire.CapnpStructBuilder** · [`export last data_words: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L94)
  The data section's size in words.
- **CapnProtoWire.CapnpStructBuilder** · [`export last pointer_count: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L96)
  The pointer section's size.
- **CapnProtoWire.CapnpStructBuilder** · [`export const init = func(owner: uint8[list], first: int, words: int, pointers: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L99)
  Use a builder's `init_root` or `init_struct`; the positions come from the message.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_bool = func(bit: int, value: bool, default_value: bool)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L107)
  Sets the `Bool` at data bit `bit`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_int8 = func(offset: int, value: int8, default_value: int8)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L118)
  Sets the `Int8` at byte `offset`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_uint8 = func(offset: int, value: uint8, default_value: uint8)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L122)
  Sets the `UInt8` at byte `offset`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_int16 = func(offset: int, value: int16, default_value: int16)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L126)
  Sets the `Int16` at `offset` in 16-bit units.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_uint16 = func(offset: int, value: uint16, default_value: uint16)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L130)
  Sets the `UInt16` (or an enum) at `offset` in 16-bit units.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_int32 = func(offset: int, value: int32, default_value: int32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L134)
  Sets the `Int32` at `offset` in 32-bit units.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_uint32 = func(offset: int, value: uint32, default_value: uint32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L138)
  Sets the `UInt32` at `offset` in 32-bit units.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_int64 = func(offset: int, value: int64, default_value: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L142)
  Sets the `Int64` at `offset` in 64-bit units.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_uint64 = func(offset: int, value: uint64, default_value: uint64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L146)
  Sets the `UInt64` at `offset` in 64-bit units.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_float32 = func(offset: int, value: float32, default_value: float32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L150)
  Sets the `Float32` at `offset` in 32-bit units; the default is XORed bit for bit.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_float64 = func(offset: int, value: float64, default_value: float64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L154)
  Sets the `Float64` at `offset` in 64-bit units.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_text = func(index: int, value: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L158)
  Sets the `Text` in pointer `index`: its UTF-8 bytes and a NUL.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_data = func(index: int, value: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L167)
  Sets the `Data` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const init_struct = func(index: int, words: int, pointers: int) -> CapnpStructBuilder`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L175)
  A new struct in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const init_struct_list = func(index: int, count: int, words: int, pointers: int) -> CapnpListBuilder`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L179)
  A new list of `count` structs in pointer `index` (a composite list with its tag word).
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_void_list = func(index: int, count: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L192)
  A list of `count` `Void` values in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_bool_list = func(index: int, values: bool[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L197)
  A `List(Bool)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_int8_list = func(index: int, values: int8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L208)
  A `List(Int8)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_uint8_list = func(index: int, values: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L217)
  A `List(UInt8)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_int16_list = func(index: int, values: int16[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L226)
  A `List(Int16)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_uint16_list = func(index: int, values: uint16[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L235)
  A `List(UInt16)` (or a list of an enum) in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_int32_list = func(index: int, values: int32[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L244)
  A `List(Int32)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_uint32_list = func(index: int, values: uint32[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L253)
  A `List(UInt32)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_int64_list = func(index: int, values: int64[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L262)
  A `List(Int64)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_uint64_list = func(index: int, values: uint64[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L271)
  A `List(UInt64)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_float32_list = func(index: int, values: float32[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L274)
  A `List(Float32)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_float64_list = func(index: int, values: float64[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L283)
  A `List(Float64)` in pointer `index`.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_text_list = func(index: int, values: string[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L292)
  A `List(Text)` in pointer `index`: the pointer list, then each text in order.
- **CapnProtoWire.CapnpStructBuilder** · [`export const set_data_list = func(index: int, values: uint8[list][list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L304)
  A `List(Data)` in pointer `index`: the pointer list, then each blob in order.
- **CapnProtoWire.CapnpStructBuilder** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L315)
  `CapnpStructBuilder(W data words, P pointers)`.
- **CapnProtoWire** · [`export const CapnpListBuilder = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L348)
  A list of structs being built. Tagged `.NotThreadSafe`.
- **CapnProtoWire.CapnpListBuilder** · [`export last length: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L354)
  The number of elements.
- **CapnProtoWire.CapnpListBuilder** · [`export const init = func(owner: uint8[list], first: int, count: int, data_words: int, pointer_count: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L361)
  Use `init_struct_list`.
- **CapnProtoWire.CapnpListBuilder** · [`export const get = func(index: int) -> CapnpStructBuilder`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L370)
  Element `index`; one outside the list traps with "invalid argument: index".
- **CapnProtoWire.CapnpListBuilder** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L378)
  `CapnpListBuilder(N structs)`.
- **CapnProtoWire** · [`export let read = func(bytes: uint8[list]) -> Result<CapnpStruct>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L383)
  The root struct of a framed message, with the default traversal limit. Tagged `.NoDiscard`.
- **CapnProtoWire** · [`export let read_with_limit = func(bytes: uint8[list], traversal_words: int64) -> Result<CapnpStruct>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L387)
  The root struct of a framed message whose reader visits at most `traversal_words` words. Tagged `.NoDiscard`.
- **CapnProtoWire** · [`export const CapnpMessage = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L424)
  A framed message being read: its segments and what is left of its traversal limit. Tagged `.NotThreadSafe`.
- **CapnProtoWire.CapnpMessage** · [`export const init = func(message: uint8[list], first_bytes: int[list], words: int[list], limit: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L435)
  Use `read`; the segments come from a checked table.
- **CapnProtoWire.CapnpMessage** · [`export const bits = func(at: int, width: int) -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L443)
  The bits of `width` bytes at byte `at` of the message, which the caller has checked.
- **CapnProtoWire.CapnpMessage** · [`export const byte = func(at: int) -> uint8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L446)
  The byte at `at`, which the caller has checked.
- **CapnProtoWire.CapnpMessage** · [`export const byte_of = func(segment: int, word: int) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L449)
  The byte offset of word `word` of segment `segment`.
- **CapnProtoWire.CapnpMessage** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L452)
  `CapnpMessage(N segments)`.
- **CapnProtoWire.CapnpMessage** · [`export const resolve = func(segment: int, word: int) -> Result<int64[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L456)
  The segment, first word and tag of what the pointer at `word` points at, after far pointers; an empty list for a null pointer.
- **CapnProtoWire.CapnpMessage** · [`export const within = func(segment: int64, target: int64, words: int64, at: int) -> Result<int>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L505)
  An object of `words` words at `target` must lie inside `segment`.
- **CapnProtoWire.CapnpMessage** · [`export const charge = func(words: int64, at: int) -> Result<int>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L514)
  Takes `words` from the traversal limit.
- **CapnProtoWire** · [`export const CapnpStruct = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L523)
  One struct of a message being read. Tagged `.NotThreadSafe`.
- **CapnProtoWire.CapnpStruct** · [`export last data_bytes: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L531)
  The data section's size in bytes.
- **CapnProtoWire.CapnpStruct** · [`export last pointer_count: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L535)
  The pointer section's size.
- **CapnProtoWire.CapnpStruct** · [`export const init = func(owner: CapnpMessage, in_segment: int, first: int, bytes: int, pointers_at: int, pointers: int, nesting: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L540)
  Use `read` or a reader; the positions come from a checked message.
- **CapnProtoWire.CapnpStruct** · [`export const bool_at = func(bit: int, default_value: bool) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L553)
  The `Bool` at data bit `bit`, or the default outside the data section. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const int8_at = func(offset: int, default_value: int8) -> int8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L563)
  The `Int8` at byte `offset`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const uint8_at = func(offset: int, default_value: uint8) -> uint8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L568)
  The `UInt8` at byte `offset`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const int16_at = func(offset: int, default_value: int16) -> int16`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L573)
  The `Int16` at `offset` in 16-bit units. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const uint16_at = func(offset: int, default_value: uint16) -> uint16`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L578)
  The `UInt16` (or an enum) at `offset` in 16-bit units. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const int32_at = func(offset: int, default_value: int32) -> int32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L583)
  The `Int32` at `offset` in 32-bit units. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const uint32_at = func(offset: int, default_value: uint32) -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L588)
  The `UInt32` at `offset` in 32-bit units. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const int64_at = func(offset: int, default_value: int64) -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L593)
  The `Int64` at `offset` in 64-bit units. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const uint64_at = func(offset: int, default_value: uint64) -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L598)
  The `UInt64` at `offset` in 64-bit units. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const float32_at = func(offset: int, default_value: float32) -> float32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L602)
  The `Float32` at `offset` in 32-bit units. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const float64_at = func(offset: int, default_value: float64) -> float64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L607)
  The `Float64` at `offset` in 64-bit units. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const text_at = func(index: int) -> Result<Optional<string>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L612)
  The `Text` in pointer `index`, or `None` when null or outside the pointer section. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const data_at = func(index: int) -> Result<Optional<uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L621)
  The `Data` in pointer `index`, or `None` when null or outside the pointer section. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const struct_at = func(index: int) -> Result<Optional<CapnpStruct>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L630)
  The struct in pointer `index`, or `None` when null or outside the pointer section. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export const list_at = func(index: int) -> Result<Optional<CapnpList>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L637)
  The list in pointer `index`, or `None` when null or outside the pointer section. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpStruct** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L643)
  `CapnpStruct(B data bytes, P pointers)`.
- **CapnProtoWire** · [`export const CapnpList = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L657)
  One list of a message being read. Tagged `.NotThreadSafe`.
- **CapnProtoWire.CapnpList** · [`export last length: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L665)
  The number of elements.
- **CapnProtoWire.CapnpList** · [`export last element_code: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L667)
  The element size code: 0 void, 1 bit, 2 to 5 one to eight bytes, 6 pointer, 7 struct.
- **CapnProtoWire.CapnpList** · [`export const init = func(owner: CapnpMessage, in_segment: int, first: int, count: int, code: int, data_words: int, pointer_count: int, nesting: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L676)
  Use a reader; the positions come from a checked message.
- **CapnProtoWire.CapnpList** · [`export const bool_at = func(index: int) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L690)
  Element `index` of a `List(Bool)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const int8_at = func(index: int) -> Result<int8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L698)
  Element `index` of a `List(Int8)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const uint8_at = func(index: int) -> Result<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L702)
  Element `index` of a `List(UInt8)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const int16_at = func(index: int) -> Result<int16>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L706)
  Element `index` of a `List(Int16)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const uint16_at = func(index: int) -> Result<uint16>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L711)
  Element `index` of a `List(UInt16)` or of a list of an enum. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const int32_at = func(index: int) -> Result<int32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L715)
  Element `index` of a `List(Int32)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const uint32_at = func(index: int) -> Result<uint32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L719)
  Element `index` of a `List(UInt32)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const int64_at = func(index: int) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L723)
  Element `index` of a `List(Int64)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const uint64_at = func(index: int) -> Result<uint64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L727)
  Element `index` of a `List(UInt64)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const float32_at = func(index: int) -> Result<float32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L731)
  Element `index` of a `List(Float32)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const float64_at = func(index: int) -> Result<float64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L736)
  Element `index` of a `List(Float64)`. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const text_at = func(index: int) -> Result<Optional<string>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L741)
  Element `index` of a `List(Text)`, or `None` when null. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const data_at = func(index: int) -> Result<Optional<uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L751)
  Element `index` of a `List(Data)`, or `None` when null. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const struct_at = func(index: int) -> Result<CapnpStruct>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L761)
  Element `index` of a list of structs. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const to_bytes = func -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L770)
  The elements of a byte list as bytes. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export const to_text = func -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L784)
  The text of a byte list that ends with a NUL and is UTF-8 before it. Tagged `.NoDiscard`.
- **CapnProtoWire.CapnpList** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/capn-proto-wire.nra#L799)
  `CapnpList(N elements)`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.1 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. Its tests read Cap'n Proto 1.5.0's own test messages into the values the reference gives, and its builder writes the reference's `flat` message byte for byte. The source and the [language status](Status) identify shipped behavior.
