# `Std.Crypto.Kdf.PasswordHash`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Crypto.Kdf.PasswordHash`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Crypto.Kdf.PasswordHash`](#exported-declarations)
- [`Std.Crypto` contracts and guarantees](Stdlib-Design#21-stdcrypto)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **PasswordHash** · [`export let hash_password = func(password: uint8[list], salt: uint8[list], params: argon2.Argon2Params) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L20)
  `$argon2id$v=19$m=<m>,t=<t>,p=<p>$<salt>$<hash>` for the password. Tagged `.NoDiscard`. Since 0.3.0.
- **PasswordHash** · [`export let hash_password_scrypt = func(password: uint8[list], salt: uint8[list], log2_n: int, r: int, p: int, length: int) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L28)
  `$scrypt$ln=<log2 N>,r=<r>,p=<p>$<salt>$<hash>` for the password, with a hash of `length` bytes. Tagged `.NoDiscard`. Since 0.3.0.
- **PasswordHash** · [`export let VerifyLimits = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L44)
  Ceilings on the costs that `verify_password` accepts from a stored string. A string is a verifier that a database, an import or a peer supplies, so its costs are input: past any ceiling `verify_password` fails with "crypto.unsupported" before it allocates or hashes anything. The defaults are several times RFC 9106's second recommendation for Argon2id (64 MiB, 3 passes, 4 lanes) and the OWASP password storage settings (Argon2id at most 46 MiB, scrypt N = 2^17 with r = 8); set a field to accept more or less. Tagged `.Final`. Since 0.3.1.
- **PasswordHash.VerifyLimits** · [`export let max_encoded_length: int = 512`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L46)
  The most characters of the whole PHC string.
- **PasswordHash.VerifyLimits** · [`export let max_salt_length: int = 64`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L48)
  The most salt bytes.
- **PasswordHash.VerifyLimits** · [`export let max_hash_length: int = 128`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L50)
  The most hash bytes.
- **PasswordHash.VerifyLimits** · [`export let min_hash_length: int = 16`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L54)
  The fewest hash bytes. A shorter stored hash matches a wrong password too often to verify one: scrypt's output for a length is the start of its output for any longer length, so a stored hash cut to a few bytes would otherwise still verify, with as many bits of protection as bytes left times 8.
- **PasswordHash.VerifyLimits** · [`export let max_memory_kib: int = 262144`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L56)
  The most working memory in KiB: Argon2id's m, and scrypt's 128 * r * (N + p) bytes.
- **PasswordHash.VerifyLimits** · [`export let max_argon2_iterations: int = 16`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L58)
  The most Argon2id passes (t).
- **PasswordHash.VerifyLimits** · [`export let max_argon2_parallelism: int = 64`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L60)
  The most Argon2id lanes (p).
- **PasswordHash.VerifyLimits** · [`export let max_scrypt_parallelism: int = 16`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L62)
  The most scrypt parallel ROMix runs (p), each of which takes the whole work of N and r.
- **PasswordHash.VerifyLimits** · [`export let init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L65)
  The default limits.
- **PasswordHash.VerifyLimits** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L67)
- **PasswordHash** · [`export let verify_password = func(password: uint8[list], encoded: string) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L155)
  Whether the password matches a PHC string of `argon2id` (version 19, parameters `m`, `t` and `p`) or `scrypt` (parameters `ln`, `r` and `p`), under the given VerifyLimits or the default ones. A malformed or non-canonical string fails with a `Parse` error; another function, a parameter the function does not define, parameters out of range or past the limits fail with a Custom error of code "crypto.unsupported". Every check is made before any hashing. Tagged `.NoDiscard`. Since 0.3.0.
- **PasswordHash** · [`export let needs_rehash = func(encoded: string, wanted: argon2.Argon2Params) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/kdf/password-hash.nra#L245)
  Whether a stored hash should be recomputed with `wanted` at the next successful login: true when the string does not parse, is not Argon2id version 19, or has any parameter or hash length other than `wanted`'s. Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is in [the standard library specification, section 21](Stdlib-Design#216-stdcryptokdf). What the runtime does not guarantee (constant time, locked memory, erasure of collector copies) is stated at the start of that section.
