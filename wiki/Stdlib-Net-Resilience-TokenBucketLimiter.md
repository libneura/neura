# `Std.Net.Resilience.TokenBucketLimiter`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Resilience.TokenBucketLimiter`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Resilience.TokenBucketLimiter`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **TokenBucketLimiter** · [`export const DefaultMaxKeys: int = 65536`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra#L27)
  The most buckets a limiter keeps unless it is given another bound. Since 0.3.1.
- **TokenBucketLimiter** · [`export const TokenBucketLimiter = class implements limiters.RateLimiter`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra#L63)
  One token bucket per key. Tagged `.NotThreadSafe`.
- **TokenBucketLimiter.TokenBucketLimiter** · [`export last max_keys: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra#L74)
  The most buckets kept. Since 0.3.1.
- **TokenBucketLimiter.TokenBucketLimiter** · [`export const init = func(size: int, refill: int, refill_period: durations.Duration, source: Clock)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra#L85)
  A limiter whose buckets hold `size` tokens and gain `refill` tokens per `refill_period`, keeping at most `most` buckets (`DefaultMaxKeys` when omitted). The bucket arguments are checked as for `TokenBucket`; `most` below 1 traps with "invalid argument: max keys".
- **TokenBucketLimiter.TokenBucketLimiter** · [`export const try_acquire = func(key: string, permits: int) -> Result<limiters.RateDecision>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra#L106)
  Takes `permits` tokens from the key's bucket. Err only when the clock fails.
- **TokenBucketLimiter.TokenBucketLimiter** · [`export const size = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra#L131)
  The number of keys with a bucket.
- **TokenBucketLimiter.TokenBucketLimiter** · [`export const forget = func(key: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra#L134)
  Drops the bucket of `key`; its next request starts full. Returns whether it had one.
- **TokenBucketLimiter.TokenBucketLimiter** · [`export const clear = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra#L147)
  Drops every bucket.
- **TokenBucketLimiter.TokenBucketLimiter** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/token-bucket-limiter.nra#L153)
  Text such as "TokenBucketLimiter(capacity 10, 2 keys)".
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
