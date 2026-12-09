# `Std.Crypto.Symmetric.OnlineCipher`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Crypto.Symmetric.OnlineCipher`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Crypto.Symmetric.OnlineCipher`](#exported-declarations)
- [`Std.Crypto` contracts and guarantees](Stdlib-Design#21-stdcrypto)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **OnlineCipher** · [`export const HeaderLength: int = 33`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L66)
  The length of a keyed stream's header: a version byte (1) and a 32-byte salt. Since 0.3.1.
- **OnlineCipher** · [`export let StreamEncryptor = class<K>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L70)
  Seals a stream segment by segment. Tagged `.Final`. Since 0.3.0.
- **OnlineCipher.StreamEncryptor** · [`export let init = func(aead: AeadCipher<K, uint8[list], uint8[list]>, nonce_prefix: uint8[list], associated_data: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L81)
  A stream under the AEAD with the nonce prefix (the AEAD's nonce length less 5 bytes) and the associated data that every segment authenticates: the explicit-prefix form, for a caller whose prefix never repeats under the AEAD's key (see the module). Its `header` is empty.
- **OnlineCipher.StreamEncryptor** · [`export let header = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L102)
  The bytes to send before the first segment: the 33-byte header of a keyed stream, or nothing for an explicit prefix. Since 0.3.1.
- **OnlineCipher.StreamEncryptor** · [`export let seal_segment = func(plaintext: uint8[list], last_segment: bool) -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L107)
  The sealed next segment; `last_segment` marks the final one. A segment after the final one, or a 2^32nd segment, traps. Tagged `.NoDiscard`.
- **OnlineCipher.StreamEncryptor** · [`export let is_ended = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L121)
  Whether the final segment was sealed.
- **OnlineCipher.StreamEncryptor** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L123)
- **OnlineCipher** · [`export let StreamDecryptor = class<K>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L128)
  Opens a stream segment by segment, in order. Tagged `.Final`. Since 0.3.0.
- **OnlineCipher.StreamDecryptor** · [`export let init = func(aead: AeadCipher<K, uint8[list], uint8[list]>, nonce_prefix: uint8[list], associated_data: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L137)
  The decryptor matching a StreamEncryptor with the same AEAD key, prefix and data.
- **OnlineCipher.StreamDecryptor** · [`export let open_segment = func(sealed_bytes: uint8[list], last_segment: bool) -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L150)
  The plaintext of the next segment; `last_segment` says whether the caller's framing shows it is the final one. A segment that fails, a segment after the final one, and every call after a failure give the "crypto.authentication" error. Tagged `.NoDiscard`.
- **OnlineCipher.StreamDecryptor** · [`export let finish = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L171)
  `Ok` once the final segment opened; the "crypto.authentication" error for a stream that was cut short or failed. Tagged `.NoDiscard`.
- **OnlineCipher.StreamDecryptor** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L178)
- **OnlineCipher** · [`export let seal_segments = func<K>(aead: AeadCipher<K, uint8[list], uint8[list]>, nonce_prefix: uint8[list], associated_data: uint8[list], plaintext: uint8[list], segment_length: int) -> uint8[list][list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L184)
  The plaintext cut into segments of `segment_length` bytes (the last may be shorter; an empty plaintext is one empty segment), each sealed. Tagged `.NoDiscard`. Since 0.3.0.
- **OnlineCipher** · [`export let open_segments = func<K>(aead: AeadCipher<K, uint8[list], uint8[list]>, nonce_prefix: uint8[list], associated_data: uint8[list], segments: uint8[list][list]) -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L209)
  The plaintext of a whole stream, or the "crypto.authentication" error. Tagged `.NoDiscard`. Since 0.3.0.
- **OnlineCipher** · [`export let keyed_encryptor = func<K>(key: uint8[list], make: func(uint8[list]) -> AeadCipher<K, uint8[list], uint8[list]>, associated_data: uint8[list]) -> Result<StreamEncryptor<K>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L250)
  A keyed stream under a key derived from `key` and a salt of 32 bytes from the operating system, sealing with the AEAD that `make` builds from key bytes (such as `func(k: uint8[list]) -> AeadCipher<...> => new AesGcm(k)`). Send `header()` before the segments. Fails as Entropy.os_bytes does; a `make` that rejects the key's length traps as the AEAD does. Tagged `.NoDiscard`. Since 0.3.1.
- **OnlineCipher** · [`export let keyed_encryptor_with = func<K>(key: uint8[list], make: func(uint8[list]) -> AeadCipher<K, uint8[list], uint8[list]>, associated_data: uint8[list], random: drbg.ChaCha20Drbg) -> StreamEncryptor<K>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L259)
  `keyed_encryptor` with the salt drawn from `random`: seeded, it repeats a stream for tests; otherwise use `ChaCha20Drbg.fork_safe()`. Tagged `.NoDiscard`. Since 0.3.1.
- **OnlineCipher** · [`export let keyed_decryptor = func<K>(key: uint8[list], make: func(uint8[list]) -> AeadCipher<K, uint8[list], uint8[list]>, header_bytes: uint8[list], associated_data: uint8[list]) -> Result<StreamDecryptor<K>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L274)
  The decryptor of a keyed stream with this header. A header that is not 33 bytes starting with version 1 is a `Parse` error; a header changed in transit gives another key, so the segments fail. Tagged `.NoDiscard`. Since 0.3.1.
- **OnlineCipher** · [`export let seal_segments_keyed = func<K>(key: uint8[list], make: func(uint8[list]) -> AeadCipher<K, uint8[list], uint8[list]>, associated_data: uint8[list], plaintext: uint8[list], segment_length: int, random: drbg.ChaCha20Drbg) -> uint8[list][list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L291)
  A keyed stream of the whole plaintext: the header, then the segments of `seal_segments`. Tagged `.NoDiscard`. Since 0.3.1.
- **OnlineCipher** · [`export let open_segments_keyed = func<K>(key: uint8[list], make: func(uint8[list]) -> AeadCipher<K, uint8[list], uint8[list]>, associated_data: uint8[list], items: uint8[list][list]) -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/symmetric/online-cipher.nra#L305)
  The plaintext of a keyed stream whose first item is the header, or the header's `Parse` error, or "crypto.authentication". Tagged `.NoDiscard`. Since 0.3.1.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is in [the standard library specification, section 21](Stdlib-Design#217-stdcryptosymmetric). What the runtime does not guarantee (constant time, locked memory, erasure of collector copies) is stated at the start of that section.
