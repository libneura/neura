# `Std.Net.Rpc.Codec`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.Codec`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.Codec`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Codec** · [`export let RpcCodec = interface<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L21)
  Encodes messages of type `T` to bytes and decodes them back.
- **Codec** · [`export let content_type = func<T>(codec: RpcCodec<T>) -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L32)
  The gRPC content type of a codec: `application/grpc+<subtype>`. Tagged `.NoDiscard`.
- **Codec** · [`export let RawCodec = class implements RpcCodec<uint8[list]>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L36)
  Bytes as they are; subtype `proto` by default, since raw gRPC payloads are usually protobuf. Tagged `.Final`.
- **Codec.RawCodec** · [`export let init = func(subtype_name: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L41)
  A raw codec reporting `subtype_name`.
- **Codec.RawCodec** · [`export let encode = func(value: uint8[list]) -> uint8[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L46)
  The bytes unchanged.
- **Codec.RawCodec** · [`export let decode = func(bytes: uint8[list]) -> Result<uint8[list]>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L49)
  The bytes unchanged.
- **Codec.RawCodec** · [`export let subtype = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L52)
  The subtype given.
- **Codec.RawCodec** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L55)
  `RawCodec(subtype)`.
- **Codec** · [`export let JsonCodec = class implements RpcCodec<JsonValue>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L60)
  JSON values as UTF-8 JSON text (RFC 8259), subtype `json`. Tagged `.Final`.
- **Codec.JsonCodec** · [`export let init = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L62)
  A JSON codec.
- **Codec.JsonCodec** · [`export let encode = func(value: JsonValue) -> uint8[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L66)
  The compact JSON text of the value.
- **Codec.JsonCodec** · [`export let decode = func(bytes: uint8[list]) -> Result<JsonValue>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L69)
  Parses UTF-8 JSON text.
- **Codec.JsonCodec** · [`export let subtype = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L78)
  `json`.
- **Codec.JsonCodec** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L81)
  `JsonCodec`.
- **Codec** · [`export let MappedJsonCodec = class<T> implements RpcCodec<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L86)
  A type mapped to JSON through two functions, subtype `json`. Tagged `.Final`.
- **Codec.MappedJsonCodec** · [`export let init = func(write: func(T) -> JsonValue, read: func(JsonValue) -> Result<T>)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L93)
  A codec from the two mappings.
- **Codec.MappedJsonCodec** · [`export let encode = func(value: T) -> uint8[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L99)
  The JSON text of the mapped value.
- **Codec.MappedJsonCodec** · [`export let decode = func(bytes: uint8[list]) -> Result<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L102)
  Parses JSON text, then maps it.
- **Codec.MappedJsonCodec** · [`export let subtype = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L111)
  `json`.
- **Codec.MappedJsonCodec** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L114)
  `MappedJsonCodec`.
- **Codec** · [`export let ProtoCodec = class<T> implements RpcCodec<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L119)
  A type mapped to protobuf through a writer function and a reader function, subtype `proto`. Tagged `.Final`.
- **Codec.ProtoCodec** · [`export let init = func(write: func(T, proto.ProtoWriter) -> void, read: func(proto.ProtoReader) -> Result<T>)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L126)
  A codec from the two functions.
- **Codec.ProtoCodec** · [`export let encode = func(value: T) -> uint8[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L132)
  The protobuf bytes of the value.
- **Codec.ProtoCodec** · [`export let decode = func(bytes: uint8[list]) -> Result<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L139)
  Reads the value from protobuf bytes.
- **Codec.ProtoCodec** · [`export let subtype = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L142)
  `proto`.
- **Codec.ProtoCodec** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L145)
  `ProtoCodec`.
- **Codec** · [`export let FlatBuffersCodec = class<T> implements RpcCodec<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L152)
  A type mapped to a FlatBuffers table through a builder function and a reader function, subtype `flatbuffers`. The builder function writes the value's strings, vectors and tables and returns the root table's offset; the reader function reads the value from the root table. Tagged `.Final`.
- **Codec.FlatBuffersCodec** · [`export last table: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L154)
  The fully qualified table type, as the schema names it; informational.
- **Codec.FlatBuffersCodec** · [`export let init = func(table_name: string, write: func(T, flat.FlatBuilder) -> int, read: func(flat.FlatTable) -> Result<T>)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L161)
  A codec for `table_name` from the two functions.
- **Codec.FlatBuffersCodec** · [`export let encode = func(value: T) -> uint8[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L169)
  The FlatBuffers buffer of the value.
- **Codec.FlatBuffersCodec** · [`export let decode = func(bytes: uint8[list]) -> Result<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L175)
  Reads the value from a FlatBuffers buffer; a malformed buffer is a Parse error.
- **Codec.FlatBuffersCodec** · [`export let subtype = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L178)
  `flatbuffers`.
- **Codec.FlatBuffersCodec** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L181)
  `FlatBuffersCodec(table)`.
- **Codec** · [`export let CapnProtoCodec = class<T> implements RpcCodec<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L189)
  A type mapped to a Cap'n Proto message through a builder function and a reader function, subtype `capnp`. The builder function writes the value into the message's root struct, which it creates with `init_root`; the reader function reads the value from the root struct. Messages are framed with the stream segment table. Tagged `.Final`.
- **Codec.CapnProtoCodec** · [`export last struct_name: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L191)
  The fully qualified struct type, as the schema names it; informational.
- **Codec.CapnProtoCodec** · [`export let init = func(name: string, write: func(T, capnp.CapnpBuilder) -> void, read: func(capnp.CapnpStruct) -> Result<T>)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L198)
  A codec for `name` from the two functions.
- **Codec.CapnProtoCodec** · [`export let encode = func(value: T) -> uint8[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L206)
  The framed message of the value.
- **Codec.CapnProtoCodec** · [`export let decode = func(bytes: uint8[list]) -> Result<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L213)
  Reads the value from a framed message; a malformed message is a Parse error.
- **Codec.CapnProtoCodec** · [`export let subtype = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L216)
  `capnp`.
- **Codec.CapnProtoCodec** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/codec.nra#L219)
  `CapnProtoCodec(struct)`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/Kayyo321/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
