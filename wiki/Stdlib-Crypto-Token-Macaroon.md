# `Std.Crypto.Token.Macaroon`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import `Std.Crypto.Token.Macaroon` to use this module. The [package specification](Stdlib-Design#2111-stdcryptotoken) describes the supported profile. The [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra) defines the implementation.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Macaroon** · [`export const WireFormat = enum (V1, V2)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L29)
  The supported binary wire encodings. Since 0.3.0.
- **Macaroon** · [`export const Macaroon = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L34)
  An immutable bearer token. Treat its serialization as a credential. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const location = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L52)
  A copy of the unauthenticated location hint. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const identifier = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L57)
  A copy of the token identifier. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const caveat_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L62)
  The number of attached caveats. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const caveat_identifier = func(index: int) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L68)
  A copy of the caveat identifier, which is the predicate for a first-party caveat. An index outside the caveat list traps with invalid argument. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const caveat_location = func(index: int) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L74)
  A copy of the third-party location hint, empty when absent. An index outside the caveat list traps with invalid argument. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const needs_discharge = func(index: int) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L80)
  Whether the caveat must be discharged before use. An index outside the caveat list traps with invalid argument. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const add_first_party = func(predicate: List<uint8>) -> Macaroon`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L86)
  Attenuates the token with one first-party predicate. The source token is unchanged. An empty predicate, an oversized field or too many caveats traps with invalid argument. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const add_third_party = func(location: List<uint8>, identifier: List<uint8>, caveat_key: List<uint8>) -> Result<Macaroon>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L95)
  Attenuates with a third-party caveat and a fresh 24-byte OS nonce. Entropy failures are returned. Choose an unpredictable caveat key and pass it directly to the third party by a secure channel. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const add_third_party_with_nonce = func(location: List<uint8>, identifier: List<uint8>, caveat_key: List<uint8>, nonce: List<uint8>) -> Macaroon`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L106)
  Attenuates with one third-party caveat using a caller-supplied 24-byte nonce. Use a fresh nonce every time. An invalid length or too many caveats traps with invalid argument. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const bind = func(discharge: Macaroon) -> Macaroon`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L136)
  Binds a discharge to this root token. Bind only after adding every caveat; bind all discharges, including nested ones, to the same final root. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const verify = func(root_key: List<uint8>, discharges: List<Macaroon>, check: func(List<uint8>) -> bool) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L145)
  Verifies the root signature and every bound discharge, then requires the supplied checker to accept every authenticated first-party predicate. A missing discharge, multiple discharges for one identifier or a cyclic discharge chain fails closed. The bounds are 256 supplied discharges, depth 32 and 4096 visited caveats. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const serialize = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L167)
  The compact v2 binary wire format as unpadded base64url. Pass a format explicitly to serialize as libmacaroons v1. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export const serialize_binary = func(format: WireFormat) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L173)
  The binary v1 or v2 wire bytes before base64url encoding. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon.Macaroon** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L183)
  Whether the tokens have the same wire fields and signature. Since 0.3.0.
- **Macaroon.Macaroon** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L194)
  The hash of the canonical v2 encoding. Since 0.3.0.
- **Macaroon.Macaroon** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L199)
  A fixed placeholder for the bearer credential. Since 0.3.0.
- **Macaroon** · [`export let create = func(location: List<uint8>, root_key: List<uint8>, identifier: List<uint8>) -> Macaroon`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L300)
  Issues a root macaroon or a discharge with the given identifier and root key. The root key and identifier must be nonempty and each wire field must be at most 32767 bytes. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon** · [`export let parse = func(token: string) -> Result<Macaroon>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L316)
  Parses base64url binary v1 or v2. Decode does not authorize the token. Invalid or noncanonical framing returns crypto.token. Tagged `.NoDiscard`. Since 0.3.0.
- **Macaroon** · [`export let parse_binary = func(bytes: List<uint8>) -> Result<Macaroon>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/token/macaroon.nra#L322)
  Parses binary v1 or v2 wire bytes. Malformed input returns crypto.token. Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Shared contracts

- [`Std.Crypto` contracts and runtime guarantees](Stdlib-Design#21-stdcrypto)
- [Failure and resource handling](Stdlib-Design#5-core-contracts)
