# `Std.Crypto.Symmetric.XChaCha20Poly1305`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Crypto.Symmetric.XChaCha20Poly1305`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/x-cha-cha20-poly1305.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Crypto.Symmetric.XChaCha20Poly1305`](#exported-declarations)
- [`Std.Crypto` contracts and guarantees](Stdlib-Design#21-stdcrypto)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **XChaCha20Poly1305** · [`export const XChaCha20Poly1305 = class implements AeadCipher<SymmetricKey<XChaCha20Poly1305>, List<uint8>, List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/x-cha-cha20-poly1305.nra#L23)
  The AEAD under a 32-byte key. Since 0.3.0.
- **XChaCha20Poly1305.XChaCha20Poly1305** · [`export const init = func(key: SymmetricKey<XChaCha20Poly1305>)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/x-cha-cha20-poly1305.nra#L27)
  Keys the cipher with a 32-byte key (typed, or raw bytes); another length traps.
- **XChaCha20Poly1305.XChaCha20Poly1305** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/x-cha-cha20-poly1305.nra#L40)
  `XChaCha20Poly1305`.
- **XChaCha20Poly1305.XChaCha20Poly1305** · [`export const nonce_length = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/x-cha-cha20-poly1305.nra#L42)
  24.
- **XChaCha20Poly1305.XChaCha20Poly1305** · [`export const tag_length = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/x-cha-cha20-poly1305.nra#L44)
  16.
- **XChaCha20Poly1305.XChaCha20Poly1305** · [`export const seal = func(nonce: List<uint8>, plaintext: List<uint8>, associated_data: List<uint8>) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/x-cha-cha20-poly1305.nra#L46)
- **XChaCha20Poly1305.XChaCha20Poly1305** · [`export const open = func(nonce: List<uint8>, sealed_bytes: List<uint8>, associated_data: List<uint8>) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/x-cha-cha20-poly1305.nra#L54)
- **XChaCha20Poly1305.XChaCha20Poly1305** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/x-cha-cha20-poly1305.nra#L63)
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is in [the standard library specification, section 21](Stdlib-Design#217-stdcryptosymmetric). What the runtime does not guarantee (constant time, locked memory, erasure of collector copies) is stated at the start of that section.
