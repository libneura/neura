# `Std.Net.Bridge`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Generated desktop endpoint calls use this module to exchange JSON with a registered operation in the native child.

Import this module as `Std.Net.Bridge`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/bridge.nra) defines the shipped declarations.

## API and shared contracts

- [Exported declarations for `Std.Net.Bridge`](#exported-declarations)
- [Detailed contracts](#detailed-contracts)
- [Bridge calls in the child](Apps-Desktop#bridge-calls-in-the-child)
- [Component tasks](Stdlib-Net-EndpointTasks)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Bridge** · [`export const exchange = func(operation: string, body: string) -> client.Reply`](https://github.com/libneura/neura/blob/main/stdlib/std/net/bridge.nra#L19)
  Only immutable text crosses tasks. The desktop pipe carries the original JSON bytes.
- **Bridge** · [`export const call = func(operation: string, body: json.JsonValue) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/bridge.nra#L40)
- **Bridge** · [`export const request = func(bytes: List<uint8>, arity: int) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/bridge.nra#L43)
- **Bridge** · [`export const argument = func(value: json.JsonValue, name: string) -> Result<json.JsonValue>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/bridge.nra#L56)
- **Bridge** · [`export const reply = func(data: string) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/bridge.nra#L76)
<!-- END SOURCE API -->

## Detailed contracts

- The renderer sends an operation name and UTF-8 JSON bytes. The child uses `request` to check the argument count and `argument` to require exactly one value for each named argument.
- `reply` encodes the result as UTF-8. An invalid UTF-8 response fails with `bridge.utf8`.
- A deadline or channel failure can occur after the operation committed. The renderer reports `bridge.OutcomeUnknown` in that case. Check the application state before repeating a write.
