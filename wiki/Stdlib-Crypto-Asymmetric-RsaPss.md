# `Std.Crypto.Asymmetric.RsaPss`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import `Std.Crypto.Asymmetric.RsaPss` to use this module. The [package specification](Stdlib-Design#218-stdcryptoasymmetric) describes the supported profile. The [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra) defines the implementation.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **RsaPss** · [`export const RsaPssSigner = class implements Signer<rsa.RsaPrivateKey, List<uint8>>, Verifier<rsa.RsaPublicKey, List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L34)
  Signs with RSASSA-PSS; it also verifies against the matching public key. Since 0.3.0.
- **RsaPss.RsaPssSigner** · [`export last hash: Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L38)
  The hash of the message and of MGF1.
- **RsaPss.RsaPssSigner** · [`export last salt_length: int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L40)
  The salt length in bytes.
- **RsaPss.RsaPssSigner** · [`export const init = func(private_key: rsa.RsaPrivateKey)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L46)
  A signer with SHA-256 and a 32-byte salt, or the given hash and salt length (from 0), with salts from `Entropy.os_bytes`, or from the given generator. Another hash or a negative salt length traps.
- **RsaPss.RsaPssSigner** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L75)
  `Algorithm.RsaPss`.
- **RsaPss.RsaPssSigner** · [`export const public_key = func -> rsa.RsaPublicKey`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L78)
  The public key.
- **RsaPss.RsaPssSigner** · [`export const sign_with_salt = func(message: List<uint8>, salt: List<uint8>) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L83)
  The signature with the given salt. Fails when no blinding factor can be drawn or the private operation's check fails. A wiped key or a salt of the wrong length traps. Tagged `.NoDiscard`.
- **RsaPss.RsaPssSigner** · [`export const try_sign = func(message: List<uint8>) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L101)
  The signature with a fresh salt. Fails when the entropy source or the private operation's check fails. A wiped key traps before requesting a salt. Tagged `.NoDiscard`.
- **RsaPss.RsaPssSigner** · [`export const sign = func(message: List<uint8>) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L116)
  The signature with a fresh salt. Traps with `unavailable: ...` when `try_sign` fails.
- **RsaPss.RsaPssSigner** · [`export const verify = func(message: List<uint8>, signature: List<uint8>) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L128)
  Whether the signature is valid for the message under the matching public key.
- **RsaPss.RsaPssSigner** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L131)
- **RsaPss** · [`export const RsaPssVerifier = class implements Verifier<rsa.RsaPublicKey, List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L136)
  Verifies RSASSA-PSS signatures under a public key. Since 0.3.0.
- **RsaPss.RsaPssVerifier** · [`export last hash: Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L139)
  The hash of the message.
- **RsaPss.RsaPssVerifier** · [`export last mask_hash: Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L143)
  The digest used by MGF1. Since 0.3.0.
- **RsaPss.RsaPssVerifier** · [`export last salt_length: int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L145)
  The salt length, or -1 for any.
- **RsaPss.RsaPssVerifier** · [`export const init = func(public_key: rsa.RsaPublicKey)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L151)
  A verifier with SHA-256 and a 32-byte salt, or the given digest and salt length (-1 accepts any). MGF1 uses the message digest unless an explicit MGF1 digest is supplied. Since 0.3.0.
- **RsaPss.RsaPssVerifier** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L183)
  `Algorithm.RsaPss`.
- **RsaPss.RsaPssVerifier** · [`export const public_key = func -> rsa.RsaPublicKey`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L186)
  The public key.
- **RsaPss.RsaPssVerifier** · [`export const verify = func(message: List<uint8>, signature: List<uint8>) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L189)
  Whether the signature is valid for the message.
- **RsaPss.RsaPssVerifier** · [`export const verify_digest = func(digest: List<uint8>, signature: List<uint8>) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L194)
  Whether the signature is valid for a digest computed elsewhere. Tagged `.NoDiscard`.
- **RsaPss.RsaPssVerifier** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa-pss.nra#L208)
<!-- END SOURCE API -->

## Shared contracts

- [`Std.Crypto` contracts and runtime guarantees](Stdlib-Design#21-stdcrypto)
- [Failure and resource handling](Stdlib-Design#5-core-contracts)
