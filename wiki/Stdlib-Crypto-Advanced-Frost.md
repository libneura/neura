# `Std.Crypto.Advanced.Frost`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import `Std.Crypto.Advanced.Frost` to use this module. The [package specification](Stdlib-Design#2113-stdcryptoadvanced) describes the supported profile. The [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra) defines the implementation.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Frost** · [`export let Suite = core.Suite`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L32)
  RFC 9591 ciphersuites. The overloads without a suite use ristretto255 and SHA-512. Since 0.3.0.
- **Frost** · [`export const Member = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L42)
  An enrolled participant's public verification key and identifier. Since 0.3.0.
- **Frost.Member** · [`export last suite: Suite`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L46)
  The ciphersuite that gives this value its wire format. Since 0.3.0.
- **Frost.Member** · [`export const identifier = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L64)
  A copy of the canonical nonzero scalar identifier. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.Member** · [`export const public_key = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L69)
  A copy of the canonical verification key encoding. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.Member** · [`export const to_bytes = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L74)
  The suite-encoded identifier followed by the public verification key. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.Member** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L82)
  Whether the identifier and public key both match. Since 0.3.0.
- **Frost.Member** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L88)
  A hash of the identifier and public key. Since 0.3.0.
- **Frost.Member** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L93)
  The public member type. Since 0.3.0.
- **Frost** · [`export const Commitment = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L99)
  One public round-one commitment, identified by its participant. Since 0.3.0.
- **Frost.Commitment** · [`export last suite: Suite`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L103)
  The ciphersuite that gives this value its wire format. Since 0.3.0.
- **Frost.Commitment** · [`export const identifier = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L122)
  A copy of the participant's canonical scalar identifier. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.Commitment** · [`export const to_bytes = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L127)
  The RFC 9591 encoding of one commitment entry, identifier || hiding || binding. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.Commitment** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L136)
  Whether the three canonical encodings match. Since 0.3.0.
- **Frost.Commitment** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L142)
  A hash of the encoded commitment. Since 0.3.0.
- **Frost.Commitment** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L147)
  The public commitment type. Since 0.3.0.
- **Frost** · [`export const SignatureShare = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L153)
  The public scalar output of one signer in round two. Since 0.3.0.
- **Frost.SignatureShare** · [`export last suite: Suite`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L157)
  The ciphersuite that gives this value its wire format. Since 0.3.0.
- **Frost.SignatureShare** · [`export const identifier = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L172)
  A copy of the signer's canonical scalar identifier. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SignatureShare** · [`export const scalar = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L177)
  A copy of the suite-encoded signature scalar. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SignatureShare** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L182)
  Whether the identifier and signature scalar both match. Since 0.3.0.
- **Frost.SignatureShare** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L192)
  A hash of the identifier and signature scalar. Since 0.3.0.
- **Frost.SignatureShare** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L198)
  The public share type. Since 0.3.0.
- **Frost** · [`export const SigningGroup = class implements Verifier<List<uint8>, List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L204)
  A group's authenticated public key, threshold and roster. Since 0.3.0.
- **Frost.SigningGroup** · [`export last suite: Suite`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L208)
  The ciphersuite that gives this value its wire format. Since 0.3.0.
- **Frost.SigningGroup** · [`export last threshold: int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L217)
  The minimum number of signing members. Since 0.3.0.
- **Frost.SigningGroup** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L235)
  `Algorithm.Frost`. Since 0.3.0.
- **Frost.SigningGroup** · [`export const public_key = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L240)
  A copy of the group public key encoding. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningGroup** · [`export const member_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L245)
  The number of enrolled members. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningGroup** · [`export const member_at = func(index: int) -> Member`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L250)
  The member at a zero-based roster index. An invalid index traps with invalid argument. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningGroup** · [`export const verify = func(message: List<uint8>, signature: List<uint8>) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L273)
  Verifies the canonical Schnorr signature for this suite and the exact message. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningGroup** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L279)
  Whether public key, threshold and ordered roster match. Since 0.3.0.
- **Frost.SigningGroup** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L298)
  A hash of the key, threshold and roster. Since 0.3.0.
- **Frost.SigningGroup** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L309)
  The threshold and number of members. Since 0.3.0.
- **Frost** · [`export const NonceState = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L315)
  One-use, private round-one nonce state. Tagged `.NotThreadSafe`. Since 0.3.0.
- **Frost.NonceState** · [`export const commitment = func -> Commitment`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L330)
  The public round-one commitment to send to the coordinator. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.NonceState** · [`export const is_used = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L335)
  Whether this state has already been consumed or wiped. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.NonceState** · [`export const wipe = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L340)
  Wipes nonce storage and makes the state unusable. Since 0.3.0.
- **Frost.NonceState** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L358)
  A fixed placeholder for the nonce pair. Since 0.3.0.
- **Frost** · [`export const SigningShare = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L364)
  An enrolled signing share and its nonce reuse guard. Keep each share in one task. Tagged `.NotThreadSafe`. Since 0.3.0.
- **Frost.SigningShare** · [`export const verification_share = func -> Member`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L381)
  The public verification data for this signer. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningShare** · [`export const export_share = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L386)
  A private copy for trusted provisioning. Using a wiped signing share traps. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningShare** · [`export const is_wiped = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L391)
  Whether the signing share has been wiped. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningShare** · [`export const wipe = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L396)
  Wipes the held signing share. Since 0.3.0.
- **Frost.SigningShare** · [`export const commit = func -> Result<NonceState>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L404)
  Generates round-one state using 64 fresh bytes from the operating system. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningShare** · [`export const commit_with_drbg = func(generator: drbg.ChaCha20Drbg) -> Result<NonceState>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L414)
  Generates round-one state using a caller's generator. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningShare** · [`export const commit_with_randomness = func(randomness: List<uint8>) -> Result<NonceState>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L431)
  Deterministic round one for known answers. The two 32-byte halves are independent inputs to H3. Never reuse either half with the same share. A different length traps. Repeated or zero nonces return `crypto.frost_nonce`. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningShare** · [`export const sign_share = func(nonce: NonceState, round: SigningRound, approved_message: List<uint8>) -> Result<SignatureShare>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L477)
  Consumes the nonce state before checking the signing transcript and the locally approved message. The transcript must contain this signer's exact round-one commitment. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningShare** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L529)
  A fixed placeholder for private signing material. Since 0.3.0.
- **Frost** · [`export const SigningRound = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L554)
  One coordinator transcript for a validated signing set and message. Since 0.3.0.
- **Frost.SigningRound** · [`export const signer_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L595)
  The number of commitments selected in this signing round. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningRound** · [`export const group_commitment = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L600)
  A copy of the aggregate round-one commitment. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningRound** · [`export const verify_share = func(share: SignatureShare) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L605)
  Whether the signature share belongs to this transcript and satisfies the RFC equation. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningRound** · [`export const aggregate = func(shares: List<SignatureShare>) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L618)
  Verifies every selected signer exactly once, sums their shares and verifies the final Schnorr signature. Missing, unknown, repeated or invalid shares return `crypto.frost_share`. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningRound** · [`export const message = func -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L649)
  A copy of the agreed signing message. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.SigningRound** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L654)
  Whether group, message and ordered commitments match. Since 0.3.0.
- **Frost.SigningRound** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L672)
  A hash of the group, message and ordered commitments. Since 0.3.0.
- **Frost.SigningRound** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L683)
  The transcript type and signing set size. Since 0.3.0.
- **Frost** · [`export const DealerPackage = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L689)
  Private shares and public configuration produced by a trusted dealer. Tagged `.NotThreadSafe`. Since 0.3.0.
- **Frost.DealerPackage** · [`export const signing_group = func -> SigningGroup`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L702)
  The authenticated public configuration to distribute. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.DealerPackage** · [`export const share_at = func(index: int) -> SigningShare`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L707)
  The private signing share at a zero-based roster index. An invalid index traps. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost.DealerPackage** · [`export const wipe = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L717)
  Wipes the signing shares the package still holds, including outstanding local references. Since 0.3.0.
- **Frost.DealerPackage** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L726)
  A fixed placeholder for dealer secrets. Since 0.3.0.
- **Frost** · [`export let identifier = func(index: uint32) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L732)
  The canonical identifier for a nonzero integer. With no suite argument, it uses ristretto255. Zero traps. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let parse_member = func(bytes: List<uint8>) -> Result<Member>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L750)
  Parses identifier || verification key from authenticated enrollment data. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let signing_group = func(public_key: List<uint8>, threshold: int, members: List<Member>) -> Result<SigningGroup>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L768)
  Imports the public group configuration from a trusted source. Members must be sorted by ascending scalar identifier. The threshold must be at least 2 and the roster at most 255. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let signing_share = func(group: SigningGroup, id: List<uint8>, scalar: List<uint8>) -> Result<SigningShare>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L792)
  Imports a canonical nonzero signing scalar and checks it against the authenticated roster. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let parse_commitment = func(bytes: List<uint8>) -> Result<Commitment>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L810)
  Parses a canonical commitment entry. Rejects identity points and invalid identifiers. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let parse_signature_share = func(id: List<uint8>, scalar: List<uint8>) -> Result<SignatureShare>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L828)
  Parses the authenticated participant identifier and canonical signature share. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let start_round = func(group: SigningGroup, message: List<uint8>, commitments: List<Commitment>) -> Result<SigningRound>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L840)
  Builds the transcript for a quorum of enrolled commitments sorted by ascending identifier. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let verify_signature = func(public_key: List<uint8>, message: List<uint8>, signature: List<uint8>) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L894)
  Verifies a FROST signature in the selected suite’s canonical encoding. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let deal = func(threshold: int, participants: int) -> Result<DealerPackage>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L937)
  Trusted-dealer provisioning from independent OS entropy. The dealer can reconstruct the group secret and must distribute shares securely. Valid sizes are 2 <= threshold <= participants <= 255. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let deal_with_drbg = func(threshold: int, participants: int, generator: drbg.ChaCha20Drbg) -> Result<DealerPackage>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L952)
  Trusted-dealer provisioning using a caller's generator. Tagged `.NoDiscard`. Since 0.3.0.
- **Frost** · [`export let deal_with_coefficients = func(coefficients: List<List<uint8>>, participants: int) -> Result<DealerPackage>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/advanced/frost.nra#L985)
  Trusted-dealer provisioning from supplied canonical coefficients, constant first. The coefficient count gives the threshold. A zero constant, zero highest coefficient or zero signing share is refused. Tagged `.NoDiscard`. Since 0.3.0.
<!-- END SOURCE API -->

## Shared contracts

- [`Std.Crypto` contracts and runtime guarantees](Stdlib-Design#21-stdcrypto)
- [Failure and resource handling](Stdlib-Design#5-core-contracts)
