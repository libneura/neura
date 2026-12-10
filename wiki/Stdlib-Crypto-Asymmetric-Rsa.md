# `Std.Crypto.Asymmetric.Rsa`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import `Std.Crypto.Asymmetric.Rsa` to use this module. The [package specification](Stdlib-Design#218-stdcryptoasymmetric) describes the supported profile. The [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra) defines the implementation.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Rsa** · [`export const MaxExponentBits: int = 33`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L38)
  The most bits a public exponent may have. Since 0.3.1.
- **Rsa** · [`export const RsaPublicKey = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L82)
  An RSA public key (n, e). Equal keys have equal numbers. Since 0.3.0.
- **Rsa.RsaPublicKey** · [`export const init = func(modulus: uint8[list], exponent: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L90)
  The key of the big-endian n and e. A modulus outside 1024 to 16384 bits, an even modulus, or an exponent that is even, below 3, not below n or longer than 33 bits traps (use `parse_public_key` for outside input).
- **Rsa.RsaPublicKey** · [`export const bits = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L100)
  The bit length of n.
- **Rsa.RsaPublicKey** · [`export const modulus = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L104)
  n as big-endian bytes without leading zeros. Tagged `.NoDiscard`.
- **Rsa.RsaPublicKey** · [`export const exponent = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L108)
  e as big-endian bytes without leading zeros. Tagged `.NoDiscard`.
- **Rsa.RsaPublicKey** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L110)
- **Rsa.RsaPublicKey** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L117)
- **Rsa.RsaPublicKey** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L125)
- **Rsa** · [`export const RsaPrivateKey = class implements PrivateKey<RsaPrivateKey>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L132)
  An RSA private key in CRT form. `expose` gives the concatenated big-endian numbers d, p, q, dP, dQ and qInv, each of n's byte length (or half of it for the last five), in secret memory. `to_string` never prints them. Since 0.3.0.
- **Rsa.RsaPrivateKey** · [`export last public_key: RsaPublicKey`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L134)
  The public key.
- **Rsa.RsaPrivateKey** · [`export const init = func(modulus: uint8[list], exponent: uint8[list], private_exponent: uint8[list], prime_p: uint8[list], prime_q: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L142)
  The key of n, e, d, p and q (big-endian); dP, dQ and qInv are computed. Numbers that are not a consistent key trap (use `parse_private_key` for outside input).
- **Rsa.RsaPrivateKey** · [`export const expose = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L169)
- **Rsa.RsaPrivateKey** · [`export const wipe = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L172)
  Disables private operations and zeros the serialized secret and the directly held CRT buffers. Already-created signers and decryptors share this state. The runtime does not guarantee memory erasure.
- **Rsa.RsaPrivateKey** · [`export const is_wiped = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L177)
- **Rsa.RsaPrivateKey** · [`export const lock = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L182)
  Moves the serialized key into locked memory and overwrites the CRT numbers the key held for its private operations; from then on each operation, through this key or a signer or decryptor made from it, reads them from the locked copy and overwrites its working copy afterwards. The runtime does not guarantee memory erasure, and the collector may keep copies.
- **Rsa.RsaPrivateKey** · [`export const public_key_bytes = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L188)
  n || e as big-endian bytes, n padded to its byte length (the public numbers are not secret).
- **Rsa.RsaPrivateKey** · [`export const bits = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L195)
  The bit length of n.
- **Rsa.RsaPrivateKey** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L198)
  A fixed placeholder for the private key.
- **Rsa** · [`export let parse_public_key = func(modulus: uint8[list], exponent: uint8[list]) -> Result<RsaPublicKey>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L332)
  A public key from outside the program. Unusable numbers are `Custom` code `crypto.invalid_key`; a modulus below 2048 bits under a policy that denies `Rsa1024` is `Custom` code `crypto.policy`. Tagged `.NoDiscard`. Since 0.3.0.
- **Rsa** · [`export let parse_private_key = func(modulus: uint8[list], exponent: uint8[list], private_exponent: uint8[list], prime_p: uint8[list], prime_q: uint8[list], exponent_p: uint8[list], exponent_q: uint8[list], coefficient: uint8[list]) -> Result<RsaPrivateKey>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L353)
  A private key from outside the program: n, e, d, p, q and the optional dP, dQ, qInv (pass empty lists to compute them). Numbers that are not a consistent key are `Custom` code `crypto.invalid_key`, never a trap: p and q must be distinct odd factors of n above 1 that each fit in half of n's byte length (rounded up), as FIPS 186-5 key generation makes them, 0 < d < n, and given CRT values must be dP = d mod (p - 1), dQ = d mod (q - 1) and qInv < p. Leading zero bytes are ignored. A modulus below 2048 bits under a policy that denies `Rsa1024` is `Custom` code `crypto.policy`. Tagged `.NoDiscard`. Since 0.3.0.
- **Rsa** · [`export let generate_key_pair = func(bits: int) -> Result<RsaPrivateKey>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/rsa.nra#L584)
  A new key of `bits` bits (2048, 3072 or 4096; another size traps) with e = 65537, from `Entropy.os_bytes` or from the given generator (deterministic for a seeded one). Fails when the entropy source fails, or with `Custom` code `crypto.key_generation` after FIPS 186-5's bound on attempts. Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Shared contracts

- [`Std.Crypto` contracts and runtime guarantees](Stdlib-Design#21-stdcrypto)
- [Failure and resource handling](Stdlib-Design#5-core-contracts)
