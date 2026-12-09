# `Std.Crypto.Pki.PathValidation`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import `Std.Crypto.Pki.PathValidation` to use this module. The [package specification](Stdlib-Design#2110-stdcryptopki) describes the supported profile. The [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra) defines the implementation.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **PathValidation** · [`export const MaxNameComparisons: int = 100000`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L48)
  The most comparisons of names against name-constraint subtrees for one certificate; a certificate that would need more fails with pki.name_constraints (a guard against crafted certificates, like Go's). Since 0.3.0.
- **PathValidation** · [`export const MaxPartialPaths: int = 1024`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L53)
  The most partial paths one validation extends; path building stops with pki.budget past it, so that pools of certificates that sign each other cannot make the search itself costly. Since 0.3.1.
- **PathValidation** · [`export let ValidationOptions = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L57)
  The inputs of section 6.1.1 and this library's extra checks. Set the fields after construction. Tagged `.Final`. Since 0.3.0.
- **PathValidation.ValidationOptions** · [`export let time: instant.Instant`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L59)
  The instant at which every certificate must be valid.
- **PathValidation.ValidationOptions** · [`export let verifier: SignatureVerifier`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L61)
  The signature step.
- **PathValidation.ValidationOptions** · [`export let initial_policies: string[list] = new([oids.AnyPolicy])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L63)
  user-initial-policy-set (dotted OIDs); anyPolicy by default.
- **PathValidation.ValidationOptions** · [`export let initial_explicit_policy: bool = false`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L64)
- **PathValidation.ValidationOptions** · [`export let initial_policy_mapping_inhibit: bool = false`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L65)
- **PathValidation.ValidationOptions** · [`export let initial_any_policy_inhibit: bool = false`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L66)
- **PathValidation.ValidationOptions** · [`export let purpose: string = ""`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L68)
  The extended key usage the leaf must allow (dotted), or empty for none.
- **PathValidation.ValidationOptions** · [`export let dns_name: string = ""`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L70)
  The DNS name the leaf must match (RFC 9525), or empty.
- **PathValidation.ValidationOptions** · [`export let ip_address: uint8[list] = new`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L72)
  The IP address the leaf must match (4 or 16 bytes), or empty.
- **PathValidation.ValidationOptions** · [`export let email_address: string = ""`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L74)
  The e-mail address the leaf must match, or empty.
- **PathValidation.ValidationOptions** · [`export let max_intermediates: int = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L76)
  The most intermediates that are not self-issued.
- **PathValidation.ValidationOptions** · [`export let signature_budget: int = 64`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L80)
  The most signature-check work one validation may do, in units of `signature_cost` (one unit is about one check under a 2048-bit RSA key). A check that would pass the budget is not made, and the validation fails with pki.budget: a guard against crafted pools, whatever keys they carry.
- **PathValidation.ValidationOptions** · [`export let strict_profile: bool = true`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L82)
  Whether to apply the profile rules of RFC 5280, section 4 listed in the module's description.
- **PathValidation.ValidationOptions** · [`export let min_rsa_bits: int = 2048`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L84)
  The smallest RSA modulus accepted, in bits.
- **PathValidation.ValidationOptions** · [`export let max_rsa_bits: int = 8192`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L87)
  The largest RSA modulus, in bits, of a key that a signature is checked with (the issuers' keys); a larger one is refused with pki.key_size before any check under it.
- **PathValidation.ValidationOptions** · [`export let init = func(at: instant.Instant)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L92)
  Options for validation at the instant using the library verifier or a supplied verifier. Since 0.3.0.
- **PathValidation.ValidationOptions** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L100)
- **PathValidation** · [`export let ValidatedPath = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L106)
  A validated path: the certificates from the leaf to the trust anchor, and the outputs of section 6.1.6. Tagged `.Final`. Since 0.3.0.
- **PathValidation.ValidatedPath** · [`export last chain: Certificate[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L108)
  Leaf first, trust anchor last.
- **PathValidation.ValidatedPath** · [`export last policies: string[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L111)
  The valid policies at the leaf after the user-initial-policy-set was applied (2.5.29.32.0 stands for any); empty when the policy tree is NULL.
- **PathValidation.ValidatedPath** · [`export let init = func(certificates: Certificate[list], valid_policies: string[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L113)
- **PathValidation.ValidatedPath** · [`export let anchor = func -> Certificate`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L119)
  The trust anchor.
- **PathValidation.ValidatedPath** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L121)
- **PathValidation.ValidatedPath** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L136)
- **PathValidation.ValidatedPath** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L144)
- **PathValidation** · [`export let validate = func(leaf: Certificate, intermediates: Certificate[list], anchors: Certificate[list], options: ValidationOptions) -> Result<ValidatedPath>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L224)
  Builds and validates a path from the leaf to one of the anchors. Failures are `Custom` errors whose code names the check: pki.no_path, pki.signature, pki.validity, pki.issuer_name, pki.not_ca, pki.path_length, pki.key_usage, pki.name_constraints, pki.policy, pki.unknown_critical_extension, pki.extended_key_usage, pki.host_name, pki.profile, pki.weak_key or pki.budget. When several candidate paths fail, the error of the first is returned. The verdict follows the certificates' encodings: every certificate given is parsed again from its `der_bytes` when the call starts, and the returned chain holds those parses, not the objects given. An encoding that does not parse is its `Parse` error. Tagged `.NoDiscard`. Since 0.3.0.
- **PathValidation** · [`export let signature_cost = func(key: SubjectPublicKeyInfo) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/pki/path-validation.nra#L407)
  The budget units one signature check under the key costs (`ValidationOptions.signature_budget`), from the step counts of the library's verifier: for RSA (bits / 2048)^2 rounded up, doubled when the exponent is longer than 32 bits, with the modulus counted as at most 16384 bits; 2 for P-256 and secp256k1, 5 for P-384 and Ed448, 11 for P-521, 3 for SLH-DSA with SHAKE, 2 for ML-DSA-65 with Ed25519, and 1 for Ed25519, ML-DSA, SLH-DSA with SHA-2 and anything else. Tagged `.NoDiscard`. Since 0.3.1.
<!-- END SOURCE API -->

## Shared contracts

- [`Std.Crypto` contracts and runtime guarantees](Stdlib-Design#21-stdcrypto)
- [Failure and resource handling](Stdlib-Design#5-core-contracts)
