# `Std.Crypto.Pki.PublicKeyInfo`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import `Std.Crypto.Pki.PublicKeyInfo` to use this module. The [package specification](Stdlib-Design#2110-stdcryptopki) describes the supported profile. The [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra) defines the implementation.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **PublicKeyInfo** · [`export const KeyAlgorithm = enum ( Rsa, RsaPss, Ec, Ed25519, Ed448, X25519, X448, MlDsa44, MlDsa65, MlDsa87, MlKem512, MlKem768, MlKem1024, SlhDsa, Unknown, MlDsa65Ed25519 )`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L26)
  The public-key algorithms this module identifies. Since 0.3.0.
- **PublicKeyInfo** · [`export const SubjectPublicKeyInfo = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L33)
  A subject public key with its algorithm. Compared by its DER encoding. Since 0.3.0.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export last algorithm: AlgorithmIdentifier`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L35)
  The AlgorithmIdentifier.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export last key: List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L37)
  The subjectPublicKey BIT STRING's bytes (whole bytes).
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export last key_algorithm: KeyAlgorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L39)
  The algorithm, identified.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export last parameter_set: string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L42)
  "P-256", "P-384", "P-521" or "secp256k1" for EC keys, the SLH-DSA parameter set (such as "SLH-DSA-SHA2-128s"), else empty.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export last rsa_modulus: List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L44)
  The RSA modulus as an unsigned big-endian magnitude (RSA and RSA-PSS keys), else empty.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export last rsa_exponent: List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L46)
  The RSA public exponent as an unsigned big-endian magnitude, else empty.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export last der_bytes: List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L48)
  The DER encoding of the whole SubjectPublicKeyInfo.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export const init = func(id: AlgorithmIdentifier, key_bytes: List<uint8>, which: KeyAlgorithm, set_name: string, modulus: List<uint8>, exponent: List<uint8>, encoded: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L51)
  Records a checked key; use `parse` or `parse_der`.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export const key_bits = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L65)
  The key size in bits: the RSA modulus length, the curve's field size, or the security category's size for the fixed-size schemes (256 for Ed25519 and X25519, 448 for Ed448 and X448); 0 for Unknown and the post-quantum schemes.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export const policy_algorithm = func -> Algorithm?`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L99)
  The `Std.Crypto.Algorithm` of a key whose scheme the library names, for policy checks.
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L162)
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L177)
- **PublicKeyInfo.SubjectPublicKeyInfo** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L180)
  "SubjectPublicKeyInfo(<algorithm>[ <parameter set>], <n> key bytes)".
- **PublicKeyInfo** · [`export let parse = func(e: der.Element) -> Result<SubjectPublicKeyInfo>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L205)
  Reads a SubjectPublicKeyInfo element. Tagged `.NoDiscard`. Since 0.3.0.
- **PublicKeyInfo** · [`export let parse_der = func(bytes: List<uint8>) -> Result<SubjectPublicKeyInfo>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L336)
  Parses the DER encoding of a SubjectPublicKeyInfo. Tagged `.NoDiscard`. Since 0.3.0.
- **PublicKeyInfo** · [`export let of = func(id: AlgorithmIdentifier, key: List<uint8>) -> Result<SubjectPublicKeyInfo>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/public-key-info.nra#L340)
  A SubjectPublicKeyInfo from an AlgorithmIdentifier and the raw key bytes (checked like `parse`). Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Shared contracts

- [`Std.Crypto` contracts and runtime guarantees](Stdlib-Design#21-stdcrypto)
- [Failure and resource handling](Stdlib-Design#5-core-contracts)
