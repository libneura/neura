# `Std.Net.Rpc.FlatBuffersWire`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.FlatBuffersWire`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.FlatBuffersWire`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **FlatBuffersWire** · [`export const MaxBufferBytes: int64 = 2147483647`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L43)
  The largest buffer, in bytes: 2^31 - 1, as FlatBuffers allows.
- **FlatBuffersWire** · [`export const MaxDepth: int = 64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L46)
  The deepest nesting of tables `root` lets a read follow. Since 0.3.1.
- **FlatBuffersWire** · [`export const MinReadBudget: int64 = 65536`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L49)
  The fewest work units `root` gives the reads of a buffer. Since 0.3.1.
- **FlatBuffersWire** · [`export const ReadFactor: int64 = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L52)
  The work units per buffer byte `root` gives the reads of a buffer. Since 0.3.1.
- **FlatBuffersWire** · [`export const ReadBudget = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L58)
  What the reads of one buffer may still do: the deepest table nesting, and the work units left. A table, vector or string a read reaches costs one unit, a vector or string one more per element, and each byte copied out one more. Tagged `.NotThreadSafe`. Since 0.3.1.
- **FlatBuffersWire.ReadBudget** · [`export last max_depth: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L60)
  The deepest nesting of tables, the root at depth 0.
- **FlatBuffersWire.ReadBudget** · [`export const init = func(depth: int, units: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L65)
  A budget of `depth` and `units`; a negative one traps with "invalid argument: budget".
- **FlatBuffersWire.ReadBudget** · [`export const units_left = func -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L75)
  The work units left. Tagged `.NoDiscard`.
- **FlatBuffersWire.ReadBudget** · [`export const take = func(at: int, depth: int, units: int64) -> Result<int>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L80)
  Takes `units` for a read at byte `at`, at nesting `depth`; a Parse error past either limit. The readers call it. Tagged `.NoDiscard`.
- **FlatBuffersWire.ReadBudget** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L93)
  "ReadBudget(depth D, N units left)".
- **FlatBuffersWire** · [`export const FlatBuilder = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L99)
  Builds one FlatBuffers buffer back to front. Tagged `.NotThreadSafe`.
- **FlatBuffersWire.FlatBuilder** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L112)
  An empty builder.
- **FlatBuffersWire.FlatBuilder** · [`export const size = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L117)
  The current size, which is also the offset of the object written last. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatBuilder** · [`export const create_string = func(value: string) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L120)
  Writes `value` as a string and returns its offset.
- **FlatBuffersWire.FlatBuilder** · [`export const create_bytes = func(values: List<uint8>) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L133)
  Writes a vector of bytes (`[ubyte]`) and returns its offset.
- **FlatBuffersWire.FlatBuilder** · [`export const create_int32_vector = func(values: List<int32>) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L144)
  Writes a vector of `int32` and returns its offset.
- **FlatBuffersWire.FlatBuilder** · [`export const create_uint32_vector = func(values: List<uint32>) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L153)
  Writes a vector of `uint32` and returns its offset.
- **FlatBuffersWire.FlatBuilder** · [`export const create_int64_vector = func(values: List<int64>) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L162)
  Writes a vector of `int64` and returns its offset.
- **FlatBuffersWire.FlatBuilder** · [`export const create_uint64_vector = func(values: List<uint64>) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L171)
  Writes a vector of `uint64` and returns its offset.
- **FlatBuffersWire.FlatBuilder** · [`export const create_float64_vector = func(values: List<float64>) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L174)
  Writes a vector of `float64` and returns its offset.
- **FlatBuffersWire.FlatBuilder** · [`export const create_offset_vector = func(offsets: List<int>) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L184)
  Writes a vector of references to strings, vectors or tables written earlier and returns its offset.
- **FlatBuffersWire.FlatBuilder** · [`export const start_table = func(field_count: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L196)
  Opens a table with `field_count` slots; a table already open traps with "invalid argument: nested table".
- **FlatBuffersWire.FlatBuilder** · [`export const add_bool = func(slot: int, value: bool, default_value: bool)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L210)
  Adds a `bool` field unless it equals `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_int8 = func(slot: int, value: int8, default_value: int8)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L214)
  Adds an `int8` field unless it equals `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_uint8 = func(slot: int, value: uint8, default_value: uint8)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L218)
  Adds a `uint8` field unless it equals `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_int16 = func(slot: int, value: int16, default_value: int16)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L222)
  Adds an `int16` field unless it equals `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_uint16 = func(slot: int, value: uint16, default_value: uint16)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L227)
  Adds a `uint16` field unless it equals `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_int32 = func(slot: int, value: int32, default_value: int32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L231)
  Adds an `int32` field unless it equals `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_uint32 = func(slot: int, value: uint32, default_value: uint32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L236)
  Adds a `uint32` field unless it equals `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_int64 = func(slot: int, value: int64, default_value: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L240)
  Adds an `int64` field unless it equals `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_uint64 = func(slot: int, value: uint64, default_value: uint64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L244)
  Adds a `uint64` field unless it equals `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_float32 = func(slot: int, value: float32, default_value: float32)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L248)
  Adds a `float32` field unless its bits equal those of `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_float64 = func(slot: int, value: float64, default_value: float64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L252)
  Adds a `float64` field unless its bits equal those of `default_value`.
- **FlatBuffersWire.FlatBuilder** · [`export const add_offset = func(slot: int, offset: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L256)
  Adds a reference to a string, vector or table written before the table was opened.
- **FlatBuffersWire.FlatBuilder** · [`export const end_table = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L264)
  Closes the open table, writes its vtable and returns the table's offset. With no table open it traps with "invalid argument: no table".
- **FlatBuffersWire.FlatBuilder** · [`export const finish = func(root: int) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L291)
  The finished buffer whose root is the table at `root`. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatBuilder** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L303)
  `FlatBuilder(N bytes)`.
- **FlatBuffersWire** · [`export let root = func(buffer: List<uint8>) -> Result<FlatTable>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L380)
  The root table of a finished buffer, after checking that the root offset, the table and its vtable lie inside it. Its reads share a `ReadBudget` of `MaxDepth` and `ReadFactor` units per buffer byte, at least `MinReadBudget`. Tagged `.NoDiscard`.
- **FlatBuffersWire** · [`export let root_within = func(buffer: List<uint8>, budget: ReadBudget) -> Result<FlatTable>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L387)
  As `root`, with the reads of the buffer bounded by `budget`. Tagged `.NoDiscard`. Since 0.3.1.
- **FlatBuffersWire** · [`export const FlatTable = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L399)
  One table of a buffer; every read checks the buffer's bounds. Tagged `.NotThreadSafe`.
- **FlatBuffersWire.FlatTable** · [`export last position: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L403)
  The table's position.
- **FlatBuffersWire.FlatTable** · [`export const init = func(bytes: List<uint8>, at: int, table_vtable: int, vtable_bytes: int, inline_bytes: int, shared: ReadBudget, nesting: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L418)
  Use `root` or a reader; the positions come from a checked buffer. The table's reads share `shared` at nesting `nesting`: there is no form with a budget of its own, so a new budget for the same bytes comes only from an explicit `root`, `root_within` or `ReadBudget`.
- **FlatBuffersWire.FlatTable** · [`export const has = func(slot: int) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L431)
  Whether the field in `slot` is present. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const bool_at = func(slot: int, default_value: bool) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L435)
  A `bool` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const int8_at = func(slot: int, default_value: int8) -> Result<int8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L444)
  An `int8` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const uint8_at = func(slot: int, default_value: uint8) -> Result<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L453)
  A `uint8` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const int16_at = func(slot: int, default_value: int16) -> Result<int16>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L462)
  An `int16` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const uint16_at = func(slot: int, default_value: uint16) -> Result<uint16>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L471)
  A `uint16` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const int32_at = func(slot: int, default_value: int32) -> Result<int32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L480)
  An `int32` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const uint32_at = func(slot: int, default_value: uint32) -> Result<uint32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L489)
  A `uint32` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const int64_at = func(slot: int, default_value: int64) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L498)
  An `int64` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const uint64_at = func(slot: int, default_value: uint64) -> Result<uint64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L507)
  A `uint64` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const float32_at = func(slot: int, default_value: float32) -> Result<float32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L516)
  A `float32` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const float64_at = func(slot: int, default_value: float64) -> Result<float64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L525)
  A `float64` field, or `default_value` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const string_at = func(slot: int) -> Result<string?>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L534)
  A string field, or `None` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const bytes_at = func(slot: int) -> Result<List<uint8>?>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L544)
  A `[ubyte]` field, or `None` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const table_at = func(slot: int) -> Result<FlatTable?>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L553)
  A table field, or `None` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export const vector_at = func(slot: int) -> Result<FlatVector?>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L563)
  A vector field, or `None` when absent. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatTable** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L572)
  `FlatTable(at N)`.
- **FlatBuffersWire** · [`export const FlatVector = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L619)
  A vector of a buffer: its length and checked element reads. Tagged `.NotThreadSafe`.
- **FlatBuffersWire.FlatVector** · [`export last length: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L625)
  The number of elements.
- **FlatBuffersWire.FlatVector** · [`export const init = func(bytes: List<uint8>, first: int, count: int, shared: ReadBudget, nesting: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L633)
  Use a reader; the positions come from a checked buffer. The vector's reads share `shared`, in a table at nesting `nesting`; as for `FlatTable`, no form starts a budget of its own.
- **FlatBuffersWire.FlatVector** · [`export const uint8_at = func(index: int) -> Result<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L643)
  Element `index` as `uint8`. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatVector** · [`export const int32_at = func(index: int) -> Result<int32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L647)
  Element `index` as `int32`. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatVector** · [`export const uint32_at = func(index: int) -> Result<uint32>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L651)
  Element `index` as `uint32`. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatVector** · [`export const int64_at = func(index: int) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L655)
  Element `index` as `int64`. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatVector** · [`export const uint64_at = func(index: int) -> Result<uint64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L659)
  Element `index` as `uint64`. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatVector** · [`export const float64_at = func(index: int) -> Result<float64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L663)
  Element `index` as `float64`. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatVector** · [`export const string_at = func(index: int) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L668)
  Element `index` as a string reference. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatVector** · [`export const table_at = func(index: int) -> Result<FlatTable>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L672)
  Element `index` as a table reference. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatVector** · [`export const to_bytes = func -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L677)
  The elements as bytes, for a `[ubyte]` vector. Tagged `.NoDiscard`.
- **FlatBuffersWire.FlatVector** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/flat-buffers-wire.nra#L688)
  `FlatVector(N elements)`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.1 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. Its tests read a buffer that the Python reference builder wrote, and a buffer it writes was read by the Python reference reader. The source and the [language status](Status) identify shipped behavior.
