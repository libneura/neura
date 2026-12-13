# `Std.Net.Rpc.Codec`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.Codec`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.Codec`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Codec** · [`export let RpcCodec = interface<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L22)
  Encodes messages of type `T` to bytes and decodes them back.
- **Codec** · [`export let content_type = func<T>(codec: RpcCodec<T>) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L33)
  The gRPC content type of a codec: `application/grpc+<subtype>`. Tagged `.NoDiscard`.
- **Codec** · [`export const RawCodec = class implements RpcCodec<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L36)
  Bytes as they are; subtype `proto` by default, since raw gRPC payloads are usually protobuf.
- **Codec.RawCodec** · [`export const init = func(subtype_name: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L41)
  A raw codec reporting `subtype_name`.
- **Codec.RawCodec** · [`export const encode = func(value: List<uint8>) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L46)
  The bytes unchanged.
- **Codec.RawCodec** · [`export const decode = func(bytes: List<uint8>) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L49)
  The bytes unchanged.
- **Codec.RawCodec** · [`export const subtype = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L52)
  The subtype given.
- **Codec.RawCodec** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L55)
  `RawCodec(subtype)`.
- **Codec** · [`export const JsonCodec = class implements RpcCodec<JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L59)
  JSON values as UTF-8 JSON text (RFC 8259), subtype `json`.
- **Codec.JsonCodec** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L61)
  A JSON codec.
- **Codec.JsonCodec** · [`export const encode = func(value: JsonValue) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L65)
  The compact JSON text of the value.
- **Codec.JsonCodec** · [`export const decode = func(bytes: List<uint8>) -> Result<JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L68)
  Parses UTF-8 JSON text.
- **Codec.JsonCodec** · [`export const subtype = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L77)
  `json`.
- **Codec.JsonCodec** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L80)
  `JsonCodec`.
- **Codec** · [`export const MappedJsonCodec = class<T> implements RpcCodec<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L84)
  A type mapped to JSON through two functions, subtype `json`.
- **Codec.MappedJsonCodec** · [`export const init = func(write: func(T) -> JsonValue, read: func(JsonValue) -> Result<T>)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L91)
  A codec from the two mappings.
- **Codec.MappedJsonCodec** · [`export const encode = func(value: T) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L97)
  The JSON text of the mapped value.
- **Codec.MappedJsonCodec** · [`export const decode = func(bytes: List<uint8>) -> Result<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L100)
  Parses JSON text, then maps it.
- **Codec.MappedJsonCodec** · [`export const subtype = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L109)
  `json`.
- **Codec.MappedJsonCodec** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L112)
  `MappedJsonCodec`.
- **Codec** · [`export const ProtoCodec = class<T> implements RpcCodec<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L116)
  A type mapped to protobuf through a writer function and a reader function, subtype `proto`.
- **Codec.ProtoCodec** · [`export const init = func(write: func(T, proto.ProtoWriter) -> void, read: func(proto.ProtoReader) -> Result<T>)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L123)
  A codec from the two functions.
- **Codec.ProtoCodec** · [`export const encode = func(value: T) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L129)
  The protobuf bytes of the value.
- **Codec.ProtoCodec** · [`export const decode = func(bytes: List<uint8>) -> Result<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L136)
  Reads the value from protobuf bytes.
- **Codec.ProtoCodec** · [`export const subtype = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L139)
  `proto`.
- **Codec.ProtoCodec** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L142)
  `ProtoCodec`.
- **Codec** · [`export const FlatBuffersCodec = class<T> implements RpcCodec<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L148)
  A type mapped to a FlatBuffers table through a builder function and a reader function, subtype `flatbuffers`. The builder function writes the value's strings, vectors and tables and returns the root table's offset; the reader function reads the value from the root table.
- **Codec.FlatBuffersCodec** · [`export last table: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L150)
  The fully qualified table type, as the schema names it; informational.
- **Codec.FlatBuffersCodec** · [`export const init = func(table_name: string, write: func(T, flat.FlatBuilder) -> int, read: func(flat.FlatTable) -> Result<T>)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L157)
  A codec for `table_name` from the two functions.
- **Codec.FlatBuffersCodec** · [`export const encode = func(value: T) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L165)
  The FlatBuffers buffer of the value.
- **Codec.FlatBuffersCodec** · [`export const decode = func(bytes: List<uint8>) -> Result<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L171)
  Reads the value from a FlatBuffers buffer; a malformed buffer is a Parse error.
- **Codec.FlatBuffersCodec** · [`export const subtype = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L174)
  `flatbuffers`.
- **Codec.FlatBuffersCodec** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L177)
  `FlatBuffersCodec(table)`.
- **Codec** · [`export const CapnProtoCodec = class<T> implements RpcCodec<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L184)
  A type mapped to a Cap'n Proto message through a builder function and a reader function, subtype `capnp`. The builder function writes the value into the message's root struct, which it creates with `init_root`; the reader function reads the value from the root struct. Messages are framed with the stream segment table.
- **Codec.CapnProtoCodec** · [`export last struct_name: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L186)
  The fully qualified struct type, as the schema names it; informational.
- **Codec.CapnProtoCodec** · [`export const init = func(name: string, write: func(T, capnp.CapnpBuilder) -> void, read: func(capnp.CapnpStruct) -> Result<T>)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L193)
  A codec for `name` from the two functions.
- **Codec.CapnProtoCodec** · [`export const encode = func(value: T) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L201)
  The framed message of the value.
- **Codec.CapnProtoCodec** · [`export const decode = func(bytes: List<uint8>) -> Result<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L208)
  Reads the value from a framed message; a malformed message is a Parse error.
- **Codec.CapnProtoCodec** · [`export const subtype = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L211)
  `capnp`.
- **Codec.CapnProtoCodec** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/codec.nra#L214)
  `CapnProtoCodec(struct)`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
