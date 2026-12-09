# `Std.Crypto.Pki.CrLite`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import `Std.Crypto.Pki.CrLite` to use this module. The [package specification](Stdlib-Design#2110-stdcryptopki) describes the supported profile. The [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra) defines the implementation.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **CrLite** · [`export let CascadeHash = enum (MurmurHash3, Sha256Low32, Sha256Counter)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L30)
  The hash of a cascade's layers. Since 0.3.0.
- **CrLite** · [`export let Decision = enum (Revoked, NotRevoked, NotCovered)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L34)
  The revocation decision for one certificate. Since 0.3.0.
- **CrLite** · [`export const MaxHashCount: int = 32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L40)
  The most hash functions a layer may use. filter-cascade gives a layer ceil(log2(1 / p)) functions for a false-positive rate p, so 32 stands for p = 2^-32, far below any rate a cascade is built with; a lookup then derives at most 32 indices in each of at most 255 layers. Since 0.3.1.
- **CrLite** · [`export let BloomLayer = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L44)
  One Bloom filter layer. Tagged `.Final`. Since 0.3.0.
- **CrLite.BloomLayer** · [`export last size: uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L46)
  The number of bits.
- **CrLite.BloomLayer** · [`export last hash_count: uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L47)
- **CrLite.BloomLayer** · [`export last bits: uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L48)
- **CrLite.BloomLayer** · [`export let init = func(bit_count: uint32, hashes: uint32, data: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L50)
- **CrLite.BloomLayer** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L59)
  Whether the bit count, hash count and bytes match. Tagged `.NoDiscard`. Since 0.3.0.
- **CrLite.BloomLayer** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L69)
  A hash of the layer dimensions and bytes. Tagged `.NoDiscard`. Since 0.3.0.
- **CrLite.BloomLayer** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L72)
- **CrLite** · [`export let FilterCascade = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L77)
  A parsed filter cascade. Compared by its encoding. Tagged `.Final`. Since 0.3.0.
- **CrLite.FilterCascade** · [`export last version: int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L78)
- **CrLite.FilterCascade** · [`export last inverted: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L79)
- **CrLite.FilterCascade** · [`export last salt: uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L80)
- **CrLite.FilterCascade** · [`export last hash: CascadeHash`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L81)
- **CrLite.FilterCascade** · [`export last layers: BloomLayer[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L82)
- **CrLite.FilterCascade** · [`export last encoded: uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L83)
- **CrLite.FilterCascade** · [`export let init = func(format_version: int, is_inverted: bool, salt_bytes: uint8[list], algorithm: CascadeHash, filters: BloomLayer[list], bytes: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L85)
- **CrLite.FilterCascade** · [`export let has = func(key: uint8[list]) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L96)
  Whether the key is in the cascade.
- **CrLite.FilterCascade** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L117)
- **CrLite.FilterCascade** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L132)
- **CrLite.FilterCascade** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L134)
- **CrLite** · [`export let parse = func(bytes: uint8[list]) -> Result<FilterCascade>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L260)
  Parses a cascade. A version other than 1 or 2, an inverted flag other than 0 or 1, a layer whose bits run past the input, a layer of 0 bits, a layer with no hash function or more than `MaxHashCount`, irregular layer numbers (a layer number is one byte, so there are at most 255 layers), mixed hash algorithms, an unknown algorithm, or no layer at all is a `Parse` error. Tagged `.NoDiscard`. Since 0.3.0.
- **CrLite** · [`export let key_of = func(certificate: Certificate, issuer: Certificate) -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L331)
  The CRLite key: SHA-256 of the issuer's SubjectPublicKeyInfo, then the serial's content bytes, both read from the certificates' encodings. An encoding that does not parse is an invalid argument. Tagged `.NoDiscard`. Since 0.3.0.
- **CrLite** · [`export let check = func(cascade: FilterCascade, certificate: Certificate, issuer: Certificate, covered_issuers: uint8[list][list]) -> Decision`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/cr-lite.nra#L366)
  The decision for the certificate: `NotCovered` unless SHA-256 of its issuer's SubjectPublicKeyInfo is in `covered_issuers` (empty means the caller vouches that the filter covers the issuer), else `Revoked` when the cascade holds its key, else `NotRevoked`. The cascade must hold the revoked certificates. The cascade, the certificate and the issuer are read from their encodings; an encoding that does not parse is an invalid argument. Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Shared contracts

- [`Std.Crypto` contracts and runtime guarantees](Stdlib-Design#21-stdcrypto)
- [Failure and resource handling](Stdlib-Design#5-core-contracts)
