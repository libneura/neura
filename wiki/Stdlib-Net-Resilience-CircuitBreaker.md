# `Std.Net.Resilience.CircuitBreaker`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Resilience.CircuitBreaker`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Resilience.CircuitBreaker`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **CircuitBreaker** · [`export const CircuitState = enum (Closed, Open, HalfOpen)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L22)
  The three breaker states.
- **CircuitBreaker** · [`export const SlidingWindow = enum (Count(int), Time { buckets: int, span: durations.Duration })`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L26)
  The window of recent outcomes the failure rate is computed over: the last `Count` calls, or the calls of the last `buckets` time buckets of length `span`.
- **CircuitBreaker** · [`export const CircuitBreaker = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L30)
  A failure-rate circuit breaker over an injected clock. Tagged `.NotThreadSafe`.
- **CircuitBreaker.CircuitBreaker** · [`export const init = func(shape: SlidingWindow, failure_rate_threshold: int, minimum_calls: int, open_duration: durations.Duration, half_open_calls: int, source: Clock)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L75)
  A closed breaker. `threshold` is a percentage from 1 through 100; `minimum_calls`, `half_open_calls`, and the window size or bucket count must be positive; `open_duration` and a bucket span must be positive. A violation traps with "invalid argument: <name>".
- **CircuitBreaker.CircuitBreaker** · [`export const state = func -> CircuitState`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L121)
  The state as last changed; reading it does not move Open to HalfOpen (`try_acquire` does).
- **CircuitBreaker.CircuitBreaker** · [`export const try_acquire = func -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L127)
  Asks to make a call. Closed admits it; Open rejects it until the open duration has passed and then moves to HalfOpen; HalfOpen admits up to `half_open_calls` trials. An admitted call must report with `record_success` or `record_failure`. Err only when the clock fails. Tagged `.NoDiscard`.
- **CircuitBreaker.CircuitBreaker** · [`export const record_success = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L148)
  Records a call that succeeded.
- **CircuitBreaker.CircuitBreaker** · [`export const record_failure = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L151)
  Records a call that failed.
- **CircuitBreaker.CircuitBreaker** · [`export const window_calls = func -> Result<int>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L155)
  The calls in the closed window, after dropping expired time buckets. Tagged `.NoDiscard`.
- **CircuitBreaker.CircuitBreaker** · [`export const window_failures = func -> Result<int>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L162)
  The failures in the closed window, after dropping expired time buckets. Tagged `.NoDiscard`.
- **CircuitBreaker.CircuitBreaker** · [`export const reset = func`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L168)
  Closes the breaker and empties the window.
- **CircuitBreaker.CircuitBreaker** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L174)
  Text such as "CircuitBreaker(Closed)".
- **CircuitBreaker** · [`export let count_based = func(size: int, failure_rate_threshold: int, minimum_calls: int, open_duration: durations.Duration, half_open_calls: int, clock: Clock) -> CircuitBreaker`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L324)
  A breaker over the last `size` calls. Tagged `.NoDiscard`.
- **CircuitBreaker** · [`export let time_based = func(buckets: int, span: durations.Duration, failure_rate_threshold: int, minimum_calls: int, open_duration: durations.Duration, half_open_calls: int, clock: Clock) -> CircuitBreaker`](https://github.com/libneura/neura/blob/main/stdlib/std/net/resilience/circuit-breaker.nra#L331)
  A breaker over the calls of the last `buckets` buckets of length `span`. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
