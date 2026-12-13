# `Std.Ui.RouteCodec`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Compiler-generated page routes use this module to encode path and query values and read them back as typed scalars.

Import this module as `Std.Ui.RouteCodec`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra) defines the shipped declarations.

## API and shared contracts

- [Exported declarations for `Std.Ui.RouteCodec`](#exported-declarations)
- [Detailed contracts](#detailed-contracts)
- [Pages and routes](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md#pages-and-routes)
- [UI routing](Stdlib-Ui-Routing)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **RouteCodec** · [`export const encode = func(value: string, query: bool) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L17)
  Escapes one value. The path segments "", "." and ".." need a spelling that survives a browser's path normalization. A literal ! is encoded as %21.
- **RouteCodec** · [`export const segments = func(path: string) -> List<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L25)
  Splits before decoding, so a slash inside a value stays inside its segment.
- **RouteCodec** · [`export const query = func(path: string, name: string) -> string?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L36)
  The raw query value for one field. Re-encoding the constructed page checks duplicates, extra fields, escape case and field order together.
- **RouteCodec** · [`export const read_string = func(text: string) -> string?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L51)
  Reads one percent-encoded string and rejects invalid UTF-8.
- **RouteCodec** · [`export const read_bool = func(text: string) -> bool?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L59)
  Reads a Boolean.
- **RouteCodec** · [`export const read_int8 = func(text: string) -> int8?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L70)
  Reads a decimal int8 without an intermediate floating-point value.
- **RouteCodec** · [`export const read_int16 = func(text: string) -> int16?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L74)
  Reads a decimal int16 without an intermediate floating-point value.
- **RouteCodec** · [`export const read_int32 = func(text: string) -> int32?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L78)
  Reads a decimal int32 without an intermediate floating-point value.
- **RouteCodec** · [`export const read_int64 = func(text: string) -> int64?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L82)
  Reads a decimal int64 without an intermediate floating-point value.
- **RouteCodec** · [`export const read_uint8 = func(text: string) -> uint8?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L86)
  Reads a decimal uint8 without an intermediate floating-point value.
- **RouteCodec** · [`export const read_uint16 = func(text: string) -> uint16?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L90)
  Reads a decimal uint16 without an intermediate floating-point value.
- **RouteCodec** · [`export const read_uint32 = func(text: string) -> uint32?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L94)
  Reads a decimal uint32 without an intermediate floating-point value.
- **RouteCodec** · [`export const read_uint64 = func(text: string) -> uint64?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/route-codec.nra#L98)
  Reads a decimal uint64 without an intermediate floating-point value.
<!-- END SOURCE API -->

## Detailed contracts

- `segments` separates the path from the query and splits on slashes before decoding. For example, the value `a/b` travels as the single path segment `a%2Fb`.
- In a path, the empty string, `.` and `..` travel as `!`, `!.` and `!..` so browser normalization preserves them. A literal `!` travels as `%21`.
- `query` returns the raw field value. The generated page parser re-encodes the page and compares the URL to check field order, duplicates, extra fields and escape spelling.
