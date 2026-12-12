# `Std.Net.Rpc.Reflection`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.Reflection`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.Reflection`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Reflection** · [`export const ServiceName: string = "grpc.reflection.v1.ServerReflection"`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L26)
  The service name of the protocol.
- **Reflection** · [`export const AlphaServiceName: string = "grpc.reflection.v1alpha.ServerReflection"`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L30)
  The service name of the earlier protocol version, which many tools still call. Since 0.3.1.
- **Reflection** · [`export const NoDescriptors: string = "file descriptors are not available: Neura has no protobuf schema compiler"`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L34)
  Why descriptor requests fail in this release. Since 0.3.1.
- **Reflection** · [`export const MethodDescriptor = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L37)
  One method of a service: its name, message types and streaming kind.
- **Reflection.MethodDescriptor** · [`export last name: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L39)
  The method name, such as `Check`.
- **Reflection.MethodDescriptor** · [`export last input_type: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L41)
  The fully qualified request message type.
- **Reflection.MethodDescriptor** · [`export last output_type: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L43)
  The fully qualified response message type.
- **Reflection.MethodDescriptor** · [`export last client_streaming: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L45)
  Whether the client streams.
- **Reflection.MethodDescriptor** · [`export last server_streaming: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L47)
  Whether the server streams.
- **Reflection.MethodDescriptor** · [`export const init = func(method_name: string, input: string, output: string, client_streams: bool, server_streams: bool)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L50)
  A descriptor with every part given.
- **Reflection.MethodDescriptor** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L60)
  Equal when every part is.
- **Reflection.MethodDescriptor** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L69)
  Combines the parts.
- **Reflection.MethodDescriptor** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L74)
  `name(input) returns (output)` with `stream` markers, as in a `.proto` file.
- **Reflection** · [`export const ReflectionRegistry = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L80)
  Registered services and their methods. Tagged `.NotThreadSafe`.
- **Reflection.ReflectionRegistry** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L87)
  An empty registry.
- **Reflection.ReflectionRegistry** · [`export const add_service = func(name: string, service_methods: List<MethodDescriptor>)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L91)
  Registers a service with its methods, replacing an earlier registration of the name.
- **Reflection.ReflectionRegistry** · [`export const list_services = func -> List<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L104)
  The registered service names, sorted. Tagged `.NoDiscard`.
- **Reflection.ReflectionRegistry** · [`export const methods_of = func(service: string) -> List<MethodDescriptor>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L115)
  The methods of `service`, empty when unknown. Tagged `.NoDiscard`.
- **Reflection.ReflectionRegistry** · [`export const method_paths = func -> List<calls.MethodPath>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L126)
  The method paths of every registered method. Tagged `.NoDiscard`.
- **Reflection.ReflectionRegistry** · [`export const file_by_filename = func(filename: string) -> Result<List<List<uint8>>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L140)
  The serialized `FileDescriptorProto`s of the file named `filename` and its dependencies; in this release always the UNIMPLEMENTED status error `NoDescriptors` (it trapped in 0.3.0). Tagged `.NoDiscard`.
- **Reflection.ReflectionRegistry** · [`export const file_containing_symbol = func(symbol: string) -> Result<List<List<uint8>>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L147)
  The serialized `FileDescriptorProto`s of the file defining `symbol` and its dependencies; in this release always the UNIMPLEMENTED status error `NoDescriptors` (it trapped in 0.3.0). Tagged `.NoDiscard`.
- **Reflection.ReflectionRegistry** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L151)
  The number of services.
- **Reflection** · [`export let encode_list_services_response = func(names: List<string>) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L158)
  The `ServerReflectionResponse` answering a `list_services` request: field 6 holding a `ListServiceResponse` with one `ServiceResponse` per name, in the order given. Tagged `.NoDiscard`.
- **Reflection** · [`export let decode_list_services_response = func(bytes: List<uint8>) -> Result<List<string>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L173)
  The service names of a `ServerReflectionResponse` holding a `ListServiceResponse`; unknown fields are skipped. Tagged `.NoDiscard`.
- **Reflection** · [`export let register = func(registry: ReflectionRegistry, server: grpc.GrpcServer)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/rpc/reflection.nra#L209)
  Serves `ServerReflectionInfo` of v1 and v1alpha on `server`: each `ServerReflectionRequest` gets one `ServerReflectionResponse` with `valid_host` and `original_request`. `list_services` lists the services `server` serves and those `registry` holds, sorted; the file-descriptor and extension requests get an `error_response` with UNIMPLEMENTED (`NoDescriptors`), and a request with none of them one with INVALID_ARGUMENT. The stream goes on after an error response. Since 0.3.1.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
