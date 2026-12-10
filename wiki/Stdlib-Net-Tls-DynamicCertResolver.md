# `Std.Net.Tls.DynamicCertResolver`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Tls.DynamicCertResolver`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Tls.DynamicCertResolver`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **DynamicCertResolver** · [`export const CertificateBundle = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L77)
  A certificate chain, its private key and a CA trust bundle, as PEM text. Tagged `.Immutable`.
- **DynamicCertResolver.CertificateBundle** · [`export last chain_pem: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L79)
  The leaf certificate first, then intermediates (PEM).
- **DynamicCertResolver.CertificateBundle** · [`export last private_key_pem: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L81)
  The private key of the leaf (PEM). Never shown by `to_string`.
- **DynamicCertResolver.CertificateBundle** · [`export last trust_pem: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L83)
  The CA certificates trusted for peers (PEM); empty when none.
- **DynamicCertResolver.CertificateBundle** · [`export const init = func(chain: string, key: string, trust: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L86)
  Use `bundle`, which checks the bundle; this constructor checks nothing.
- **DynamicCertResolver.CertificateBundle** · [`export const chain_length = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L94)
  The number of certificates in the chain. Tagged `.Pure`.
- **DynamicCertResolver.CertificateBundle** · [`export const trust_anchor_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L98)
  The number of trusted CA certificates. Tagged `.Pure`.
- **DynamicCertResolver.CertificateBundle** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L101)
  Equal when the chain, key and trust bundle are.
- **DynamicCertResolver.CertificateBundle** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L110)
  A hash of the chain and trust bundle (not the key), consistent with equals.
- **DynamicCertResolver.CertificateBundle** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L113)
  Text such as "CertificateBundle(2 certificates, key redacted, 1 trust anchors)".
- **DynamicCertResolver** · [`export const DynamicCertResolver = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L119)
  Rotates a `CertificateBundle` when the injected change detector reports new material. Tagged `.NotThreadSafe`.
- **DynamicCertResolver.DynamicCertResolver** · [`export const init = func(first: CertificateBundle, load: func() -> Result<CertificateBundle>, detect: func() -> Result<bool>, source: Clock, check_interval: Duration, now: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L138)
  Use `create`, which loads the first bundle.
- **DynamicCertResolver.DynamicCertResolver** · [`export const current = func -> CertificateBundle`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L150)
  The bundle in use now. Tagged `.NoDiscard`.
- **DynamicCertResolver.DynamicCertResolver** · [`export const generation = func -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L154)
  How many times the bundle was replaced since creation. Tagged `.Pure`.
- **DynamicCertResolver.DynamicCertResolver** · [`export const poll = func -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L160)
  When the check interval has passed since the last check, asks the detector and reloads on a change. Ok(true) when the bundle was replaced; Err when the clock, the detector or the reload failed (the current bundle stays). Tagged `.NoDiscard`.
- **DynamicCertResolver.DynamicCertResolver** · [`export const reload = func -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L180)
  Loads a bundle, runs every check of the module documentation including the leaf's validity at the clock, and swaps it in. Ok(false) when it equals the current one. A failed check returns the error (code `tls.certificate` for a refused bundle) and keeps the current bundle and generation. Tagged `.NoDiscard`.
- **DynamicCertResolver.DynamicCertResolver** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L194)
  Text such as "DynamicCertResolver(generation 2, CertificateBundle(...))".
- **DynamicCertResolver** · [`export let bundle = func(chain: string, key: string, trust: string) -> Result<CertificateBundle>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L233)
  A bundle from PEM text, after the checks that need no clock: the chain parses (one to 16 certificates), the key parses and matches the leaf, each certificate is issued by the next (name and signature), and a non-empty trust bundle parses as certificates. The leaf's validity period is not checked here (there is no clock): `create` and `reload` check it. A failed check is a Custom error with the code `tls.certificate` whose message names it. See the module documentation for the key formats and algorithms. Tagged `.NoDiscard`.
- **DynamicCertResolver** · [`export let create = func(loader: func() -> Result<CertificateBundle>, changed: func() -> Result<bool>, clock: Clock, check_interval: Duration) -> Result<DynamicCertResolver>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L242)
  A resolver whose first bundle comes from `loader` now. A negative interval traps with "invalid argument: interval". Err when the clock, the loader or the first bundle fails. Tagged `.NoDiscard`.
- **DynamicCertResolver** · [`export let watch_paths = func(resolver: DynamicCertResolver, paths: string[list]) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/dynamic-cert-resolver.nra#L257)
  Adds file metadata change detection to `resolver.poll`. Registration replaces any prior watch. Each check needs the fs capability and compares file size and modification time. A failed check or reload keeps the active bundle and last successful snapshot. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

`watch_paths` adds file size and modification time to the caller-driven `poll` check. Registration and polling need the file capability. Unreadable or invalid replacements keep the current bundle and can be retried after the next poll interval.

See [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) and the source comments for the complete module contract.
