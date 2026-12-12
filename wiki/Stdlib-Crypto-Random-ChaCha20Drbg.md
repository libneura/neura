# `Std.Crypto.Random.ChaCha20Drbg`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Crypto.Random.ChaCha20Drbg`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Crypto.Random.ChaCha20Drbg`](#exported-declarations)
- [`Std.Crypto` contracts and guarantees](Stdlib-Design#21-stdcrypto)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **ChaCha20Drbg** · [`export const ChaCha20Drbg = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L37)
  A ChaCha20 generator. Seeded from caller bytes it is reproducible; `from_entropy` seeds it from the operating system. A fork-safe generator (`fork_safe`) checks Entropy.fork_generation before every output and reseeds from the operating system when it changes. It traps on a failed observation or reseed before producing output. Tagged `.NotThreadSafe`. Since 0.3.0.
- **ChaCha20Drbg.ChaCha20Drbg** · [`export const init = func(seed: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L46)
  A generator seeded with the bytes; a seed shorter than 32 bytes traps with "invalid argument: seed must be at least 32 bytes".
- **ChaCha20Drbg.ChaCha20Drbg** · [`export const reseed = func(material: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L55)
  Mixes more material into the key. Traps with "invalid state: generator wiped" after `wipe`.
- **ChaCha20Drbg.ChaCha20Drbg** · [`export const reseed_from_entropy = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L64)
  Mixes 32 bytes from the operating system into the key. Traps after `wipe`. Tagged `.NoDiscard`.
- **ChaCha20Drbg.ChaCha20Drbg** · [`export const fill = func(count: int) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L87)
  `count` random bytes. A negative count traps, and so does every call after `wipe`.
- **ChaCha20Drbg.ChaCha20Drbg** · [`export const next_uint32 = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L114)
  Four random bytes, little-endian.
- **ChaCha20Drbg.ChaCha20Drbg** · [`export const next_uint64 = func -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L117)
  Eight random bytes, little-endian.
- **ChaCha20Drbg.ChaCha20Drbg** · [`export const next_below = func(bound: int) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L121)
  Uniform in 0 up to but excluding `bound`, by rejection of 32-bit draws above the largest multiple of `bound`. A bound below 1 traps.
- **ChaCha20Drbg.ChaCha20Drbg** · [`export const wipe = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L136)
  Overwrites the key. The generator stays wiped: every later `fill`, `next_uint32`, `next_uint64`, `next_below`, `reseed` and `reseed_from_entropy` traps with "invalid state: generator wiped".
- **ChaCha20Drbg.ChaCha20Drbg** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L149)
  A fixed placeholder, never the key.
- **ChaCha20Drbg** · [`export let from_entropy = func -> Result<ChaCha20Drbg>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L154)
  A generator seeded with 32 bytes from the operating system. Fails as Entropy.os_bytes does. Tagged `.NoDiscard`. Since 0.3.0.
- **ChaCha20Drbg** · [`export let fork_safe = func -> Result<ChaCha20Drbg>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/random/cha-cha20-drbg.nra#L170)
  A generator seeded from the operating system that checks for fork and VM clones before every output (see the class). Requires the entropy capability throughout use. Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is in [the standard library specification, section 21](Stdlib-Design#213-stdcryptorandom). What the runtime does not guarantee (constant time, locked memory, erasure of collector copies) is stated at the start of that section.
