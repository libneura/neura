# `Std.Time.LocalTime`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Time.LocalTime`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Time.LocalTime`](#exported-declarations)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **LocalTime** · [`export const LocalTime = class implements Comparable<LocalTime>`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L15)
  An immutable wall-clock time within a 24-hour day. Tagged `.NoDiscard`, `.Immutable`, `.ThreadSafe`.
- **LocalTime.LocalTime** · [`export const init = func(nanos: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L20)
  Stores the supplied nanosecond offset from midnight.
- **LocalTime.LocalTime** · [`export const hour = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L26)
  Returns the hour of the day from 0 through 23. Tagged `.Pure`.
- **LocalTime.LocalTime** · [`export const minute = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L30)
  Returns the minute of the hour from 0 through 59. Tagged `.Pure`.
- **LocalTime.LocalTime** · [`export const second = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L34)
  Returns the second of the minute from 0 through 59. Tagged `.Pure`.
- **LocalTime.LocalTime** · [`export const nano = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L38)
  0 through 999,999,999. Tagged `.Pure`.
- **LocalTime.LocalTime** · [`export const to_nano_of_day = func -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L42)
  0 through 86,399,999,999,999. Tagged `.Pure`.
- **LocalTime.LocalTime** · [`export const plus = func(span: duration.Duration) -> LocalTime`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L46)
  Wraps around midnight in either direction. Tagged `.Pure`.
- **LocalTime.LocalTime** · [`export const compare_to = func(other: LocalTime) -> Ordering`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L53)
  Orders times by their nanosecond offsets from midnight. Tagged `.Pure`.
- **LocalTime.LocalTime** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L62)
  Tests equality of nanosecond offsets from midnight. Reading the argument can run its class hook.
- **LocalTime.LocalTime** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L71)
  Hashes the nanosecond offset from midnight. Tagged `.Pure`.
- **LocalTime.LocalTime** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L76)
  HH:MM:SS, then a fraction of 3, 6, or 9 digits (the shortest that is exact) when the nanoseconds are not zero. Tagged `.Pure`.
- **LocalTime** · [`export const Midnight: LocalTime = new LocalTime(0)`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L80)
  The time at the start of the day.
- **LocalTime** · [`export let of = func(hour: int, minute: int, second: int, nano: int) -> LocalTime`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L85)
  Traps with "invalid argument: invalid time" unless hour is 0 through 23, minute and second 0 through 59, and nano 0 through 999,999,999. Tagged `.Pure`, `.ThreadSafe`.
- **LocalTime** · [`export let of_nano_of_day = func(nanos: int64) -> LocalTime`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L96)
  Traps with "invalid argument: invalid time" outside 0 through 86,399,999,999,999. Tagged `.Pure`, `.ThreadSafe`.
- **LocalTime** · [`export let parse = func(text: string) -> result.Result<LocalTime>`](https://github.com/libneura/neura/blob/main/stdlib/std/time/local-time.nra#L108)
  HH:MM:SS with an optional fraction of one through nine digits. Errors: Empty; InvalidCharacter or UnexpectedEnd at the first byte that does not fit; OutOfRange at an hour above 23 or a minute or second above 59. Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
<!-- END SOURCE API -->

## Detailed contracts

The following sections are taken from the [standard library specification](Stdlib-Design) and the module's source comments. The source and the [language status](Status) identify shipped behavior.

### 12.1 `Std.Time`

The value types are `.Immutable` classes with `compare_to`, `equals`, `hash_code`, and `to_string`. Their arithmetic is checked integer arithmetic and their text is digits and punctuation joined by concatenation. Each `parse` needs T1.

**`Duration`** is a signed count of nanoseconds in one `int64` (about ±292 years).

- Module functions: `of_nanos`, `of_micros`, `of_millis`, `of_seconds`, `of_minutes`, `of_hours`, `of_days` (24 hours), each taking `int64`; the constant `Zero`; `parse(text) → Result<Duration>`. Overflow traps (reason 1), here and in every member below.
- Members: `plus`, `minus`, `multiplied_by(int64)`, `divided_by(int64)` (truncating), `negated`, `abs`, `is_zero`, `is_negative`, `to_nanos`, `to_micros`, `to_millis`, `to_seconds` (each truncating toward zero), and `to_seconds_float64`.
- For amounts a program does not control, such as a timeout or a count of seconds a peer sent, `checked_plus`, `checked_minus` and `checked_multiplied_by` return `Optional<Duration>`, `None` where the operator would trap, and `saturating_plus`, `saturating_minus`, `saturating_multiplied_by`, and the module functions `saturating_of_seconds` and `saturating_of_millis` clamp to the constants `Min` (-2^63 ns) and `Max` (2^63 - 1 ns).
- `to_string` is ISO 8601: `PT`, then hours, minutes, and seconds with their unit letters, omitting zero units, with a fractional second trimmed of trailing zeros (`PT1H30M`, `PT0.5S`). Zero is `PT0S`. A negative duration is `-` followed by the text of its absolute value.

**`Instant`** is a point on the UTC time line: `int64` seconds since 1970-01-01T00:00:00Z and an `int` nanosecond adjustment from 0 through 999,999,999. Leap seconds are ignored, as in POSIX time.

- Module functions `of_epoch_seconds(seconds, nanos)`, `of_epoch_millis`, the constant `Epoch`, and `parse`. The read-only fields `epoch_seconds` and `nanos`, and the members `plus(Duration)`, `minus(Duration)`, `duration_since(other) → Duration`, `to_epoch_millis()`, `to_local(offset: ZoneOffset) → LocalDateTime`.
- `checked_plus`, `checked_minus` and `checked_duration_since` return `None` where `plus`, `minus` and `duration_since` would trap. `saturating_plus` and `saturating_minus` clamp to the constants `Min` (the most negative `int64` second, 0 ns) and `Max` (the largest `int64` second, 999,999,999 ns); `saturating_duration_since` clamps to `Duration.Min` or `Duration.Max`. Use them for a time a peer sent: an HTTP-date in year 9999 is more than 292 years from now, past what a `Duration` holds.
- `to_string` is `YYYY-MM-DDTHH:MM:SS` with a fraction of 3, 6, or 9 digits when the nanoseconds are not zero (the shortest of those that is exact), then `Z`. `parse` accepts that form and a numeric offset in place of `Z`.

**`Clock`** is an interface with `now() → Result<Instant>`, `monotonic() → Result<Duration>` (elapsed time from an arbitrary fixed origin, never decreasing), and `sleep(duration) → Result<Unit>`.

- `SystemClock` uses the clock host services (P2) and fails with `CapabilityDenied` when they are not allowed.
- `FixedClock` holds an instant set at construction; `set(instant)` and `advance(duration)` change it; `sleep` advances it and returns at once; it never fails. Library code that needs time takes a `Clock`, so tests pass a `FixedClock`.
- `Stopwatch` takes a `Clock` and offers `start`, `stop`, `reset`, `elapsed() → Result<Duration>`, and the read-only field `is_running`.

**Calendar types** use the proleptic Gregorian calendar.

- `LocalDate` stores `year` (-999,999 through 999,999), `month` (1 through 12), and `day`, read-only fields. The module function `of(year, month, day)` traps for an invalid date. `try_of(year, month, day) → LocalDate?` returns `nil` for invalid components. Conversion to and from a day count since 1970-01-01 (`to_epoch_day`, `of_epoch_day`) uses the 400-year cycle of 146,097 days. Shift the year so that it starts in March, split it into the cycle and the year within the cycle, and compute the day of the cycle using floor division so that negative years work. Members include `plus_days`, `plus_months`, `plus_years`, `days_until(other) → int64`, `day_of_week() → DayOfWeek`, `day_of_year()`, `is_leap_year()`, and `length_of_month()`. Month and year changes clamp the day to the end of the target month. `DayOfWeek` runs from `Monday` through `Sunday`, with epoch day 0 on Thursday. Text uses `YYYY-MM-DD`. Years outside 0000 through 9999 have a sign and at least four digits.
- `LocalTime`: `hour()`, `minute()`, `second()`, `nano()`, computed from the nanoseconds of the day that it stores (`to_nano_of_day()`). `plus(Duration)` wraps around midnight. Text form `HH:MM:SS` with the same fraction rule as `Instant`.
- `LocalDateTime`: a `LocalDate` and a `LocalTime`, the read-only fields `date` and `time`. `plus(Duration)` carries into the date. `at_offset(offset) → Instant`. Text form: the date, `T`, the time.
- `ZoneOffset`: total seconds from -64,800 through 64,800, the read-only field `total_seconds`. The constant `Utc`, `of_hours_minutes`, text form `Z` or `±HH:MM`.

A read-only field is an exported `last` field (an `is_running` with a get-only [accessor](Types#accessors)): code outside the class reads it as `date.year` and cannot assign it. The value classes are `const`, and `.NoDiscard`, so a call whose result is dropped, such as `instant.plus(span);`, warns ([Tags](Tags)).

There is no time zone database, no named zones, and no daylight-saving rules. Conversions between instants and local times take an explicit `ZoneOffset`. The ISO forms above are the only text forms.

### Task safety

A function that a spawned task calls must be task-safe ([Concurrency, section 5.2](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md#52-task-safe-calls)). Every function of this module is. The constant `Midnight` is an object, and a constant that is an object is module state a spawned task may not read; a task writes `of(0, 0, 0, 0)`. [Task safety of the library](StandardLibrary#task-safety) lists every exception, and `neura check --task-safety` reports the answer for any function.
