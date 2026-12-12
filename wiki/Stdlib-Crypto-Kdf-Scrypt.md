# `Std.Crypto.Kdf.Scrypt`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Crypto.Kdf.Scrypt`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/scrypt.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Crypto.Kdf.Scrypt`](#exported-declarations)
- [`Std.Crypto` contracts and guarantees](Stdlib-Design#21-stdcrypto)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Scrypt** · [`export let derive = func(password: List<uint8>, salt: List<uint8>, n: int, r: int, p: int, length: int) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/scrypt.nra#L19)
  `length` bytes derived from the password and salt with cost N (a power of two above 1), block size r and parallelism p. Other parameters, r * p of 2^30 or more, or a V or B array above 1 GiB trap with "invalid argument: scrypt parameters". Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is in [the standard library specification, section 21](Stdlib-Design#216-stdcryptokdf). What the runtime does not guarantee (constant time, locked memory, erasure of collector copies) is stated at the start of that section.
