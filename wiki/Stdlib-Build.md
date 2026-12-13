# `Std.Build`

[Standard library index](Stdlib) · [Shared contracts and implementation decisions](Stdlib-Design) · [Language status](Status)

Reads the inputs that the project being compiled declares: the build's target and its bool, int64 or string options. Its functions are compile-time-only: only code that runs during compilation, such as a `comptime` binding, may call them, and they describe the declared target, never the host that runs the compiler.

Import this module as `Std.Build`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/build.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Build`](#exported-declarations)
- [Compile-time evaluation](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md#libraries)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Build** · [`export const Target = record (name: string, kind: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/build.nra#L3)
- **Build** · [`export let target = func() -> Target`](https://github.com/libneura/neura/blob/main/stdlib/std/build.nra#L6)
  Returns this build's declared target.
- **Build** · [`export let option = func<T>(name: string) -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/build.nra#L9)
  Looks up a declared bool, int64 or string option.
<!-- END SOURCE API -->
