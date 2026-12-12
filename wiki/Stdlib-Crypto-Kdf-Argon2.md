# `Std.Crypto.Kdf.Argon2`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Crypto.Kdf.Argon2`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Crypto.Kdf.Argon2`](#exported-declarations)
- [`Std.Crypto` contracts and guarantees](Stdlib-Design#21-stdcrypto)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Argon2** · [`export const Argon2Params = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L16)
  The cost parameters of an Argon2id hash. Tagged `.Immutable`. Since 0.3.0.
- **Argon2.Argon2Params** · [`export last memory_kib: int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L19)
  Memory in KiB (m), at least 8 per lane and below 16 GiB (16,777,216 KiB), the most one list of words holds.
- **Argon2.Argon2Params** · [`export last iterations: int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L21)
  Passes over memory (t), at least 1.
- **Argon2.Argon2Params** · [`export last parallelism: int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L23)
  Lanes (p), 1 to 2^24 - 1.
- **Argon2.Argon2Params** · [`export last tag_length: int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L25)
  Tag length in bytes (T), at least 4.
- **Argon2.Argon2Params** · [`export const init = func(memory: int, passes: int, lanes: int, length: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L28)
  Stores the parameters; a value out of range traps with "invalid argument: Argon2 <name>".
- **Argon2.Argon2Params** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L47)
- **Argon2.Argon2Params** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L55)
- **Argon2.Argon2Params** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L59)
- **Argon2** · [`export let argon2id = func(password: List<uint8>, salt: List<uint8>, params: Argon2Params) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L65)
  The Argon2id tag of the password with the salt (at least 8 bytes) and parameters. Tagged `.NoDiscard`. Since 0.3.0.
- **Argon2** · [`export let argon2id_with = func(password: List<uint8>, salt: List<uint8>, secret: List<uint8>, associated_data: List<uint8>, params: Argon2Params) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/argon2.nra#L70)
  Argon2id with the optional secret value K and associated data X of RFC 9106, section 3.1. Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is in [the standard library specification, section 21](Stdlib-Design#216-stdcryptokdf). What the runtime does not guarantee (constant time, locked memory, erasure of collector copies) is stated at the start of that section.
