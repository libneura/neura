# `Std.Crypto.Hash.Sha2`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Crypto.Hash.Sha2`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Crypto.Hash.Sha2`](#exported-declarations)
- [`Std.Crypto` contracts and guarantees](Stdlib-Design#21-stdcrypto)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Sha2** · [`export const Sha224 = class implements StreamingDigest<Sha224>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L19)
  A running SHA-224 digest. `finish` returns 28 bytes; an `update` or `finish` after it traps with "invalid state: digest finished". Since 0.3.0.
- **Sha2.Sha224** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L24)
  Checks the policy.
- **Sha2.Sha224** · [`export static const create = func() -> Sha224`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L29)
  A new digest with no bytes added.
- **Sha2.Sha224** · [`export static const output_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L32)
  28.
- **Sha2.Sha224** · [`export static const block_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L35)
  64.
- **Sha2.Sha224** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L38)
  `Algorithm.Sha224`.
- **Sha2.Sha224** · [`export const update = func(bytes: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L41)
  Adds the bytes to the message.
- **Sha2.Sha224** · [`export const finish = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L46)
  Pads the message, ends the digest, and returns the 28-byte hash.
- **Sha2.Sha224** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L48)
- **Sha2** · [`export let sha224 = func(bytes: List<uint8>) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L53)
  The SHA-224 hash of the bytes. Tagged `.NoDiscard`. Since 0.3.0.
- **Sha2** · [`export const Sha256 = class implements StreamingDigest<Sha256>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L62)
  A running SHA-256 digest. `finish` returns 32 bytes; an `update` or `finish` after it traps with "invalid state: digest finished". Since 0.3.0.
- **Sha2.Sha256** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L67)
  Checks the policy.
- **Sha2.Sha256** · [`export static const create = func() -> Sha256`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L72)
  A new digest with no bytes added.
- **Sha2.Sha256** · [`export static const output_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L75)
  32.
- **Sha2.Sha256** · [`export static const block_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L78)
  64.
- **Sha2.Sha256** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L81)
  `Algorithm.Sha256`.
- **Sha2.Sha256** · [`export const update = func(bytes: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L84)
  Adds the bytes to the message.
- **Sha2.Sha256** · [`export const finish = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L89)
  Pads the message, ends the digest, and returns the 32-byte hash.
- **Sha2.Sha256** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L91)
- **Sha2** · [`export let sha256 = func(bytes: List<uint8>) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L96)
  The SHA-256 hash of the bytes. Tagged `.NoDiscard`. Since 0.3.0.
- **Sha2** · [`export const Sha384 = class implements StreamingDigest<Sha384>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L104)
  A running SHA-384 digest. `finish` returns 48 bytes; an `update` or `finish` after it traps with "invalid state: digest finished". Since 0.3.0.
- **Sha2.Sha384** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L109)
  Checks the policy.
- **Sha2.Sha384** · [`export static const create = func() -> Sha384`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L114)
  A new digest with no bytes added.
- **Sha2.Sha384** · [`export static const output_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L117)
  48.
- **Sha2.Sha384** · [`export static const block_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L120)
  128.
- **Sha2.Sha384** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L123)
  `Algorithm.Sha384`.
- **Sha2.Sha384** · [`export const update = func(bytes: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L126)
  Adds the bytes to the message.
- **Sha2.Sha384** · [`export const finish = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L131)
  Pads the message, ends the digest, and returns the 48-byte hash.
- **Sha2.Sha384** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L133)
- **Sha2** · [`export let sha384 = func(bytes: List<uint8>) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L138)
  The SHA-384 hash of the bytes. Tagged `.NoDiscard`. Since 0.3.0.
- **Sha2** · [`export const Sha512 = class implements StreamingDigest<Sha512>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L147)
  A running SHA-512 digest. `finish` returns 64 bytes; an `update` or `finish` after it traps with "invalid state: digest finished". Since 0.3.0.
- **Sha2.Sha512** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L152)
  Checks the policy.
- **Sha2.Sha512** · [`export static const create = func() -> Sha512`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L157)
  A new digest with no bytes added.
- **Sha2.Sha512** · [`export static const output_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L160)
  64.
- **Sha2.Sha512** · [`export static const block_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L163)
  128.
- **Sha2.Sha512** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L166)
  `Algorithm.Sha512`.
- **Sha2.Sha512** · [`export const update = func(bytes: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L169)
  Adds the bytes to the message.
- **Sha2.Sha512** · [`export const finish = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L174)
  Pads the message, ends the digest, and returns the 64-byte hash.
- **Sha2.Sha512** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L176)
- **Sha2** · [`export let sha512 = func(bytes: List<uint8>) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L181)
  The SHA-512 hash of the bytes. Tagged `.NoDiscard`. Since 0.3.0.
- **Sha2** · [`export const Sha512_256 = class implements StreamingDigest<Sha512_256>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L190)
  A running SHA-512/256 digest. `finish` returns 32 bytes; an `update` or `finish` after it traps with "invalid state: digest finished". Since 0.3.0.
- **Sha2.Sha512_256** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L195)
  Checks the policy.
- **Sha2.Sha512_256** · [`export static const create = func() -> Sha512_256`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L200)
  A new digest with no bytes added.
- **Sha2.Sha512_256** · [`export static const output_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L203)
  32.
- **Sha2.Sha512_256** · [`export static const block_length = func() -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L206)
  128.
- **Sha2.Sha512_256** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L209)
  `Algorithm.Sha512_256`.
- **Sha2.Sha512_256** · [`export const update = func(bytes: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L212)
  Adds the bytes to the message.
- **Sha2.Sha512_256** · [`export const finish = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L217)
  Pads the message, ends the digest, and returns the 32-byte hash.
- **Sha2.Sha512_256** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L219)
- **Sha2** · [`export let sha512_256 = func(bytes: List<uint8>) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/hash/sha2.nra#L224)
  The SHA-512/256 hash of the bytes. Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is in [the standard library specification, section 21](Stdlib-Design#214-stdcryptohash). What the runtime does not guarantee (constant time, locked memory, erasure of collector copies) is stated at the start of that section.
