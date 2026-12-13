# `Std.Comptime`

[Standard library index](Stdlib) · [Shared contracts and implementation decisions](Stdlib-Design) · [Language status](Status)

Reads files into the program and reports diagnostics while the program is compiled: `embed_text` and `embed_bytes` give a file's contents as a `string` or a `FrozenList<uint8>`, and `error`, `warning` and `note` report a diagnostic at the compile-time context that called them. Its functions are compile-time-only: only code that runs during compilation, such as a `comptime` binding, may call them.

Import this module as `Std.Comptime`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/comptime.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Comptime`](#exported-declarations)
- [Compile-time evaluation](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md#libraries)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Comptime** · [`export comptime embed_text = func(path: string) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/comptime.nra#L5)
- **Comptime** · [`export comptime embed_bytes = func(path: string) -> frozen.FrozenList<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/comptime.nra#L9)
- **Comptime** · [`export comptime error = func(message: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/comptime.nra#L13)
- **Comptime** · [`export comptime warning = func(message: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/comptime.nra#L14)
- **Comptime** · [`export comptime note = func(message: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/comptime.nra#L15)
<!-- END SOURCE API -->
