# `Std.Net.Quic.ReplayFilter`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Quic.ReplayFilter`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Quic.ReplayFilter`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **ReplayFilter** · [`export const MinSeedLength: int = 16`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L55)
  The shortest seed `create` and `restore` take, in bytes. Since 0.3.1.
- **ReplayFilter** · [`export const ReplayFilter = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L70)
  The double-hashing Bloom filter with two generations. Tagged `.NotThreadSafe`.
- **ReplayFilter.ReplayFilter** · [`export last bits: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L72)
  The number of bits per generation.
- **ReplayFilter.ReplayFilter** · [`export last hashes: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L74)
  The number of probes per token.
- **ReplayFilter.ReplayFilter** · [`export const init = func(seal: Seal, bit_count: int64, probe_count: int, secret: uint8[list], source: Clock, window: int64, now: int64, age: int64, refusal: int64, newer: uint64[list], older: uint64[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L97)
  A filter whose newer generation is `age` old and which refuses for `refusal` nanoseconds from `now`, a monotonic reading.
- **ReplayFilter.ReplayFilter** · [`export const positions = func(token: uint8[list]) -> int64[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L117)
  The probe positions of `token`, in probe order (see the module documentation). Tagged `.NoDiscard`.
- **ReplayFilter.ReplayFilter** · [`export const check_and_insert = func(token: uint8[list]) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L142)
  Records `token` and returns Ok(true) when it was not seen within the window (accept the early data), Ok(false) when it may have been, during the startup refusal, and after `snapshot` (refuse it). Err only when the clock fails. Tagged `.NoDiscard`.
- **ReplayFilter.ReplayFilter** · [`export const may_contain = func(token: uint8[list]) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L156)
  True when `token` may have been recorded within the window, during the startup refusal, and after `snapshot`, without recording it. Err only when the clock fails. Tagged `.NoDiscard`.
- **ReplayFilter.ReplayFilter** · [`export const snapshot = func -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L165)
  The filter's state as bytes for `restore` after a restart (see the module documentation); from then on the filter refuses every token. Err only when the clock fails. Tagged `.NoDiscard`. Since 0.3.1.
- **ReplayFilter.ReplayFilter** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L193)
  Text such as "ReplayFilter(4096 bits, 4 hashes)". The seed is not shown.
- **ReplayFilter** · [`export let create = func(bits: int64, hashes: int, seed: uint8[list], clock: Clock, window: Duration) -> Result<ReplayFilter>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L224)
  A filter of `bits` bits and `hashes` probes with the server's secret `seed` and a replay window, which refuses every token for one window from now (see the module documentation). A seed shorter than `MinSeedLength` bytes fails with `quic.replay_seed`, and a clock that fails with its error. A bit count that is not a multiple of 64 from 64 through 2^32 traps with "invalid argument: bits", a probe count outside 1 through 32 with "invalid argument: hashes", and a window that is not positive with "invalid argument: window". Tagged `.NoDiscard`.
- **ReplayFilter** · [`export let restore = func(bits: int64, hashes: int, seed: uint8[list], clock: Clock, window: Duration, snapshot: uint8[list]) -> Result<ReplayFilter>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/quic/replay-filter.nra#L238)
  A filter with the state of `snapshot`, taken by a filter of the same `bits`, `hashes`, `seed` and `window` (see the module documentation). A snapshot that is not one fails with `quic.replay_snapshot`; a seed, clock or argument that `create` refuses fails or traps as there. Tagged `.NoDiscard`. Since 0.3.1.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
