# `Std.Net.Rpc.Metadata`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.Metadata`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.Metadata`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Metadata** · [`export const BinarySuffix: string = "-bin"`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L23)
  The suffix of a binary header name.
- **Metadata** · [`export const FieldOverhead: int = 32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L25)
  The overhead per field in the header list size (as HTTP/2 `SETTINGS_MAX_HEADER_LIST_SIZE`).
- **Metadata** · [`export let is_valid_name = func(name: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L29)
  Whether `name` is a valid header name: 1 or more of `0-9 a-z _ - .`. Tagged `.NoDiscard`.
- **Metadata** · [`export let is_valid_ascii_value = func(value: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L42)
  Whether `value` is a valid ASCII value: 1 or more bytes in 0x20 to 0x7E. Tagged `.NoDiscard`.
- **Metadata** · [`export let is_reserved_name = func(name: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L59)
  Whether `name` (lower-case) is reserved for the call itself, so a program cannot add it: a `grpc-` name, `content-type`, `te`, `user-agent`, and the connection-specific fields HTTP/2 forbids (`connection`, `keep-alive`, `proxy-connection`, `transfer-encoding`, `upgrade`), and a pseudo-header. Tagged `.NoDiscard`. Since 0.3.1.
- **Metadata** · [`export let is_binary_name = func(name: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L66)
  Whether `name` names a binary header. Tagged `.NoDiscard`.
- **Metadata** · [`export let decode_binary = func(value: string) -> Result<List<List<uint8>>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L72)
  Decodes a binary header value: splits on `,`, then decodes each part as padded or unpadded base64 and joins the bytes of the parts in order. Padding is at most two `=` and only what completes the last group of four; more fails with the Parse error base64 gives. Tagged `.NoDiscard`.
- **Metadata** · [`export const Metadata = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L92)
  Ordered gRPC metadata entries as they travel: names lower-case, binary values base64. Tagged `.NotThreadSafe`.
- **Metadata.Metadata** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L99)
  Empty metadata.
- **Metadata.Metadata** · [`export const size = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L104)
  The number of entries. Tagged `.NoDiscard`.
- **Metadata.Metadata** · [`export const add = func(name: string, value: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L109)
  Adds an ASCII entry. The name is lower-cased first. Fails with a Parse error for an invalid name, a reserved one (`is_reserved_name`), a `-bin` name (use `add_binary`), or an invalid value. Tagged `.NoDiscard`.
- **Metadata.Metadata** · [`export const add_binary = func(name: string, value: List<uint8>) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L125)
  Adds a binary entry, stored as unpadded base64. The name must end in `-bin` and not be reserved (`is_reserved_name`, such as `grpc-status-details-bin`). Tagged `.NoDiscard`.
- **Metadata.Metadata** · [`export const get = func(name: string) -> string?`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L138)
  The first value of `name` as sent (base64 for a binary name). Tagged `.NoDiscard`.
- **Metadata.Metadata** · [`export const get_all = func(name: string) -> List<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L150)
  Every value of `name` in order. Tagged `.NoDiscard`.
- **Metadata.Metadata** · [`export const get_binary = func(name: string) -> Result<List<List<uint8>>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L163)
  Every decoded value of the binary header `name`, after splitting joined values on `,`. Tagged `.NoDiscard`.
- **Metadata.Metadata** · [`export const contains = func(name: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L175)
  Whether an entry named `name` exists. Tagged `.NoDiscard`.
- **Metadata.Metadata** · [`export const remove = func(name: string) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L178)
  Removes every entry named `name`; returns how many were removed.
- **Metadata.Metadata** · [`export const add_raw = func(name: string, value: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L196)
  Appends an entry as received, without checks: `name` must already be lower-case and a binary value must be base64 text. `from_entries` uses it.
- **Metadata.Metadata** · [`export const add_all = func(other: Metadata)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L202)
  Appends every entry of `other`.
- **Metadata.Metadata** · [`export const entries = func -> List<(string, string)>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L212)
  The entries as `[name, value]` pairs in order (a copy). Tagged `.NoDiscard`.
- **Metadata.Metadata** · [`export const header_list_size = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L222)
  The header list size: for each entry its name and value lengths plus 32. Tagged `.NoDiscard`.
- **Metadata.Metadata** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L231)
  Equal when the entries are equal in order.
- **Metadata.Metadata** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L248)
  Combines every name and value.
- **Metadata.Metadata** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L257)
  `name: value` lines joined by `, `.
- **Metadata** · [`export let empty = func -> Metadata`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L268)
  New empty metadata. Tagged `.NoDiscard`.
- **Metadata** · [`export let from_entries = func(pairs: List<(string, string)>) -> Metadata`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/metadata.nra#L274)
  Metadata from received header pairs. Names are lower-cased; pseudo-headers (`:`), invalid names and ASCII entries with invalid values are dropped; binary values are kept as received and decoded by `get_binary`. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
