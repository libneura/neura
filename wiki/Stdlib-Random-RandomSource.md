# `Std.Random.RandomSource`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Random.RandomSource`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/random/random-source.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Random.RandomSource`](#exported-declarations)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **RandomSource** · [`export let RandomSource = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/random/random-source.nra#L13)
  A source of uniformly distributed values. Since 0.3.1.
<!-- END SOURCE API -->

## Detailed contracts

The following sections are taken from the [standard library specification](Stdlib-Design) and the module's source comments. The source and the [language status](Status) identify shipped behavior.

### 12.2 `Std.Random`

**`Random`** implements the xoshiro256** generator using shifts, rotations, exclusive ors, and multiplication by 5 and 9. Use the `uint64` recipes in [section 7.2](Stdlib-Design#72-arithmetic-without-wrapping-intrinsics). `next_gaussian` depends on the library's `Math` module, and `from_entropy` requires a registered entropy provider. No member makes a host request, so a `Random` works inside a parallel map ([Concurrency](Concurrency)) and anywhere else host requests are refused.

> **Security.** xoshiro256** is not a cryptographic generator: once its output scrambler is undone it is linear, so four consecutive outputs reveal its whole state and every value it gives before and after, however it was seeded. A `Random` from `seeded` or `from_entropy` must not produce a value that a peer may not predict. Every API that sends what it draws to a peer takes the interface **`RandomSource`** (since 0.3.1: `next_uint64`, `next_int_below`, `next_float64`, `fill_bytes`, with the meanings of the table below), which `Random` implements: DNS query IDs (`StubResolver`, `SrvLookup`), WebSocket masking keys and `Sec-WebSocket-Key` (`WebSocket`, `Frame.encode_as`, `Handshake`, `ExtendedConnect`), trace and span IDs (`TraceParent`, `TraceContext`, `TracePropagationFilter`), jitter and endpoint choice a peer can see (`Backoff`, `PeakEwma`, `PowerOfTwoChoices`, `ShadowFilter`), and version 4 UUIDs (`Uuid.random`). In production pass **`SecureRandom.create() → Result<SecureRandom>`** (`Std.Random.SecureRandom`, since 0.3.1): its output comes from `Std.Crypto.Random.ChaCha20Drbg.fork_safe()`, seeded with 32 bytes from the operating system and reseeded after a fork or VM clone; it needs the entropy capability at `create` and for every output, so it fails with that capability's error rather than fall back, and a parallel map worker cannot use it (E0601). A step is eight DRBG bytes read little-endian, `next_float64` is computed from a step as below, `next_int_below` is the DRBG's `next_below`, and `fill_bytes(count)` takes `count` DRBG bytes. A seeded `Random` makes all of those values predictable; use it in tests.

- **State.** Four `uint64` words `s0` through `s3`.
- **Step.** The output is `rotate_left(s1 × 5, 7) × 9`, wrapping. Then, with `t` = `s1` shifted left by 17: `s2 ^= s0`; `s3 ^= s1`; `s1 ^= s2`; `s0 ^= s3`; `s2 ^= t`; `s3 = rotate_left(s3, 45)`.
- **Seeding.** The module function `seeded(seed: uint64)` fills the four words with successive outputs of SplitMix64 started at the seed: add 0x9E3779B97F4A7C15 to the state; take `z` as the new state; `z = (z ^ (z >> 30)) × 0xBF58476D1CE4E5B9`; `z = (z ^ (z >> 27)) × 0x94D049BB133111EB`; output `z ^ (z >> 31)`; all wrapping. The source writes these constants in decimal (A5). `from_entropy() → Result<Random>` requests 32 bytes from `neura.entropy.fill` and reads them, eight at a time and least significant first, as `s0` through `s3` (all four zero is `InvalidData`).

| Member | Behavior |
| --- | --- |
| `next_uint64() → uint64` | One step. |
| `next_uint32() → uint32` | The high 32 bits of one step. |
| `next_bool() → bool` | The top bit of one step. |
| `next_int_below(bound: int) → int` | Uniform in 0 up to but excluding `bound`. Take the smallest all-ones mask covering `bound - 1`; draw `next_uint32` masked until the result is below `bound`. A bound below 1 traps. |
| `next_int_between(low: int, high: int) → int` | Uniform from `low` up to but excluding `high`. The span is computed in `int64`, sampled with the same mask-and-reject loop on `uint32`, and added to `low` in `int64`. `low` not below `high` traps. |
| `next_float64() → float64` | The top 53 bits of one step, converted to `float64` (exact) and multiplied by 2^-53: uniform in 0 up to but excluding 1. |
| `next_gaussian() → float64` | Marsaglia's polar method. Each accepted pair yields two values; the second is kept in the generator and returned by the next call. |
| `fill_bytes(count: int)` | A new built-in `uint8` list. Each step supplies 8 bytes, least significant first; a final partial group uses the low bytes. |
| `shuffle<T>(items: List<T>)` | Fisher–Yates: for `i` from the last index down to 1, swap `i` with `next_int_below(i + 1)`. Generic, with no callback. |
| `choose<T>(items: List<T>) → T` | Traps with `no such element` for an empty list. |

The same seed gives the same sequence of results from every member, on every runtime, in every library version with the same major number. `Random` is not suitable for secrets; use `Std.Crypto.Random` ([section 21.3](Stdlib-Design#213-stdcryptorandom)).

**`Uuid`** is an `#Immutable` value of 16 bytes. The module function `random(random: Random)` makes a version 4 identifier from `fill_bytes`, then sets the version and variant bits. `to_string` writes the 36-character hyphenated form in lowercase. `parse(text) → Result<Uuid>` accepts either case and needs T1. It has `compare_to`, `equals`, and `hash_code` over its bytes.
