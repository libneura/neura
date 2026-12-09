# `Std.Core.Result`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Core.Result`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Core.Result`](#exported-declarations)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Result** · [`export let Result = enum<T> (Ok(T), Err(Error))`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L13)
  Represents a successful payload (Ok) or an expected failure (Err). Since 0.1.0.
- **Result** · [`export let is_ok = func<T>(r: Result<T>) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L16)
  Reports whether the result holds a success payload.
- **Result** · [`export let is_err = func<T>(r: Result<T>) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L22)
  Reports whether the result holds an error.
- **Result** · [`export let value_or = func<T>(r: Result<T>, fallback: T) -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L28)
  Returns the success payload or the already-evaluated fallback.
- **Result** · [`export let expect = func<T>(r: Result<T>, detail: string) -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L34)
  The value, or a trap whose message is the detail, ": ", and the error's message.
- **Result** · [`export let to_optional = func<T>(r: Result<T>) -> Optional<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L47)
  Returns Some for success and discards an error by returning None. Tagged `.NoDiscard`.
- **Result** · [`export let with_context = func<T>(r: Result<T>, message: string) -> Result<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L54)
  Wraps an Err in a Context error; returns an Ok unchanged. Tagged `.NoDiscard`.
- **Result** · [`export let map = func<T, U>(r: Result<T>, f: func(T) -> U) -> Result<U>`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L61)
  Transforms only a successful payload, preserving an error unchanged. Tagged `.NoDiscard`.
- **Result** · [`export let and_then = func<T, U>(r: Result<T>, f: func(T) -> Result<U>) -> Result<U>`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L68)
  Calls the function on success and returns its result, or propagates the original error. Tagged `.NoDiscard`.
- **Result** · [`export let map_error = func<T>(r: Result<T>, f: func(Error) -> Error) -> Result<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L75)
  Transforms only the error payload, preserving success unchanged. Tagged `.NoDiscard`.
- **Result** · [`export let equals = func<T>(a: Result<T>, b: Result<T>) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L81)
  Both Ok with equal values, or both Err with structurally equal errors.
- **Result** · [`export let hash = func<T>(r: Result<T>) -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L99)
  Hash.combine(1, the value's hash) for Ok and Hash.combine(2, the error's hash) for Err.
- **Result** · [`export let to_string = func<T>(r: Result<T>) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/core/result.nra#L105)
  Formats the success value or the error with its variant name.
<!-- END SOURCE API -->

## Detailed contracts

The following sections are taken from the [standard library specification](Stdlib-Design) and the module's source comments. The source and the [language status](Status) identify shipped behavior.

### 5.1 Failure model

There are two kinds of failure and they never mix.

**Returned errors.** A function whose failure depends on input text, input bytes, or the outside world returns `Result<T>` ([section 6.2](Stdlib-Design#62-resultt)). The caller reads it with `match`. There is no propagation shorthand and no exception; passing an error up is an explicit `match` arm that returns it.

**Traps.** A function whose precondition is violated ends the run. The run stops at once with the process status of the trap's class, 134 (`Abort`) for a message trap; no library or user code runs afterwards; nothing can observe or recover it ([Errors](Errors)). The module `Failure` in `Std.Core` has one function:

| Member | Behavior |
| --- | --- |
| `trap(message: string)` | Calls `trap_with_message`. The run ends with reason 3, the message, and a source location when available. |

Library trap conditions and their messages. The message text is part of the contract. `<detail>` is fixed text given where the trap is documented.

| Condition | Message | Examples |
| --- | --- | --- |
| An element was required and none exists | `no such element` | `first()` of an empty list, `next()` after the last element, `expect` on `None` |
| An argument violates a documented precondition | `invalid argument: <detail>` | A negative count, a radix outside 2 through 36, a zero step |
| The receiver's state forbids the call | `invalid state: <detail>` | A consumed `Sequence`, `update` after `finish` on a digest |
| A collection changed structurally during iteration | `collection modified during iteration` | Any library iterator; the built-in for-each reports the same words with reason 5 |
| An assertion failed | The assertion's message | `Std.Test` |
| A host write that has no error result failed | `console write failed` | `Console.print_line` |

**The library does not re-check what the language already checks.** An index outside a built-in list, an overflow, a zero divisor, a shift count out of range, and an out-of-range conversion trap in the language with their own reasons (1 and 2) and locations. A library member that would fail the same way lets the built-in operation trap and documents that it does. `ArrayList.get` with a bad index is a bounds trap from the list read, not a library trap.

**What the absence of unwinding means.** The language has no panics that unwind, no deferred actions, and no recovery, and the library has none.

| Not provided | Instead |
| --- | --- |
| `Closeables.use` closes the resource even when the body panics | Replaced by the scoped helpers of [section 5.5](Stdlib-Design#55-resources), which close the resource on every ordinary completion. A body cannot fail and return; it either returns or the run ends, and when a run ends, by return or by trap, the host releases every file and socket. |
| "If the predicate of `remove_if` panics, the collection is left valid" | Removed. A trap inside a callback ends the run, so no state can be observed afterwards. No collection keeps recovery code. |
| `Iterator.next` panics with `NoSuchElementError`; modification panics with `ConcurrentModificationError` | Both are traps with the messages above. The error classes for programmer mistakes are gone. |
| `assert_panics` recovers a panic and returns its error | Removed. A test that expects a trap is a program with an expected-diagnostic file, run by the test harness as the existing trap tests under `tests/backend/traps` are ([section 17](Stdlib-Design#17-verification)). |
| A fallible callback | A callback that can fail returns a `Result`, and the member that calls it documents how it stops. |

### 5.5 Resources

- A host resource (`File`, `TcpStream`, `TcpListener`) has `close() → Result<Unit>`. Closing again does nothing and returns `Ok`. Any other operation on a closed resource returns an `Io` error of kind `Closed`. If `close` reports an error the resource is still closed.
- **Results that must be used.** The functions and methods of `Std.Io`, `Std.Fs`, and `Std.Net` whose `Result` can report a failed read, write, open, connection, or file system operation are tagged `#NoDiscard`, and so are the classes `File`, `TcpStream`, and `TcpListener`: a statement that drops such a result warns with `W0003` ([Tags](Tags#nodiscard)), and `let _ = ...;` drops one on purpose. `close()` is not tagged.
- **Closing is always explicit.** Reclaiming an unreachable resource object frees its storage and does nothing else: `deinit` does not run and the host ID stays open until the run ends. No library class declares `deinit`. `Fs` and `Net` each allow at most 1,024 simultaneously open IDs per run; exceeding that returns an `Io` error of kind `Other`.
- **Scoped helpers.** `File.with_open<T>(path, mode, body: (File) → Result<T>) → Result<T>` and `TcpStream.with_connection<T>(host, port, body: (TcpStream) → Result<T>) → Result<T>` open the resource, run the body, and close the resource exactly once on every ordinary completion: a returned value, a returned error, and a return after the body's scope was cancelled. With tasks a body can end early by cancellation, and the close must still happen ([Concurrency](Concurrency#7-cancellation-deadlines-and-resources)).
  - If the open fails, the helper returns that error and does not call the body.
  - The body runs in a `scope` the helper owns, so every task started in that scope has finished before the resource is closed.
  - If the close succeeds, the helper returns the body's result unchanged. If the close fails after a body `Ok`, it returns the close error. If the close fails after a body `Err`, it returns a `Context` error whose cause is the body's error and whose message carries the close error's message: `closing the resource also failed: ` and that message from `with_open`, `close failed after the body failed: ` and that message from `with_connection`.
  - A file is closed even when the body closed it already, which reports no error. `with_connection` connects without a time limit.
  - A trap in the body ends the run without cleanup; the runner then closes what the run left open.
- **`Closeable.release<T>(resource: Closeable, outcome: Result<T>) → Result<T>`** is the closing rule on its own: it closes the resource and combines the result with the outcome of the work, as `with_open` does. A program that owns another kind of closeable resource calls it exactly once, after the work, on every ordinary completion.
- A [`using`](CoreLanguage#using) block applies the same rule to the value a `return` carries out of it, for a close that has already run ([design](https://github.com/libneura/neura/blob/main/docs/design/Lifetime030.md), implemented, proposed). The rule is held by `close_outcome` in an internal module, `std/io/internal/close-outcome.nra`, which only a program that writes `using` loads, so that the programs that do not keep their images.
- Where a wrapper owns a closeable resource, it can use the `Closeable` interface. A wrapper over a bare function value does not own or close the function's receiver.
- **Frame slots keep storage alive.** A reference in a local stays reachable until the local is overwritten or the function returns ([NVM](NVM#garbage-collection)). The rule for library code: an operation that replaces a large structure (a hash rebuild, a sort buffer, a deque rebalance) does the work in a helper function and returns the new structure, so the old one's last frame reference dies when the helper returns and not when the caller's loop ends.

### 5.7 Conformance summary

These are the intended source-module contracts. Compiler support for the operations does not imply that a collection module or adapter is already packaged.

| Type | Equality and hash | Natural order | Iterable | Interfaces (G4) |
| --- | --- | --- | --- | --- |
| Integers, floats, `bool`, fieldless enums, `string`, tuples | Built in (G3a) | Companion `compare` functions | No (`Strings.scalars` gives a list) | |
| Array, list | Built in, structural (G3a) | No | Built-in for-each | |
| `Optional<T>`, `Result<T>`, `Error`, `JsonValue` | Built in when each payload supports value members | No | No | |
| `ArrayList`, `LinkedList` | As lists | No | Yes | `MutableList`; `LinkedList` also `Deque` |
| `ArrayDeque`, `PriorityQueue` | Identity | No | Yes | `Deque` or `Queue` |
| `HashSet`, `TreeSet`, `BitSet` | As sets | No | Yes | `MutableSet`; `TreeSet` also `SortedSet` |
| `HashMap`, `TreeMap`, `OrdinalMap` | As maps | No | Yes, of `(K, V)` | `MutableMap`; `TreeMap` also `SortedMap` |
| `BigInteger`, `BigDecimal`, `Duration`, `Instant`, the calendar types, `Path`, `Uuid` | Yes, by value | `compare_to` member | No | `Comparable` |
| `RegexFlags`, `RegexMatch`, `Regex` | By value | No | No | |
| `StringBuilder`, `ByteBuffer` | Current byte sequence | No | No | |
| `Sequence`, `Random`, `Logger`, stream adapters, files, sockets | Identity | No | `Sequence` once | Streams: [section 11.1](Stdlib-Design#111-stdio) |

### 6.1 `Optional<T>`

**`Optional<T>` is a generic payload enum with the variants `None` and `Some(T)`, read with `match`.** The enum cannot be read without handling both cases, has no trapping accessor to misuse, and needs no late field.

Requires G2. The module `Optional` exports the enum and these functions; the last column says what each needs beyond G2.

| Function | Behavior | Also needs |
| --- | --- | --- |
| `is_some<T>(o) → bool`, `is_none<T>(o) → bool` | | |
| `value_or<T>(o, fallback: T) → T` | The value, or `fallback`. | |
| `expect<T>(o, detail: string) → T` | The value, or a trap with `no such element` followed by `: ` and `detail`. | |
| `to_result<T>(o, error: Error) → Result<T>` | `Ok` of the value, or `Err` of `error`. | |
| `map<T, U>(o, f: (T) → U) → Optional<U>` | | G1 |
| `and_then<T, U>(o, f: (T) → Optional<U>) → Optional<U>` | | G1 |
| `filter<T>(o, keep: (T) → bool) → Optional<T>` | | G1 |
| `value_or_else<T>(o, make: () → T) → T` | Calls `make` only for `None`. | G1 |
| `or_else<T>(o, other: () → Optional<T>) → Optional<T>` | `o` when it is `Some`, otherwise the result of `other`. | G1 |
| `equals<T>(a, b) → bool`, `hash<T>(o) → uint32`, `to_string<T>(o) → string` | Both `None`, or both `Some` with equal values. Hash 0 for `None`, otherwise `Hash.combine(1, value hash)`. Text `None` or `Some(` value `)`. | G3a |

The mapping functions are conveniences. A `match` is useful when the cases require different control flow or the caller wants to avoid a callback.

### 6.2 `Result<T>`

**`Result<T>` is a generic payload enum with the variants `Ok(T)` and `Err(Error)`.** It is the one representation of a fallible outcome. An operation with no value returns `Result<Unit>`. The error type is fixed to `Error` so that every fallible function composes with every other.

Requires G2. The module `Result` exports the enum and:

| Function | Behavior | Also needs |
| --- | --- | --- |
| `is_ok<T>(r) → bool`, `is_err<T>(r) → bool` | | |
| `value_or<T>(r, fallback: T) → T` | | |
| `expect<T>(r, detail: string) → T` | The value, or a trap whose message is `detail`, `: `, and the error's message. For failures the caller has decided are impossible. | |
| `to_optional<T>(r) → Optional<T>` | Discards the error. | |
| `with_context<T>(r, message: string) → Result<T>` | An `Err` becomes an `Err` of a `Context` error wrapping the original; an `Ok` is returned unchanged. | |
| `map<T, U>(r, f: (T) → U) → Result<U>` | | G1 |
| `and_then<T, U>(r, f: (T) → Result<U>) → Result<U>` | | G1 |
| `map_error<T>(r, f: (Error) → Error) → Result<T>` | | G1 |

There is no accessor for the error alone: `match` reads it.

### 6.4 Concrete aliases and absence

Define `Optional<T>` and `Result<T>` directly as generic payload enums. A concrete public name such as `File.Result` can be a type overlay of `Result<File>`. Reuse the same `Ok` and `Err` variants and payload types through the overlay.

Use `nil` for an internal absent reference when it cannot be confused with a real value, such as a missing parent link or an unused iterator reference. Do not replace `Optional<T>` with a nil convention on a generic return, or on an API where a present nil reference must be distinguishable from absence. JSON `Null` remains its own payload enum variant.

### 7.1 Integer modules

`X` denotes the module's integer type. Parsing uses T1; the other operations use checked integer arithmetic and the modular recipes below.

| Member | Behavior |
| --- | --- |
| Constants `Min`, `Max`, `Bits` | The type's range and width. |
| `abs(v) → X` | Signed types only. Traps (reason 1) for `Min`, from the negation. |
| `sign(v) → int` | -1, 0, or 1. |
| `min(a, b)`, `max(a, b)`, `clamp(v, low, high)` | `clamp` traps with `invalid argument: low exceeds high`. |
| `compare(a, b) → Ordering` | The natural order; a comparator. |
| `pow(base, exponent: int) → X` | Square-and-multiply with checked multiplication. A negative exponent traps. `pow(0, 0)` is 1. |
| `gcd(a, b) → X` | Euclid's algorithm on magnitudes. `gcd(0, 0)` is 0. Traps (reason 1) when the result does not fit. |
| `checked_add`, `checked_sub`, `checked_mul`, `checked_div`, `checked_rem` `→ Optional<X>` | `None` where the operator would trap. Each tests its operands before operating: for addition, `b > Max - a` when both are positive, and the mirror image when both are negative. |
| `wrapping_add`, `wrapping_sub`, `wrapping_mul`, `wrapping_neg` | The result modulo 2^`Bits`, written with checked operators ([section 7.2](Stdlib-Design#72-arithmetic-without-wrapping-intrinsics)). |
| `saturating_add`, `saturating_sub`, `saturating_mul` | Clamp to `Min` or `Max`. |
| `floor_div(a, b)`, `floor_mod(a, b)` | Quotient rounded toward negative infinity, and the remainder with the divisor's sign. |
| `count_ones`, `leading_zeros`, `trailing_zeros` `→ int` | Bit counts over `Bits` bits, by masks and shifts. |
| `rotate_left(v, n: int)`, `rotate_right(v, n: int)` | `n` is first reduced to 0 through `Bits - 1`. A rotation by 0 returns `v`; otherwise the two shifts have counts between 1 and `Bits - 1`, so neither traps. |
| `to_unsigned(v)`, `to_signed(v)` | The same-width type with the same bit pattern ([section 7.2](Stdlib-Design#72-arithmetic-without-wrapping-intrinsics)). |
| `hash(v) → uint32` | [Section 5.2](Stdlib-Design#52-equality-hashing-and-text). |
| `to_string(v) → string` | Decimal. Built by concatenating one-character literals, most significant digit first; negative values are handled in the negative range so `Min` needs no negation. |
| `to_string_radix(v, radix: int) → string` | Lowercase digits. The kernel `neura.integer.format_i64` or `format_u64` writes them (P2a). |
| `format(v, radix: int, min_width: int, pad: string) → string` | As `to_string_radix`, then left-padded with copies of `pad` to `min_width` digits and sign. When `pad` is `0`, padding goes after the sign. |
| `zero() → X`, `add(left, right) → X`, `one() → X`, `multiply(left, right) → X` | The operators at the type's width; `add` and `multiply` trap on overflow (reason 1). They implement `Additive<X>` and `Multiplicative<X>` of [section 6.6](Stdlib-Design#66-arithmetic), with `compare` and `parse` for `Ordered<X>` and `Parseable<X>`. |
| `parse(text) → Result<X>`, `parse_radix(text, radix: int) → Result<X>` | **T1.** Grammar below. The kernel `neura.integer.parse_i64` or `parse_u64` parses the text as a 64-bit value, which a narrower type then checks against its range (P2a). |

**Parsing grammar.** An optional `+` or `-`, then one or more digits of the radix, letters in either case. No whitespace, separators, or radix prefix. An empty input fails with kind `Empty`; a sign with no digits with `UnexpectedEnd`; any other byte with `InvalidCharacter` at its offset; a value outside the type with `OutOfRange` at offset 0. A `-` on an unsigned type is accepted only for zero. The parser accumulates in the negative range for signed types, so `Min` parses without overflow.

### 7.3 Float modules

The float companions use N1 for bit-level operations. `is_nan` can also use ordinary float comparison because a NaN differs from itself.

| Member | Behavior |
| --- | --- |
| Constants `Max`, `MinPositive`, `MinNormal`, `Epsilon`, `Infinity`, `NegativeInfinity`, `NaN` | Construct exact boundary and special encodings with `from_bits`. Use the format's canonical quiet NaN. |
| `is_nan`, `is_infinite`, `is_finite`, `is_negative` | `is_negative` reads the sign bit, so it is true for `-0.0`. |
| `abs`, `copy_sign(magnitude, sign)` | Sign-bit operations; never round. |
| `min(a, b)`, `max(a, b)` | NaN if either operand is NaN. `-0.0` is less than `0.0`. |
| `clamp(v, low, high)` | Traps when `low` exceeds `high` or either is NaN. |
| `floor`, `ceil`, `trunc`, `round`, `round_even` | `round` rounds halves away from zero. All preserve the sign of zero. |
| `to_bits(v)`, `from_bits(bits)` | N1 itself. |
| `total_compare(a, b) → Ordering` | The total order of [section 5.3](Stdlib-Design#53-ordering). |
| `equals(a, b)`, `hash(v)` | [Section 5.2](Stdlib-Design#52-equality-hashing-and-text). |
| `to_string(v)`, `to_fixed(v, digits: int)`, `to_exponential(v, digits: int)` | [Section 7.5](Stdlib-Design#75-float-text-conversion). `to_fixed` gives exactly `digits` fraction digits (0 through 100), correctly rounded, ties to even. |
| `parse(text) → Result<X>` | Also T1. |
| `zero() → X`, `add(left, right) → X`, `one() → X`, `multiply(left, right) → X` | The operators, rounded as float arithmetic is. They implement `Additive<X>` and `Multiplicative<X>` of [section 6.6](Stdlib-Design#66-arithmetic), with `parse` for `Parseable<X>`. |

### 7.4 `Bool`

`to_int(v) → int` gives 1 or 0; `xor(a, b)`; `compare(a, b) → Ordering`; `hash(v)`; `to_string(v)`. `parse(text) → Result<bool>` accepts exactly `true` and `false` and needs T1. `bool` conforms to `Ordered<bool>` and `Parseable<bool>` of [section 6.6](Stdlib-Design#66-arithmetic).

### 8.1 `Strings`

All of `Strings` needs T1. String operations are functions that take the string first. All positions are byte offsets into the UTF-8 encoding, of type `int`. No member is named `length`: `byte_length` and `scalar_count` say which unit they count. An offset that is out of range, or not on a character boundary where one is required, traps.

| Member | Behavior |
| --- | --- |
| `byte_length(s) → int` | Constant time. |
| `scalar_count(s) → int` | Counts bytes that are not continuation bytes. Linear. |
| `is_empty(s) → bool` | |
| `byte_at(s, offset) → uint8` | |
| `scalar_at(s, offset) → uint32` | Decodes the character starting at `offset`. |
| `is_boundary(s, offset) → bool` | True for 0, for the byte length, and for any offset whose byte is not a continuation byte. False out of range. |
| `scalars(s)` | A built-in list of `uint32`: the scalar values in order. For-each works on it directly. |
| `scalar_offsets(s)` | A built-in list of `(int, uint32)`: each starting offset with its scalar value. |
| `slice(s, start, end) → string`, `slice_from(s, start) → string` | Both ends on boundaries, `start` not above `end`. |
| `equals(a, b) → bool`, `hash(s) → uint32`, `compare(a, b) → Ordering` | [Sections 5.2](Stdlib-Design#52-equality-hashing-and-text) and [5.3](Stdlib-Design#53-ordering). |
| `starts_with(s, prefix)`, `ends_with(s, suffix)`, `contains(s, needle)` `→ bool` | The empty string is a prefix, suffix, and substring of every string. |
| `index_of(s, needle) → int`, `index_of_from(s, needle, from) → int` | Offset of the first occurrence at or after `from`, or -1. An empty needle matches at `from`. |
| `last_index_of(s, needle) → int` | Offset of the last occurrence, or -1. |
| `split(s, separator)` | A built-in list of strings: every piece between occurrences, left to right without overlap. Empty pieces are kept, so `a,,b,` gives four pieces and the empty string gives one. An empty separator traps. |
| `split_limit(s, separator, limit)` | At most `limit` pieces; the last holds the remainder. `limit` below 1 traps. |
| `lines(s)` | Splits at LF; a CR immediately before an LF is removed; a final empty piece after a trailing LF is dropped. |
| `join(parts: string[list], separator) → string` | Joins the parts in order. When the accumulated bytes exceed 2,147,483,647, it traps with `joined text exceeds the maximum text length`. |
| `repeat(s, count) → string` | A negative count traps. |
| `trim(s)`, `trim_start(s)`, `trim_end(s)` | Remove space, tab, LF, vertical tab, form feed, and CR. |
| `strip_prefix(s, prefix)`, `strip_suffix(s, suffix)` `→ Optional<string>` | The remainder when the affix is present. |
| `replace(s, target, replacement)`, `replace_first(...)` | Every non-overlapping occurrence, left to right. An empty target traps. |
| `to_ascii_upper(s)`, `to_ascii_lower(s)`, `equals_ignore_ascii_case(a, b)` | Change or ignore only the letters A through Z and a through z. |
| `pad_start(s, width, pad: string)`, `pad_end(...)` | Pads to `width` scalar values with copies of `pad`, which must be one scalar value. |
| `reverse(s) → string` | Reverses the order of scalar values. |
| `to_bytes(s)` | A built-in list of `uint8`, a copy. |
| `from_bytes(bytes: uint8[list]) → Result<string>` | `Encoding` error with the offset of the first invalid byte. |
| `from_bytes_lossy(bytes: uint8[list]) → string` | Each maximal invalid sequence becomes one U+FFFD. |
| `from_scalars(scalars: uint32[list]) → string` | Traps for a value that is not a Unicode scalar value. |

Functions that return several strings return a built-in list, not an `ArrayList`: the built-in for-each works on it, and `Std.Text` then needs nothing from `Std.Collections`.

**Search algorithm.** The searches, comparisons, trims, splits, `lines`, replacements, ASCII case mappings, `scalar_count`, and `hash` run on the `neura.text`, `neura.hash`, and `neura.encoding` kernels (P2a). The text searches use the two-way string-matching algorithm, so a search is linear in the length of the text it reads plus the needle's length, never their product. A kernel is charged by the work its arguments allow (P2a), so the steps of each member are linear: `index_of` and `index_of_from` search in windows that start at 128 bytes and double, so their steps grow with the distance from `from` to the occurrence rather than with the rest of the text, and a loop that calls `index_of_from` after each occurrence is linear in the text; `split`, `split_limit`, and `lines` find every separator in two kernel calls over the text (one counts, one writes the offsets) and then slice the pieces, so they are linear in the text plus the number of pieces.

**UTF-8 validity** follows the Unicode definition: shortest form only, no surrogates, nothing above 0x10FFFF. The validator, the `neura.encoding.utf8_check` and `utf8_validate` kernels, must agree with the validation NVM performs when constructing text; its Neura original is the oracle of the `strings` and `utf8` tests.

**Unicode scope.** `Std.Text.Strings` handles UTF-8 encoding, decoding, and iteration for all Unicode scalar values. Its original ASCII case and classification methods keep their scope. The [`String` companion](StandardLibrary#string) adds a fixed whitespace set for strip and indentation, Unicode 17.0.0 case conversion and folding, and standard charset conversion from `Std.Text.Charsets`. These are ordinary Neura routines with embedded Unicode data and use no host locale or charset services.

### 8.4 `Regex`

A class holding a compiled regular expression. Needs T1 only: its types are all concrete. Matching runs in time proportional to the pattern size times the input length and never backtracks.

**Syntax.** Literals; `.`; character classes with ranges and negation; `\d`, `\w`, `\s` and their negations (ASCII definitions); `\t`, `\n`, `\r`, `\\`, escaped metacharacters, and `\u{...}`; anchors `^` and `$`; `\b` and `\B`; grouping, non-capturing groups, and named groups; alternation; the quantifiers `*`, `+`, `?`, `{n}`, `{n,}`, `{n,m}`, each with a lazy form. **Not supported:** backreferences, lookahead, lookbehind, possessive quantifiers, and Unicode property classes; a pattern that uses them fails to compile.

**Compilation.** The module functions `compile(pattern) → Result<Regex>` and `compile_with(pattern, flags: RegexFlags) → Result<Regex>`. `RegexFlags` is a class with three `bool` fields: `ignore_ascii_case`, `multi_line`, `dot_all`. A recursive-descent parser builds a syntax tree, which is a concrete recursive payload enum (literal, class, concatenation, alternation, repetition, group, assertion). A compiler turns it into a program whose instructions are another payload enum: scalar, any, class, split (two targets in priority order), jump, save, assert, and match. Limits: a repetition count of at most 1,000, at most 10,000 instructions, and group nesting of at most 250. Exceeding a limit, or a syntax error, returns a `Parse` error with the pattern offset.

**Matching.** A Pike machine: it advances a list of threads over the input one scalar value at a time, in priority order, with at most one thread per instruction per position. Each thread carries its capture positions. The result is the leftmost match, and among matches at that start the one a backtracking matcher would find first. It reports byte offsets.

| Member | Behavior |
| --- | --- |
| `is_match(input) → bool`, `matches_fully(input) → bool` | |
| `find(input) → RegexMatch`, `find_from(input, offset) → RegexMatch` | The first match at or after the offset, or `nil` when none exists. A successful match is always a real object, including an empty match. |
| `find_all(input)` | A built-in list of `RegexMatch`: successive non-overlapping matches. After an empty match the search resumes one scalar value later. |
| `replace_all(input, replacement) → string`, `replace_first(...)` | `$0` through `$99` and `${name}` insert groups; `$$` is a dollar sign. A reference to a group that does not exist traps; a group that did not participate inserts nothing. |
| `split(input)` | A built-in list of strings, with the rules of `Strings.split`. |
| `group_count: int`, `pattern: string` | Get-only fields ([accessors](Types#accessors)), set at compilation. |

`RegexMatch` is an immutable class: the get-only fields `start` and `end` (byte offsets), `text()`, `group(index) → Optional<string>`, `group_start(index) → int` (-1 when the group did not participate), and `named_group(name) → Optional<string>`. Group 0 is the whole match. Its capture positions are kept in a list, so it is not marked `#Immutable` and tasks cannot share it.

### 10.2 `BigInteger`

An immutable arbitrary-precision integer. Its magnitude is a list of limbs, so the class is not marked `#Immutable`, and a task cannot be given one or read the constants `Zero`, `One`, and `Ten`. Parsing uses T1 and conversion to `float64` uses N1.

- **Layout.** `sign` (`int`: -1, 0, or 1) and `magnitude`, a built-in `uint32` list of limbs, least significant first, with no zero limb at the top. Zero has sign 0 and an empty magnitude. The form is unique, so equality compares the fields. No method changes the list after construction.
- **Limits.** At most 2^26 limbs; a larger result traps with `invalid argument: magnitude too large`.
- **Module functions.** The constants `Zero`, `One`, `Ten`; `of_int64`, `of_uint64`; `parse(text)` and `parse_radix(text, radix)` returning `Result<BigInteger>`, with the grammar of [section 7.1](Stdlib-Design#71-integer-modules) and no range failure.

| Operation | Algorithm |
| --- | --- |
| `add`, `subtract` | Limb-wise with carry or borrow held in `uint64`; signs handled by comparing magnitudes. |
| `multiply` | Schoolbook with `uint64` partial products, which fit by the limb row of [section 7.2](Stdlib-Design#72-arithmetic-without-wrapping-intrinsics). When both operands have at least 48 limbs, Karatsuba: split at half of the larger length and recurse. |
| `divide`, `remainder` | Knuth's Algorithm D in base 2^32. The quotient truncates toward zero and the remainder takes the dividend's sign, matching the integer operators. A single-limb divisor uses the short division loop. A zero divisor traps (reason 1), from the division it performs. |
| `divide_and_remainder(other) → (BigInteger, BigInteger)` | Both results from one division, as a tuple. |
| `floor_mod(m)` | Non-negative result for a positive modulus. |
| `pow(exponent: int)` | Square and multiply. A negative exponent traps. |
| `gcd(other)` | Euclid's algorithm with `remainder`; the result is non-negative. |
| `mod_pow(exponent, modulus)` | Left-to-right binary exponentiation, reducing after each step. A negative exponent or a non-positive modulus traps. |
| `mod_inverse(modulus) → BigInteger` | Extended Euclid. Returns `nil` when no inverse exists. |
| `negate`, `abs`, `sign`, `is_zero`, `is_even` | |
| `shift_left(n)`, `shift_right(n)` | `shift_right` rounds toward negative infinity. A negative `n` traps. Limb shifts use counts from 1 through 31, so the built-in shifts never trap. |
| `bit_length() → int`, `test_bit(n) → bool` | Of the magnitude. |
| `compare_to(other) → Ordering`, `equals(other)`, `hash_code()` | Hash: start at 0, combine each limb from most to least significant, then negate (wrapping) for a negative value. |
| `to_int64() → Optional<int64>`, `to_float64() → float64` | `to_float64` rounds to nearest, ties to even, and gives an infinity beyond the range. |
| `to_string()`, `to_string_radix(radix)` | Radix 10 divides repeatedly by 10^9 and joins nine-digit groups. |

`BigInteger` has no bitwise and, or, or exclusive or.

### 10.3 `BigDecimal`

An immutable decimal number stores an unscaled `BigInteger` and an `int` `scale`, representing unscaled × 10^(-scale), in the read-only fields `unscaled` and `scale`. Parsing uses T1 and float conversion uses N1.

- `equals` and `compare_to` are numeric, so `2.0` equals `2.00`. `hash_code` is computed on the form with trailing zeros stripped.
- `add` and `subtract` give the larger scale; `multiply` gives the sum of the scales; all are exact.
- Division always takes an explicit result scale and `RoundingMode`: `divide(other, scale, mode)`. There is no exact division that could fail on a non-terminating quotient.
- `RoundingMode` is a fieldless enum, in order: `Up`, `Down`, `Ceiling`, `Floor`, `HalfUp`, `HalfDown`, `HalfEven`, with Java's meanings.
- Other members: `set_scale(scale, mode)`, `round(precision, mode)`, `strip_trailing_zeros`, `negate`, `abs`, `sign`, `pow(exponent: int)`, `to_big_integer(mode)`, `to_float64()`, and the module functions `of_int64`, `of_big_integer(value, scale)`, `of_float64(v)` (the exact binary value; NaN and infinities trap), and `parse(text) → Result<BigDecimal>`.
- `to_string` always uses plain notation with exactly `scale` fraction digits when the scale is positive, and appends zeros for a negative scale (zero with a negative scale prints as `0`).
- A scale that leaves the `int` range traps (reason 1).

### 11.1 `Std.Io`

**`Console`** is the module that replaces `SysIo.println`. It needs P2.

| Member | Behavior | Also needs |
| --- | --- | --- |
| `print_line(s: string)` | Writes the text and one LF through `neura.console.write_line`. A failed write traps with `console write failed`. | F1 for the message |
| `try_print_line(s: string) → Result<Unit>` | The same write, returning the failure. | |
| `write(s)`, `error_line(s)`, and their `try_` forms | Write raw text through `neura.console.write`, to output or to the error stream. | T1 (text to bytes) |
| `format(pattern, args...)`, `vformat(pattern, args)`, and their `try_` forms | Render a [format string](StandardLibrary#console-formatting) to UTF-8 without calling a host service. | |
| `print`, `println`, `eprint`, `eprintln`, and their `try_` forms | Format first and then write to output or to the error stream. The newline forms append one LF. | T1, P2 |
| `read_line() → Result<Optional<string>>` | A line without its terminator; `None` at the end of input. | T1 |
| `output() → ByteSink`, `error() → ByteSink`, `input() → ByteSource` | The console as streams. | |

Console output is unbuffered in the library. Each completed format is sent in program order through the existing raw write paths. The byte paths repeat partial writes until they finish or return an error.

**Streams are function values.** A reader or writer is one operation with a concrete signature, which is what a native function value is, and a bound method supplies one from any object. The library declares no `ByteReader`, `ByteWriter`, `TextReader`, or `TextWriter` interface.

| Shape | Type | Contract |
| --- | --- | --- |
| `ByteSource` | `(int) → Result<uint8[list]>` | Called with a maximum count of at least 1. Returns a new list of 1 through that many bytes, or an empty list at the end of the stream. |
| `ByteSink` | `(uint8[list]) → Result<Unit>` | Writes every byte, repeating partial host writes. Does not keep the list. |
| `TextSink` | `(string) → Result<Unit>` | Writes the string. |

The three names are this page's shorthand. A type overlay cannot name a function type, so library source spells each type out. Reading the method `read` of a `File` as a value binds the file and gives a `ByteSource`; a closure over anything else gives one too. Closing is not part of a stream: the code that opened a resource closes it.

| Class | Behavior | Needs |
| --- | --- | --- |
| `ByteBuffer` | An in-memory accumulator over a built-in `uint8` list. `write` (a `ByteSink` when bound), `to_list()`, the read-only field `size`, `clear()`, and `reader()`, a `ByteSource` over a copy. Equality, hashing, and text use the current ordered bytes. A reader's position is independent of its buffer, and mutating a buffer used as a hash key invalidates that key's stored hash. | None |
| `BufferedReader` | Built from a `ByteSource`. Holds up to 8,192 bytes (configurable, at least 16). `read` is a `ByteSource`; `read_exact(count) → Result<uint8[list]>` fails with kind `UnexpectedEnd`; `read_all()`. | None |
| `BufferedWriter` | Built from a `ByteSink`. Collects up to 8,192 bytes and passes them on when full and on `flush() → Result<Unit>`; the read-only field `buffered` is the number of bytes waiting. It does not close anything. | None |
| `Utf8Reader` | Built from a `ByteSource`. `read_scalar() → Result<Optional<uint32>>`, `read_line() → Result<Optional<string>>`, `read_to_end() → Result<string>`. Invalid UTF-8 fails with kind `InvalidData`. | T1 |
| `Utf8Writer` | Built from a `ByteSink`. `write` is a `TextSink`; `write_line(s)` adds one LF. | T1 |

`read_line` ends a line at LF and removes it, along with a CR immediately before it. A final line without an LF is returned; after that the result is `None`.

### 11.2 `Std.Fs`

Needs P2 for every host operation and T1 for `Path`.

**`Path`** is an `#Immutable` class holding normalized text.

- The separator is `/` on every host. `\` is an ordinary character in `Path`. The Windows file-system host also accepts `\` as a separator.
- **Normalization at construction.** Repeated separators collapse, `.` components are removed, and a trailing separator is removed except for a root. An empty result is `.`. `..` components are kept because removing them can change where a path with links leads. A relative path starting with a drive designator followed by more components keeps a leading `./`, as in `./C:/x`. For example, `Path.of("C:").join("x")` remains relative.
- The read-only field `is_absolute` is true for paths rooted at `/` or at an ASCII letter followed by `:/`, such as `C:/`, on every host. Roots compare by their UTF-8 bytes, so `C:/`, `c:/`, `D:/` and `/` are distinct. A leading `//` collapses like other repeated separators. `Path` has no UNC root representation.
- Module function `of(text)`. Members include `join(other: string) → Path`, `parent() → Path`, `file_name()`, `stem()`, `extension()`, `components()`, `resolve_lexically() → Path`, `starts_with(other: Path) → bool`, and `relative_to(base: Path) → Path`. An absolute argument to `join` replaces the path. `parent` returns `nil` when the path has no parent. `relative_to` returns `nil` when it cannot express the path relative to the base. `file_name`, `stem`, and `extension` return `Optional<string>`. The extension is the text after the last `.` of the file name when that dot is not the first character. `components` returns a built-in list of strings. Equality, hash, ordering, and text use the normalized path.

**`File`** is a class wrapping a host file ID. The module functions `open(path, mode: OpenMode) → Result<File>` and `with_open<T>(path, mode, body)`, the scoped helper of [section 5.5](Stdlib-Design#55-resources). `OpenMode` is a fieldless enum: `Read` (must exist), `Write` (create or truncate), `Append`, `ReadWrite` (must exist), `CreateNew` (fails with `AlreadyExists`). Members: `read` (a `ByteSource` when bound), `write` (a `ByteSink` when bound), `seek(offset: int64, origin: SeekOrigin) → Result<int64>` (`SeekOrigin`: `Start`, `Current`, `End`), `size() → Result<int64>`, and `close() → Result<Unit>` ([section 5.5](Stdlib-Design#55-resources)). A `File` is unbuffered.

**`Fs`** module:

| Member | Behavior |
| --- | --- |
| `read_bytes(path) → Result<uint8[list]>`, `read_text(path) → Result<string>` | `read_text` fails with `InvalidData` for invalid UTF-8. Both close the file on every path, including a failed read. |
| `write_bytes(path, bytes)`, `write_text(path, text)`, `append_text(path, text)` `→ Result<Unit>` | Create the file if needed; the `write_` forms truncate. A failed write is reported after the file is closed. |
| `exists(path) → Result<bool>` | `Ok(false)` for `NotFound`; other failures are errors. |
| `metadata(path) → Result<FileMetadata>` | `FileMetadata` is a class with the read-only fields `kind` (`FileKind`: `File`, `Directory`, `Other`), `size: int64`, and `modified: Instant`. |
| `list(path)` | A `Result` of a built-in list of `Path`: the directory's entries joined to `path`, sorted by name bytes. |
| `create_directory(path)`, `create_directories(path)` | The second creates missing parents and succeeds when the directory exists. |
| `remove_file(path)`, `remove_directory(path)` | `remove_directory` requires an empty directory. |
| `remove_tree(path)` | Removes depth first, in sorted order, without descending into an entry of kind `Other`. Stops at the first error. |
| `rename(from, to)`, `copy_file(from, to)` | `copy_file` streams through a 65,536-byte buffer, replaces an existing target, and closes both files on every path. |

"On every path" is written out in each function as explicit `match` arms that close before returning the error. There is nothing to defer to.

### 11.3 `Std.Program`

This module replaces `SysIo.Entry` ([section 4.6](Stdlib-Design#46-retired-built-ins)). It needs P3.

- **`Entry`** is a module with one requirement, `main(args: string[]) → ExitCode`. A program's entry module inherits it and overrides `main`, as every program does. Program arguments arrive only through this parameter.
- **`ExitCode`** is a payload enum: `Ok`, `Failure`, `Status(int)`, and the named statuses `SeriousFailure` (2), `CommandNotFound` (127), `IllegalInstruction` (132), `Breakpoint` (133), `Abort` (134), `ArithmeticError` (136), `OutOfMemory` (137), `BusError` (138), `SegmentationFault` (139), `CpuTimeExceeded` (152), and `FileSizeExceeded` (153). `Ok`, `Failure`, and `Status` map to 0, 1, and the given value. A `Status` outside 0 through 255 traps with `invalid argument: exit status`. A payload enum lets a program return any status without a host call. Neura enums cannot carry explicit integer values, so the compiler and `status_of(code) → int` hold the table; the named variants follow declaration order after `Status`, so the original three keep their ordinals.
- **`status_of(code: ExitCode) → int`** returns the status a variant stands for, trapping for an invalid `Status`.
- **`Environment.get(name: string) → Lookup`**, where `Lookup` is a payload enum: `Found(string)`, `Missing`, and `Failed(Error)`. A purpose-built enum reads better here than a `Result` of an `Optional`. Needs P2.
- **`Process.exit(status: int)`** ends the run with that status through `neura.process.exit` and does not return. A status outside 0 through 255 traps. The overload `Process.exit(code: ExitCode)` exits with `status_of(code)`. Needs P2. Returning from `main` is preferred; `exit` is for leaving from deep inside a program.

### 11.4 `Std.Net`

The contract tree, the TCP stream and listener, and the packages of 0.3.0. The 0.3.0 part is proposed: autonomous agents implemented it as [the networking design](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) records, and it awaits the owner's confirmation. A member that needs a host service this runtime lacks traps with `unsupported: <Module>.<member> is not implemented in Neura 0.3.0 (<reason>)` and is marked `@stub` in its source; the design note lists each one with the service it needs. Addresses, views and messages are heap objects under the tracing collector, so the specification's "zero-copy" and "zero-allocation" are not provided: an `IoSlice` is a view over one byte list, copied only when asked. Clocks and random sources are injected, so retries, caches, masks and identifiers repeat for the same inputs.

**TCP.** A call waits for its result; in a program with tasks the waiting task parks and the others run, and cancelling its scope ends the wait with kind `Cancelled` ([Concurrency](Concurrency#104-host-io)). Needs P2 and T1.

- `TcpStream`: the module functions `connect(host: string, port: int, timeout: Duration) → Result<TcpStream>`, `with_connection<T>(host, port, body)`, the scoped helper of [section 5.5](Stdlib-Design#55-resources), and `adopt(connection: AcceptedConnection) → Result<TcpStream>` (0.3.1), which turns a connection another task accepted into a stream once: a later adoption fails with the Custom error `net.adopted`, and one after close with `Closed` ([Concurrency 8.4](Concurrency#84-accepted-connections-a-single-owner-hand-off)). Members `read` (a `ByteSource` when bound), `write` (a `ByteSink` when bound), the field `read_timeout: Duration` (zero, the initial value, for none; an expired timeout fails with kind `TimedOut`; assigning a negative duration traps with `invalid argument: negative timeout`), `shutdown_write()` (0.3.1), which ends the writing side through `neura.net.shutdown` so the peer reads the end while this end can still read (while a started write has not been waited for it is refused as a write is, see `TcpPending`), `set_write_timeout(timeout: Duration)` and `write_timeout() → Duration` (0.3.1, spelled as `TlsStream`'s), and `close()`. A write is one host request that writes every byte (`neura.net.write` version 4). It waits at most the write timeout, the whole write counted; zero, the default, waits without limit, which is the behavior before 0.3.1, and a negative timeout traps with `invalid argument: negative timeout`. The timeout is an argument of the request and the host bounds the write by it, so a program with a timeout needs no clock and no task: one with native bindings may use it ([Concurrency 3](Concurrency#3-rules-in-brief)). A write whose timeout passes fails with kind `TimedOut` and the message `stream write timed out after N bytes`, where N is the number of bytes the socket took, which the peer holds. A write whose connection fails after the socket took N > 0 bytes (a reset by the peer, for one) fails with that error's kind and the message `stream write failed after N bytes`; with nothing taken it fails with the plain error, as before. Either way the writing side has then ended, so every later `write` and `start_write` fails at once with that same error and sends nothing, while `read`, `shutdown_write` and `close` still work. A write answer that cannot be, such as a count above the length, is an `Other` error and ends the writing side too. A host error 12 that reports no count (the platform gave the connection up before the socket took a byte) is the different `TimedOut` message `stream write failed: the connection timed out` and does not end the writing side by this rule; after the socket took some bytes the host answers the platform's timeout with the same count and code as the write timeout, so it is reported as one and ends the writing side. A write that is cancelled while it waits fails with kind `Cancelled` and the message `stream write cancelled after N bytes`, where N is the number of bytes already sent, and a later write goes on after them. Its started forms, `start_read` and `start_write`, are in `TcpPending`.
- `TcpListener`: the module function `bind(host: string, port: int) → Result<TcpListener>`. Members `accept() → Result<TcpStream>`, the read-only field `local_port: int`, and `close()`. Port 0 asks the host for a free port. Since 0.3.1, `accept_handle() → Result<AcceptedConnection>` accepts the same way and returns a handle for another task to adopt, and `max_unadopted: int` (64 by default, 1 through 65,536) bounds the connections accepted that way and not yet adopted: at the limit `accept_handle` fails with the Custom error `net.unadopted_limit` and takes no connection. A server that serves each connection in a task also bounds how many it serves at once: `GrpcServer.ServeSettings.max_concurrent` (1,024 by default, at least 1) makes `GrpcServer.serve_on` wait at the limit until a connection's task ends before it accepts again, so new connections wait in the system's queue and none is refused. Its started form, `start_accept`, is in `TcpPending`.
- `TcpPending` (0.3.1): `start_read(stream, max)`, `start_write(stream, data)` and `start_accept(listener)` start the waiting TCP operations and return a `Std.Concurrent.Pending` of the blocking form's result, which `wait()` or a `select` arm collects ([Concurrency, section 6.1](Concurrency#61-waiting-for-a-host-request-in-a-select)). A started write is one host request that writes every byte (`neura.net.write` version 4, within the stream's write timeout as `write`): the host goes on with it while the task does other work, and a `select` arm on it is ready once the socket has taken all the data. A timeout ends it as it ends `write`, reported by its `wait()`, and whichever of a cancel and the timeout comes first decides how it ends. A stream has one started write at a time: from `start_write` until that write's `wait()` returns, every other `write` and `start_write` of the stream, and `shutdown_write`, fails at once with an Io error of kind `Other` and the message `stream write refused: a started write has not been waited for`, and sends nothing, because how much the started write has sent is not known before then: an end of the stream would reach the peer after a prefix of unknown length. A started write that is abandoned, closed or dropped without a `wait()` therefore ends the stream's writing side; close the stream. After `abandon()` or `close()` of its `Pending`, even of a write that had already completed, the later writes fail with the `Other` message `stream write refused: a started write was abandoned`, and `shutdown_write` works again; after a drop the library learns of nothing, so they keep the message that it has not been waited for, and `shutdown_write` stays refused. A started write that fails after it sent some bytes ends the writing side as `write` does. A cancel reaches it to its end: `wait()` then returns `Cancelled` with the number of bytes sent, and the peer holds that prefix, so the stream's next write continues the byte stream right after it; close the stream unless the protocol can resume at that count. A write answer that reports more bytes than were given is an error. On a closed stream or listener nothing is started and `wait()` returns `Closed`; closing one while an operation is pending settles that operation with `Closed` at the next scheduling point, and on POSIX hosts releases the socket at the close, so a later connect to a closed listener's port is refused (on Windows the socket is released when the operation settles). A program that imports `TcpPending` is a task image; one that imports only `TcpStream` or `TcpListener` is not.
- `AcceptedConnection` (0.3.1): the `#Immutable` handle of `TcpListener.accept_handle` and `TlsAcceptor.accept_handle`, with `kind` (`ConnectionKind.Tcp` or `Tls`), the TLS server settings, the host's `id`, `label` (the peer's `address:port`, IPv6 in brackets, empty when the host reported none) and `close()`, which releases a connection no task will serve, and the codes `AdoptedCode`, `LimitCode` and `KindCode`. It crosses a spawn or a channel ([Concurrency 8.4](Concurrency#84-accepted-connections-a-single-owner-hand-off)).
- A port outside 0 through 65,535 traps.
- On Windows a connection to a port where nothing listens is refused only after the operating system has retried it, which takes longer than on Linux or macOS. A connect, or a TLS or HTTP/2 connect with a handshake timeout, whose timeout ends first fails with `TimedOut`, not `ConnectionRefused`: a 250 ms timeout did so on the Windows CI runner. Give a connect that must tell the two apart a timeout of seconds.
- `Std.Net.Http.Fetch` (0.3.0) sends one HTTP request through the host's `neura.http.fetch` service: `request(method, url)` builds a `Request` (no headers or body, a 30-second timeout, same-origin credentials) whose `with_header`, `with_body`, `with_text`, `with_timeout` and `with_credentials` return changed copies; `send()` returns `Result<Response>`, and `get` and `post_text` are shorthands. Any status is `Ok`; `Err` means no response, and `failure_of` classifies it as a `FetchFailure` (`TooLarge`, `Busy`, `OutcomeUnknown`, and since 0.3.1 `RedirectDenied` and `NotProcessed`, are custom errors, the rest I/O kinds). The native host supports absolute HTTP(S) URLs under an explicit `http_client` grant. It never follows a redirect from HTTPS to HTTP or one that would resend the body to another origin (`RedirectDenied`), and sends only `Accept`, `Accept-Language` and `Content-Language` of the caller's fields to another origin. A grant limited to listed origins (`--allow-http-client=origin,...`) refuses any other origin, at every redirect and after name resolution, with `CapabilityDenied` whose path is the refused origin; without a list the grant reaches every origin. `NotProcessed` means an HTTP/2 peer stated that it did not process the request. [Native HTTP client services](NVM#http-client-services)
- Service arguments: `connect` takes the host text, the port, and the timeout in nanoseconds; `listen` takes the host text and port; `accept` takes a listener ID; `read` takes a socket ID, a maximum count, and a timeout in nanoseconds (0 for none); `write` takes a socket ID and bytes; `close` takes either kind of ID.

**Contracts.** One interface per module at the root of `Std.Net`:

- `Endpoint<Addr>`: `address() → Addr`. `Listener<Addr, Conn>` is an endpoint and `Closeable` with `accept() → Result<Conn>`; `Connector<Addr, Conn>` is an endpoint with `connect() → Result<Conn>`.
- `Transport<In, Out>` is `Closeable` with `receive() → Result<Optional<In>>`, `None` once the peer has finished, and `send(Out) → Result<Unit>`, all or an error. `FramedTransport<Frame>` is `Transport<Frame, Frame>`. `MultiplexedTransport<StreamId, Frame>` adds `open_stream(bidirectional)`, `accept_stream`, `send_on`, `receive_on` and `finish_stream`.
- `Service<Req, Resp>`: `call(Req) → Result<Resp>`; `Service.of(func)` wraps a function. `Filter<Req, Resp, In, Out>`: `apply(Req, next: Service<In, Out>) → Result<Resp>`; `SimpleFilter<Req, Resp>` keeps the types. A filter is not a service: `Filter.bind(filter, service)` gives one, `Filter.compose(outer, inner)` nests two filters, and a `FilterChain<Req, Resp>` runs its filters in the order added around the service given to `then`.

**Packages.**

- `Std.Net.Core`: `Ipv4Addr` and `Ipv6Addr` are immutable addresses with strict parsers (dotted decimal; the RFC 4291 forms with an optional `%zone`, which takes part in equality), canonical text (RFC 5952) and range predicates; `IpAddr` is an enum over the two, a mapped `::ffff:a.b.c.d` stays IPv6, and `SocketAddr` adds a port (`[2001:db8::1]:443`). `UnixAddr` holds a path or a Linux abstract name (`@name`), at most 107 bytes. `CidrBlock` tests membership, and `PrefixTrie<V>` gives the longest-prefix match. `IoSlice` and `IoSliceList` gather byte views and `write_gather` writes them through a writer that may take fewer bytes than offered; `ByteRing` is a fixed-capacity ring. `Uri` parses, resolves, normalizes and builds RFC 3986 references, `Urn` parses RFC 8141 names, `Query` reads query strings as pairs or an `a[b]` tree, `PercentEncoding` encodes components and form data, `Punycode` implements RFC 3492, and `Idna.map_uts46` uses Unicode 17.0.0 for nontransitional mapping and NFC. Call it before converting a name to A-labels: `Idna.to_ascii` applies the UTS 46 validity criteria with CheckHyphens, CheckJoiners and CheckBidi (an `xn--` label is decoded and checked the same way), `to_ascii_strict` adds UseSTD3ASCIIRules, and `is_valid_label` checks one label as a name of its own; Unicode's IdnaTestV2.txt 17.0.0 runs as a test: its two rows that hold surrogates, which no Neura string can, are skipped, and 68 rows whose only error is A4_2 for a final root dot pass with the dot, because `to_ascii` keeps a root label. Two limits stay in 0.3.1: there is no vectored I/O, neither a scatter read (`readv`) nor a host vectored write (`neura.net.write_vectored`), so `write_gather` and `IoSliceList.write_to` write slice by slice; and an IPv6 `%zone` is kept as text and never mapped to an interface index, which is a host matter.
- `Std.Net.Socket`: `StreamSocket<Addr>` (a byte `Transport` with addresses, half-close and a read timeout), `DatagramSocket<Addr>` and `SeqPacketSocket<Addr>`, which `UnixSeqPacketSocket` and `UnixSeqPacketListener` (0.3.1) implement over `AF_UNIX` `SOCK_SEQPACKET` on Linux, and which fail with `Unsupported` elsewhere: each `send` is one record and refuses an empty one with `InvalidInput`, each `receive` one record, cut at the limit with `truncated` set, and a zero-length record from another program reads as the end of the connection. `TcpSocket`, `TcpServer` (a `Listener`) and `TcpConnector` (a `Connector`) run over the TCP services; an accepted socket's peer address is the one the host's accept reported (`neura.net.accept` version 3), as is that of a `TcpStream` from `TcpListener.accept` or `accept_handle` (its text) and of a `TlsStream` adopted from `TlsAcceptor.accept_handle`. `SocketOptions` builds and checks `SO_REUSEADDR`, `SO_REUSEPORT`, `TCP_NODELAY`, `TCP_FASTOPEN`, `TCP_USER_TIMEOUT`, keepalive timers, buffer sizes, broadcast and Multipath TCP per socket kind. `UdpSocket`, the Unix-domain `UnixStream`, `UnixListener` and `UnixDatagram` (paths and the Linux abstract namespace), applying options and `send_file` run over the host's socket services. The host services also offer raw sockets, options that precede bind, half-close, local address lookup, stream relay, zero-copy sends where available, UDP segmentation and coalesced receive, and selection of the executing program's I/O wait backend. Raw IP operations need the raw capability in addition to network access. Socket features that depend on the OS or its configuration return a typed error if unavailable.
- `Std.Net.Dns`: a stub resolver in Neura. `Name`, `Wire` and `Message` encode and decode RFC 1035 messages with compression (forward pointers and loops rejected) and the A, AAAA, NS, CNAME, PTR, MX, TXT, SOA, SRV, NAPTR and OPT records, other types as raw bytes. `HostsFile` and `ResolvConf` parse their files. `DnsCache` caches by TTL with RFC 2308 negative caching. `StubResolver` consults hosts, then the cache, then a `DnsTransport`: it expands the search list, follows CNAMEs, matches IDs and questions, falls back to TCP on truncation, retries, rotates servers and routes name suffixes to their own servers. `TcpDnsTransport`, `UdpDnsTransport` and `SystemResolver` (the operating system's resolver, which blocks every task while it waits) run over host services, and `DotTransport` over the host's TLS. `DohTransport` uses an injected `Http.Transport` or the default HTTP host transport. `DoqTransport` exchanges DNS messages over a verified connection of the general QUIC provider (`Std.Net.Quic`'s host services) with ALPN `doq`, with an optional explicit CA bundle: one connection and one stream per query, the query and its FIN, the reply up to the server's FIN, then the connection is closed. A query does not hold up other tasks: each wait is an overlapping host request, and the cancellation of its task's scope ends the query with `Cancelled`. Each wait has its own limit, enforced by the host with no clock capability: five seconds for the handshake, half a second to send the query, and five seconds for the reply, so an exchange can wait up to about ten and a half seconds; a scope with a deadline bounds the whole. Its failures are `CapabilityDenied`, `PermissionDenied`, `NotFound` (a missing CA bundle), `InvalidInput`, `TimedOut`, `UnexpectedEnd`, `ConnectionReset`, `Closed`, `Cancelled` and `Other`, as its module documentation lists them, and the message names the step, with the QUIC error code where the server ended the stream or connection. The reply is judged when its read ends; after a reply that breaks the protocol the client closes the connection with DOQ_PROTOCOL_ERROR, and otherwise with DOQ_NO_ERROR. The query is not padded (RFC 9250 section 5.4); a caller can add the EDNS(0) padding option itself. `Mdns` exchanges a question over link-local multicast and accepts replies from the ingress interface network for a window of at most five seconds. `SrvLookup` and `NaptrLookup` produce `SocketAddr` lists for the load balancers. A limit of 0.3.1: a NAPTR REGEXP field is returned as text and not evaluated, as there is no POSIX ERE engine, so `NaptrLookup.follow` follows replacement rules only and says so when only regexp rules match.
- `Std.Net.Tls`: `TlsConfig` validates client and server configurations (TLS 1.2 and 1.3, ALPN, SNI, CA file, mutual TLS). `TlsStream`, `TlsConnector` and `TlsAcceptor` are a stream, a connector and a listener over the host's TLS services, which the release archives and a build configured with `NEURA_ENABLE_SERVER_TLS` have (OpenSSL 4.1); in another build they fail with `Unsupported`. The providers support exact version ranges and mutual TLS with explicit trust and credentials. Hostname and certificate checks are on by default for clients. kTLS is an opt-in handshake setting on systems whose OpenSSL and kernel support it. `DynamicCertResolver` polls configured paths for changes and swaps certificate bundles atomically. `Acme` computes RFC 8555 challenge values and uses an HTTPS transport and an explicit signing key for its client flow. `Spiffe` parses SPIFFE IDs and checks X.509 and JWT SVIDs against explicit trust and a required trust domain. `TlsStream.peer_certificate_chain` provides the verified DER chain for a live connection. Since 0.3.1, `TlsAcceptor.accept_handle` takes only the TCP connection and returns an `AcceptedConnection` carrying the acceptor's settings, `TlsAcceptor.max_unadopted` bounds such connections as `TcpListener`'s does, and `TlsStream.adopt` runs the server handshake in the adopting task within the acceptor's `handshake_timeout` (30 seconds when it is zero); a failed handshake closes the connection and fails that call alone. An adopted stream uses the overlapped TLS services, and a read timeout of zero means 30 seconds ([Concurrency 8.4](Concurrency#84-accepted-connections-a-single-owner-hand-off)). After a cancelled or timed-out write the stream has ended, and every later call on it reports that same error (`Cancelled` or `TimedOut`). `Handshake.tls13` drives an OpenSSL engine over a caller-supplied stream. `Handshake.dtls13` drives the TLS provider’s DTLS 1.3 record engine and cookie-validating server listener over a bound UDP socket; `Handshake.dtls_peer_certificate_chain` provides the verified DER chain of such a transport. See [known DTLS limitations](https://github.com/libneura/neura/blob/main/docs/lang/Neura0.3.1.md#dtls-13-limitations).
- `Std.Net.Quic`: RFC 9000 variable-length integers and stream ID rules, RFC 9221 DATAGRAM frames, the `CongestionController` interface with `NewReno`, `Cubic` and `Ledbat` as library state machines that do not drive a connection's sending (the pinned QUIC stack runs its own NewReno and exposes no congestion-control hook; `Bbr.bbr3` and a configuration with `Bbr3` are a typed `Unsupported`, since BBRv3 is also still an IETF draft), a 0-RTT replay filter and session-ticket rules. `QuicEndpoint` (a `Listener`), `QuicConnection` (a `MultiplexedTransport<int64, uint8[list]>`) and `QuicStream` run over the TLS build's OpenSSL 4.1 QUIC stack and answer `Unsupported` in another build. They are immutable handles of resources the host holds, which any task may use ([Concurrency, section 8.3](Concurrency#83-host-resource-handles)): one read and one write may be pending per stream and one accept per endpoint or connection, a further one fails with `quic.busy`, and after any task closes a resource its handles fail with `Closed`. `QuicStream.finish` waits until the peer has acknowledged every byte written, or its timeout, and says which. Since 0.3.1, the started forms of `QuicStream`'s, `QuicConnection`'s and `QuicEndpoint`'s waiting operations are in `QuicPending`, not on the classes (a module that links `Pending` makes every importer a task image): it starts the waiting operations instead of waiting for them, each returning a `Std.Concurrent.Pending` of the blocking form's result that `wait()` or a `select` arm collects: `start_read(stream, maximum)`, `start_write(stream, data)`, `start_accept_stream(connection)` and `start_accept(endpoint)`, each also with a timeout ([Concurrency, section 6.1](Concurrency#61-waiting-for-a-host-request-in-a-select)). A started read or write holds its direction until the provider answers it, so a second one fails with `quic.busy` meanwhile. A program that imports `QuicPending` is a task image; one that imports only the handle modules is not. A stream the peer reset fails with `quic.stream_reset` and a connection it closed with `quic.connection_closed`, each naming the peer's error code. Limited by the pinned QUIC stack, and typed `Unsupported` before any host call: RFC 9221 datagrams (`send`, `receive`, `max_datagram_frame_size` above 0), application-directed migration, 0-RTT early data, a congestion controller other than `NewReno`, and stream limits other than the stack's 100. `QuicConfig`'s idle timeout and maximum datagram size are requested as transport parameters, a client certificate in the TLS configuration authenticates the client, and a server's client CA file requires one (mutual TLS). `QuicConfig.read_timeout` is a connection's default timeout for waiting operations; zero, the default, waits without limit, as `TcpStream.read_timeout` does. Kernel TLS offload is not applicable to QUIC and is refused with `Unsupported`. `QuicConnection.connect` takes a numeric `SocketAddr` or a host name and port; a name is resolved by the system resolver and its addresses are tried in order; an invalid argument, a rejected certificate or name, a missing capability or a cancellation stops at once, and any other failure moves on to the next address. For a name the handshake timeout is split ahead of time, without a clock: each attempt is allotted the timeout divided by the number of addresses, at least one second; attempts run in order while the allotments total no more than the timeout, and the call fails with `TimedOut` when the next one would pass it. The allotments bound the handshakes, and the resolver's own limit bounds the resolution. `peer_address()` is the peer's address on either side, and `resumed()` says whether the handshake resumed a session. `session_ticket()` gives a client the server's newest session ticket, which a later `connect` passes to resume without 0-RTT; a ticket names its server, and one issued for another server name fails with `quic.ticket`. A ticket is a credential: a TLS 1.3 resumption sends no certificate, so whoever supplies its bytes can resume against a server holding the matching key, and after a resumption the server's identity (its certificate and the name verified) is the one from the ticket's original handshake; `peer_address()` is only where the packets go. Store tickets with the same protection as private keys and load them only from storage the program trusts. A recorded trace holds their bytes, as it holds every host answer.
- `Std.Net.Http`: the server API of the backend design. A `Request` is immutable (`method`, `path`, `query`, `headers` as a copy, `client`, `scheme`, `request_id`), with a body read once, whole within `body_limit` (`body()`) or in chunks (`open_body()`). A `Response` is a status, a mutable `Headers` map, and bytes or a streamed producer; `text`, `binary`, `json`, `json_value`, `stream` and `envelope` build them, and `json` takes the codec's `encode` function. A `Router` (a `Service<Request, Response>`) holds `Routes` (`get`, `post`, `put`, `patch`, `delete`, `mount`, optionally bound to a host pattern) and middleware (`use`); `dispatch` never fails: no match is 404, another method's match 405 with `Allow`, HEAD uses GET without the body, and an `Err` is 500 with the envelope `{"error":{"code","message","request_id"}}`. `check` is the startup check. `require`, `bearer`, `same_origin`, `cors` and `request_log` are middleware. `Client` sends `ClientRequest`s over a `Transport`. `Headers`, `Method`, `Status`, `Message` (`HttpRequest<Body>`, and `HttpResponse<Body>` with a `trailers` map, empty by default, since 0.3.1), `Wire` (RFC 9112 heads and framing), `Chunked`, `Multipart`, `CacheControl`, `Cache` (RFC 9111), `Date`, `Pool` (per-host limits, idempotent retries), `Alpn` and `AltSvc` need no host. `HostBody` and `HostSink` use the assigned server worker's body services. The default client transport uses the shared Fetch binding. `H2` opens verified TLS with ALPN `h2`, sends raw frames and encodes or decodes stateless HPACK where nghttp2 is available. Since 0.3.1 it also runs whole HTTP/2 connections (RFC 9113) in Neura, with its own stateful HPACK and no nghttp2: `H2Client` (`connect_client` over TLS with ALPN `h2`, `connect_cleartext` for h2c with prior knowledge, `client_over` any byte `Transport`) sends requests with `exchange` or as `H2Stream`s read in parts, `H2Transport` runs `Http.Client` over one connection, and `serve_connection(transport, handler, settings)` serves one connection. For calls that stream, `H2Client.open_streaming` opens a stream whose response is read as it arrives, and `serve_streams(transport, handler, settings)` hands each request to its handler as an `H2ServerStream` as soon as its headers arrive, to read the body as it comes (`receive`) and send the response in parts (`send_headers`, `send`, `send_trailers`). Both refuse a malformed request with RST_STREAM PROTOCOL_ERROR before a handler sees it (RFC 9113 section 8.3.1): a `:path` that is not origin form of visible ASCII without a fragment, or `*` outside OPTIONS; an `:authority` or `host` that is not a host and port, such as one with userinfo; more than one `host`; or a `host` that names another authority than `:authority` (ASCII case ignored). `Wire.parse_request_head` and the WebSocket server handshake apply the same rules to an HTTP/1 request: an absolute-form target must name the Host value's authority. Such a stream's body has no total limit: its window comes back only as its data is taken, so it buffers at most one stream window. Before its handler starts, a request of `serve_connection` buffers up to the body limit plus the window it was last granted; under `serve_streams` a request waiting behind the running handler keeps its initial window and gets no WINDOW_UPDATE until its handler starts, so the waiting requests together buffer at most `stream_window` × `max_streams`, which the connection buffer always holds, and cannot get a live stream reset. Handlers run one at a time per connection, so with live streams head-of-line blocking is starvation, not delay: a long stream holds the connection's other calls until it ends. This is a limit of 0.3.1: serving each stream in a task of its own is planned for 0.3.2. Until then a client that needs calls to run side by side opens one connection per concurrent call, and a server serves each connection in a task of its own (`TcpListener.accept_handle`, as `GrpcServer.serve` does), so connections do not delay one another. The same holds for a stall that one client task can cause itself: with a live call open whose handler waits for the client, a unary call from the same task with a body over the stream window (64 KiB by default) waits, since the queued stream gets no window until its handler starts, and that handler waits for the live call, which waits for the blocked task; the call ends only when a read timeout passes. Make such a call on another connection, or end the live call first. When the handler returns, a response it did not end is reset with INTERNAL_ERROR, and a request it did not read to its end with NO_ERROR. `H2Stream.set_read_timeout` and `H2ServerStream.set_read_timeout` bound each read a stream's operations make, over a `TcpTransport` or a `TlsStream`. Since 0.3.1 `H2Stream.set_deadline`, `H2ServerStream.set_deadline` and the forms of `H2Client.open_stream` and `open_streaming` that take a budget give a stream a deadline on the monotonic clock instead: every read, wait for window and TLS write of the stream's operations ends when it passes, with TimedOut, and an operation started after it fails at once; a write that ends so closes the connection, as any failed write does; without the clock the budget bounds each read. `H2ServerStream.clear_deadline` lifts it, so a status can still be sent. An h2c write is not bounded, since TCP writes have no timeout. A read that times out or is cancelled fails that operation and leaves the connection usable; `serve_connection` and `serve_streams` end the connection after one: after a timed-out read as an orderly close, GOAWAY with NO_ERROR and `Ok`, and after any other with INTERNAL_ERROR and the error. A client that sent GOAWAY has closed the connection, so serving ends with `Ok` even when the client's system then resets the connection under the server's late frames, whether the server meets that reset on a write or on its next read. A reset that follows neither a GOAWAY nor the end of the client's data ends serving with the transport's error, unless a `serve_streams` handler met it and did not return it. On Windows, a reset discards the client's frames the server has not read yet, so a GOAWAY not yet read when the reset arrives is lost, and serving ends with the reset's error. `H2Settings.preface_timeout` (10 s) bounds the client's preface and first SETTINGS as a whole, so a client that sends nothing, or one octet at a time, gives its connection up; without the clock it bounds each read and allows at most 16. `idle_timeout` (5 minutes) counts only the time a server's connection has no stream open, from when it last had none, as grpc-go's MaxConnectionIdle: PINGs and SETTINGS do not reset it, and a client that keeps a stream open is a long call, which `ServeSettings.max_concurrent` bounds. A client counts it the same way, so a quiet stream, such as a WebSocket over h2c or a gRPC watch without `grpc-timeout`, is never ended by it, while a client read with no stream open fails with TimedOut. It applies over a `TcpTransport` or a `TlsStream` and replaces the TLS stream's 30-second default; without the clock it bounds each read made while no stream is open, and 64 such reads in a row end the connection, so a PING now and then cannot keep it. Zero, which only `with_timeouts` sets, waits without limit and suits only a trusted peer. `H2Client.close` sends GOAWAY, ends its writing side (`TcpStream.shutdown_write`, or TLS `close_notify`), and reads and discards until the server closes, for at most the connection buffer and one second (64 reads without the clock), so unread frames do not reset the connection under the server. Writes are the limit here: an h2c write, the GOAWAY included, has no timeout, since TCP writes have none, while a TLS write waits at most the stream's write timeout, 30 seconds by default. `H2Stream.reset_code` is the error code of the server's RST_STREAM, or -1. A connection error sends GOAWAY with its code and fails with the Custom error of the HTTP/2 error name; a stream error resets only the stream. `H2Settings` sets the header-list limit (16 KiB by default, at most 64 KiB, `MaxHeaderListLimit`), the concurrent streams a server allows (100), the stream window, the request body limit (1 MiB) and the connection buffer (8 MiB by default, at most 64 MiB, `MaxConnectionBuffer`; never less than the body limit, nor than the stream window times the concurrent streams, so the windows granted at once always fit). A server's request body limit is therefore at most 64 MiB: a larger one traps with `invalid argument: h2 settings`. Peer-controlled sizes are bounded:

  | What | Bound |
  | --- | --- |
  | A received frame | 16,384 octets (FRAME_SIZE_ERROR) |
  | A header block | four times the header-list limit, and at most 64 CONTINUATION frames (ENHANCE_YOUR_CALM) |
  | A decoded header list | the header-list limit (a server answers 431) |
  | Streams a client opens at once | `max_streams` (REFUSED_STREAM) |
  | A stream's body | its body limit (RST_STREAM CANCEL); none for a stream read as it arrives (`open_streaming`, `serve_streams`), which buffers at most its window |
  | Body buffered and not yet handed on, per connection | the connection buffer (the stream that would pass it is reset: REFUSED_STREAM on a server, before its handler runs; CANCEL on a client) |
  | Control frames in a row | 1,000 (ENHANCE_YOUR_CALM) |
  | PINGs asking for an answer, in a row | 10,000 (ENHANCE_YOUR_CALM) |

  Control frames are CONTINUATION, SETTINGS, PRIORITY, RST_STREAM, GOAWAY, PING acknowledgments, frames of unknown types, DATA without content or END_STREAM, late DATA on a stream this end reset past the window the peer had then, and a WINDOW_UPDATE that does not raise the window limiting this end's waiting DATA (the stream's or the connection's, whichever is smaller). A run ends at a HEADERS that opens a stream (received or sent), at an END_STREAM (received or sent), and after 1,024 octets of DATA content sent or received since it last ended, so a drip of one-octet grants does not end it; the PING run ends only at a stream-opening HEADERS. A stream's window is refilled as its data is taken, or as data arrives while the connection's buffered octets are under the connection buffer (and the stream under its body limit), so a client blocked sending keeps granting window to an echoing server. Frames on a stream this end reset are discarded, with their header blocks still decoded and their DATA still refilled on the connection window; the last 1,024 reset streams are remembered, or four times the stream limit if that is more, and late DATA on an older one counts in octets (one control frame per 16,384, at least one per frame of 1,024 or more), and a frame on an older closed stream is discarded by a client and answered with RST_STREAM STREAM_CLOSED by a server, never with GOAWAY. When the peer acknowledges a stream window lower than 65,535, the windows of streams opened before follow it, as the peer's do. A content-length must match the DATA (a HEAD answer, 204 and 304 carry none). A complete response that arrives while the request body is still going out is the answer, even when the server then resets the stream, and a server that answers before the request ended resets the stream with NO_ERROR. The first frame from the peer must be SETTINGS. `H2Client.await_settings` waits for the server's SETTINGS, and `H2StreamTransport` is a byte `Transport` over one stream. It serves a connection's streams in turn, which is head-of-line blocking per connection: one task per connection, through `accept_handle`, keeps connections independent. `stdlib-net-http-h2-interop` checks the client against `neura-server-host --h2c` and the server against the nghttp2 test client and curl. HPACK encoding returns `Result`. The pair-list APIs include pseudo-fields. The HTTP/3 and MASQUE wire codecs work. The three HTTP/3 connection members, the two QPACK field section functions and the four MASQUE tunnel members carry `@stub` and return `Err(Io(Unsupported))`. `AppHandler` adapts a router to `Std.App` and compiles only where `Std.App` exists.
- **Internal `Huffman` and `Hpack`** (`Std.Net.Http.Internal.Huffman` and `Std.Net.Http.Internal.Hpack`, 0.3.1): the static Huffman code of RFC 7541 Appendix B, which QPACK shares, and HPACK with a stateful decoder and an encoder that never inserts into the peer's table, for the library's own use; programs cannot import them (`E0702`). The decoder bounds its dynamic table by the size the connection advertised and measures the decoded list as `SETTINGS_MAX_HEADER_LIST_SIZE` does. A Huffman string is checked against the limit while it is decoded; padding over 7 bits, padding that is not all ones and an EOS symbol are errors (section 5.2), as are a size update above the advertised size or after the first field (section 4.2), index 0, an index past the tables, and oversized integers and strings. A malformed block fails with the Custom error `COMPRESSION_ERROR`. A list over the limit (`hpack.header_list_size`) or a field that is not UTF-8 (`hpack.invalid_field`) is reported after the whole block is decoded, so the table stays in step. The encoder's first block sets the peer's table to 0. The test `backend-http-hpack-internal` checks the tables against Appendix B, decodes the Appendix C examples, checks each decoding error, and decodes the encoder's output with a reference decoder and with nghttp2.
- `Std.Net.Rpc`: gRPC in Neura. `ProtoWire` reads and writes protobuf fields; codecs (`RpcCodec<T>`: raw, JSON, mapped JSON, protobuf, and FlatBuffers through `FlatBuffersWire`, whose `FlatBuilder` writes and `FlatTable` reads tables, strings and vectors by slot without a schema compiler, as the reference builders lay them out, and whose reader returns Parse errors and never traps on input; unions, inline structs, file identifiers and size prefixes are not provided; and Cap'n Proto through `CapnProtoWire`, whose `CapnpBuilder` writes a one-segment framed message by data offset and pointer index and whose reader follows any number of segments and far pointers, with a traversal limit and a nesting limit of 64, and never traps on input, checked against Cap'n Proto 1.5.0's own test messages; capabilities and RPC, packing, canonicalization, multi-segment building, pointer defaults and lists of lists are not provided) are separate from `Framing`, which handles length-prefixed and varint-delimited messages with a size limit. Compression (0.3.1) works as follows:
  - Messages are compressed per message: `gzip` is RFC 1952, and `deflate` is the zlib format, as gRPC's compression document and RFC 9110 section 8.4.1.2 define it.
  - A decompressed message is bounded by the receive limit, with RESOURCE_EXHAUSTED.
  - Malformed data, a compressed flag without an encoding, and an unknown encoding in a response all fail with INTERNAL. A server answers an unknown request encoding with UNIMPLEMENTED.
  - Requests and responses carry `grpc-accept-encoding`. `Status`, `Metadata`, `Timeout`, `Deadline` (with `DeadlineFilter`) and `GrpcWeb` follow the gRPC protocol documents. `GrpcServer` routes `/package.Service/Method` calls, and `GrpcChannel` is a `Service<RpcRequest, RpcResponse>`; every call kind runs in memory, with whole bodies, and over `H2` (below). The HTTP/3 transport returns `Unsupported`. `Health` implements `grpc.health.v1`; `Reflection` lists services. Since 0.3.1 `HealthServer.HealthRegistry` is a health registry that tasks share: a monitor, so a `GrpcServer.serve` factory may capture it (a `HealthService` it may not, E0602), and `HealthServer.register` installs its `Check` on each connection's server. Its subscribers are channel senders, each sent the current status and then every change with `try_send`, so a full channel misses a change and a closed one is dropped. A program that imports `HealthServer` uses the scheduler and cannot use native bindings (E0604); one that imports only `Grpc` and `Health` can (`net-rpc/programs/grpc-health-with-native-bindings`). Since 0.3.1 `Health.register` installs `Check` and a `Watch` that answers UNIMPLEMENTED with `Health.WatchUnavailable`, and `Reflection.register` serves the bidirectional `ServerReflectionInfo` of v1 and v1alpha: `list_services` lists the services the server serves and those registered, and the file-descriptor and extension requests, like `ReflectionRegistry.file_by_filename` and `file_containing_symbol`, are typed UNIMPLEMENTED errors (`Reflection.NoDescriptors`), as there is no protobuf schema compiler.
  - Since 0.3.1, `Grpc` runs over `H2`'s own HTTP/2. `connect(authority, Protocol.Http2, tls, subtype)` opens TLS with ALPN h2 or h2c with prior knowledge (`connect_with` takes a TLS configuration, `channel_over` an existing `H2Client`, and a form of `connect` and of `connect_with` with one more argument takes the connection's `H2Settings`), and returns a `GrpcChannel` over `H2Transport`; `GrpcChannel.close` closes its connection. Serving is in `Std.Net.Rpc.GrpcServer`, a module of its own because it spawns tasks: its `serve(port, protocol, make_server)` (and with a fourth argument, `ServeSettings`), `serve_on(listener, make_server, settings, connections)`, `serve_tls` and `serve_tls_on` accept connections and serve each in a task of its own, with a server the task builds by calling `make_server`. Servers are therefore never shared between connections: state they share goes through a monitor or `Std.Concurrent` handles, and a factory that captures a `GrpcServer` is rejected with E0602 at the library's spawn. `ServeSettings` holds each connection's `H2Settings` and `max_concurrent`, the most connections served at once (1,024 by default, at least 1, or the constructor traps with `invalid argument: max_concurrent`): at the limit the accept loop waits for a connection's task to end before it accepts again, so the kernel's backlog holds new connections and none is refused. An accept that fails with the listener's unadopted limit is retried after 10 ms, and one that fails with ConnectionReset, ConnectionRefused, Interrupted, TimedOut or Other (such as running out of descriptors) after 100 ms; the pause doubles for each failure in a row, up to one second (`GrpcServer.AcceptBackoff`), and 100 Other errors in a row end serving with the last. Any other failure ends serving with that error: a closed listener, a cancelled wait, a denied capability, invalid input, Unsupported, and any failure when the clock cannot be read to wait. `GrpcServer.serve_connection(transport, settings)` serves one connection over `H2.serve_streams`, one call at a time in stream order (head-of-line blocking per connection). Calls stream live:
    - `GrpcChannel.open_call(path, metadata, timeout)` returns a `ClientCall`: `send` writes each message as it goes and `receive` reads each response as it arrives, so they interleave freely (ping-pong); `close_send`, `finish`, `cancel`, `status`, `headers` and `trailers` complete it. `receive` returns `None` at an OK end and the status as an error otherwise. Over an in-memory transport a `ClientCall` is whole-body: the first `receive` sends the requests.
    - A stream handler gets a live `ServerStream`: `receive` reads the next request message from the wire, `send` writes each response, the header metadata before the first. A unary handler gets its one message; a second is UNIMPLEMENTED. A reset, a malformed or oversized message, or a passed deadline ends the call with its own status, whatever the handler returns.
    - Message size limits and `grpc-encoding` apply per message. A live stream (`open_call` over `H2`, a stream handler's `ServerStream` over `H2`) has no total size limit, since it holds one message at a time and each is capped. A whole body (`GrpcChannel.call`, `unary` and `stream`, and a server's `handle`, `handle_web` and `as_transport`) holds all its messages at once, so they decompress to at most a whole-body limit together, by default the message limit + 5 (the largest body), set by the forms of `GrpcServer` and `GrpcChannel` and of `Call.decode_request` and `decode_response` that take it; past it the call fails with RESOURCE_EXHAUSTED. A unary call over a whole body fails with UNIMPLEMENTED at a second message, before decompressing any.
    - **Deadlines are whole-call.** `timeout` is sent as `grpc-timeout` and is the call's deadline on the monotonic clock, from when the call starts; on the server, a received `grpc-timeout` is the call's deadline from when its headers arrive. Every wait of the call ends when it passes: a read of the peer's frames, a wait for flow-control window, and a write, over TLS or h2c, each bounded by what is left of the deadline; an operation of the call started after it fails at once. The call then ends with DEADLINE_EXCEEDED. On the client its message says where the deadline was noticed: it names the wait that the deadline ended, or, when the deadline passed while the call was computing between two waits, it says "the stream's deadline passed", since the next operation failed at once; on the server it says that the call's deadline passed while the server waited. After a read or a wait for window the stream is reset and the connection stays usable; a write that the deadline ended closes the connection, over TLS or h2c, since part of a frame may have gone out, so the connection's other calls fail too; on the server, `ServerStream.ended_early` turns true and the status is still sent. The writes made after the deadline are bounded as writes are without one: the server's status and the client's RST_STREAM each wait at most the transport's own write timeout, a TLS stream's (30 s by default) or a TCP stream's (`TcpStream.set_write_timeout`, no limit by default, so over h2c they are not bounded unless the program set one). A handler that does not check `ended_early` runs to its end: its sends after the deadline return at once, but the connection's other calls wait for it. What a deadline interrupts is a wait, not computation: encoding or decoding a message, and a handler's own work, run to the end, so a call can end later than its deadline by the computation between two waits. Connecting and the TLS handshake belong to the channel (`connect`, `connect_with`, with their own timeouts), not to a call. Under `--virtual-time` the clock does not move while a call waits on the network, so each wait may last the whole timeout and the deadline acts per wait; without the clock (`--deny-clock`) a call's timeout bounds each read. A call without `grpc-timeout` keeps the connection's `idle_timeout` (5 minutes by default), so a call silent for longer fails. A server's CANCEL is DEADLINE_EXCEEDED when the call's deadline has passed on the clock, read when the call starts and again at the CANCEL, since a server cancels a call whose `grpc-timeout` passed; well before it, or under `--deny-clock`, it is CANCELLED, as gRPC's HTTP/2 mapping has it. A call made in a task whose scope is cancelled, by `cancel` or by its deadline, ends with CANCELLED, or with DEADLINE_EXCEEDED when the call's own timeout has passed on the clock ([Concurrency 7](Concurrency#7-cancellation-deadlines-and-resources)). That matches gRPC, since the call was not given that deadline: a caller who wants DEADLINE_EXCEEDED gives the call its own timeout, which is also sent as `grpc-timeout`. A scope's deadline does not become the deadline of the calls inside it: it cancels only the tasks spawned below it, and a call's connection cannot leave its task. A handler's own computation is never interrupted. `Grpc` and `H2` have no scheduler operation, so a program that only makes calls may use `Std.DynamicForeign` or `import c(...)` (`net-rpc/programs/grpc-call-with-native-bindings`). One that imports `GrpcServer` cannot: the compiler rejects it with E0604 at the library's spawn ([Concurrency 3](Concurrency#3-rules-in-brief)).
    - `Protocol.Http3` returns a typed `Unsupported`. `stdlib-net-rpc` runs server, client and bidirectional streaming, statuses, metadata, cancels, both deadlines, a server's CANCEL, per-message encoding both ways and streams past the body limits over loopback, and `stdlib-net-http-h2-interop` gRPC over TLS. Fourteen of grpc-go 1.84's interop cases pass in both directions: empty_unary, large_unary, client_streaming, server_streaming, ping_pong, empty_stream, custom_metadata, status_code_and_message, special_status_message, unimplemented_method, unimplemented_service, cancel_after_begin, cancel_after_first_response and timeout_on_sleeping_server. They run in the CTest entry `stdlib-net-rpc-grpc-go-interop` (`tests/interop/grpc-go`), which builds the Go peers from the module cache only and is skipped without Go, so on CI, which has no Go, it is always skipped; it also runs health `Check`, `Watch` and reflection's `list_services` from grpc-go's client. Limits of this release: deadlines follow the real clock and do not bound an h2c write to a peer that stopped reading; health `Watch` answers UNIMPLEMENTED (`Health.WatchUnavailable`; planned for 0.3.2), so a client polls `Check` instead; reflection's file-descriptor and extension requests are UNIMPLEMENTED, and serving descriptor bytes that a caller registers is not in 0.3.1; a connection's calls run one at a time in stream order, so a slow or long call delays the calls behind it on that connection (`grpc-stream-tests` `test_calls_on_one_connection_run_in_turn` pins this); open one connection per concurrent call. `grpc-services-tests` runs health `Check`, `Watch` and reflection over loopback.
- `Std.Net.Realtime.Ws` implements RFC 6455: `Frame` and `FrameDecoder` (client masking, minimal lengths, control-frame rules, a size limit), `Message` reassembly with UTF-8 checks, `CloseStatus`, the opening `Handshake`, and `WebSocket`, a `FramedTransport<Message>` over any byte `Transport` that answers pings, completes the closing handshake and fails with the matching close status; `Heartbeat` supervises pings with an injected clock. `PermessageDeflate` negotiates RFC 7692 parameters and compresses messages (0.3.1), and `WebSocket` uses it when `WebSocketOptions.permessage_deflate` is set. Details:
  - A compressed message's size limit applies to its decompressed bytes, with the same status 1009 failure as an uncompressed message.
  - Each direction keeps its window between messages unless its `*_no_context_takeover` parameter was agreed.
  - Decompression always uses a 15-bit window, since the window bits only limit the peer's compressor (RFC 7692 sections 7.1.2 and 7.2.2).
  - A message that ends with a final block is accepted.

  `ExtendedConnect` builds RFC 8441 and RFC 9220 requests; since 0.3.1 `connect_http2` and `connect_http2_on` open a WebSocket on an HTTP/2 stream of `H2` (after the server's SETTINGS allowed extended CONNECT, offering no extension; `connect_http2` owns its connection, closing it on any failure and when the WebSocket closes, and takes a bracketed IPv6 authority), and opening an HTTP/3 stream is still a stub. `Std.Net.Realtime.WebTransport` implements the wire rules of draft-ietf-webtrans-http3-14; its session I/O is a stub. `Std.Net.Realtime.Sse` parses `text/event-stream` incrementally per the WHATWG rules, writes events, and reconnects with `Last-Event-ID` over an injected fetch function.
- `Std.Net.Resilience`: filters and policies over injected clocks and random sources. `CircuitBreaker` (sliding-window failure rate, Closed, Open and HalfOpen) and `CircuitBreakerFilter`; adaptive concurrency limits (`VegasLimit`, `GradientLimit`) with `ConcurrencyLimitFilter`; `TokenBucketLimiter` and `GcraLimiter` behind `RateLimiter` and a keyed `RateLimitFilter`, the GCRA limiter over a `RateStore` hook with an in-memory store; `RetryFilter` with `Backoff` and `RetryBudget`; `HedgingFilter`, which sends a backup request when the primary passes a latency percentile and needs a `SpawnableService`; and the `LoadBalancer` implementations `RoundRobin`, `PeakEwma` and `PowerOfTwoChoices`.
- `Std.Net.Mesh`: `TraceParent`, `TraceState` and `Baggage` parse and write the W3C headers, `TraceContext` extracts and injects them on any request type, and `TracePropagationFilter` continues or starts a trace around a service. `ProxyProtocol` parses and writes PROXY protocol v1 and v2 headers with their TLVs, `ProxyProtocolListener` wraps any `Listener` to consume the header, and `ProxyProtocolConnector` writes one. `ShadowFilter` mirrors a share of requests to a bounded channel without waiting, and `ConcurrentShadowFilter` runs the copy beside the primary call. `Ebpf` describes and validates socket programs and maps, and on Linux loads, attaches and closes them and fills socket maps through `neura.net.ebpf.*`, with the `ebpf` capability group (`--allow-ebpf`, also requiring network access; `Unsupported` off Linux, `PermissionDenied` without `CAP_BPF`, and a verifier rejection is `InvalidInput` with the verifier log).

In 0.3.1, the available QUIC provider serves DNS over QUIC. TCP, UDP and Unix-domain sockets, the system resolver, DNS over TCP and UDP, and WebSockets over any byte transport run over the host. TLS streams do in TLS builds. For HTTP the library provides HTTP/1.1 parsing, serialization and in-memory routing, and a server serves a router through `Std.App` (`AppHandler`). The shared native Fetch binding serves client exchanges in HTTP/1.1 and negotiates HTTP/2 in builds with HTTP/2 support. The HTTP/3 and MASQUE wire codecs run without the host.

### 12.1 `Std.Time`

The value types are `#Immutable` classes with `compare_to`, `equals`, `hash_code`, and `to_string`. Their arithmetic is checked integer arithmetic and their text is digits and punctuation joined by concatenation. Each `parse` needs T1.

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

- `LocalDate` stores `year` (-999,999 through 999,999), `month` (1 through 12), and `day`, read-only fields. The module function `of(year, month, day)` traps for an invalid date. `try_of(year, month, day) → LocalDate` returns `nil` for invalid components. Conversion to and from a day count since 1970-01-01 (`to_epoch_day`, `of_epoch_day`) uses the 400-year cycle of 146,097 days. Shift the year so that it starts in March, split it into the cycle and the year within the cycle, and compute the day of the cycle using floor division so that negative years work. Members include `plus_days`, `plus_months`, `plus_years`, `days_until(other) → int64`, `day_of_week() → DayOfWeek`, `day_of_year()`, `is_leap_year()`, and `length_of_month()`. Month and year changes clamp the day to the end of the target month. `DayOfWeek` runs from `Monday` through `Sunday`, with epoch day 0 on Thursday. Text uses `YYYY-MM-DD`. Years outside 0000 through 9999 have a sign and at least four digits.
- `LocalTime`: `hour()`, `minute()`, `second()`, `nano()`, computed from the nanoseconds of the day that it stores (`to_nano_of_day()`). `plus(Duration)` wraps around midnight. Text form `HH:MM:SS` with the same fraction rule as `Instant`.
- `LocalDateTime`: a `LocalDate` and a `LocalTime`, the read-only fields `date` and `time`. `plus(Duration)` carries into the date. `at_offset(offset) → Instant`. Text form: the date, `T`, the time.
- `ZoneOffset`: total seconds from -64,800 through 64,800, the read-only field `total_seconds`. The constant `Utc`, `of_hours_minutes`, text form `Z` or `±HH:MM`.

A read-only field is an exported `last` field (an `is_running` with a get-only [accessor](Types#accessors)): code outside the class reads it as `date.year` and cannot assign it. The value classes are `#Final`, and `#NoDiscard`, so a call whose result is dropped, such as `instant.plus(span);`, warns ([Tags](Tags)).

There is no time zone database, no named zones, and no daylight-saving rules. Conversions between instants and local times take an explicit `ZoneOffset`. The ISO forms above are the only text forms.

### 12.2 `Std.Random`

**`Random`** implements the xoshiro256** generator using shifts, rotations, exclusive ors, and multiplication by 5 and 9. Use the `uint64` recipes in [section 7.2](Stdlib-Design#72-arithmetic-without-wrapping-intrinsics). `next_gaussian` depends on the library's `Math` module, and `from_entropy` requires a registered entropy provider.

- **State.** Four `uint64` words `s0` through `s3`.
- **Step.** The output is `rotate_left(s1 × 5, 7) × 9`, wrapping. Then, with `t` = `s1` shifted left by 17: `s2 ^= s0`; `s3 ^= s1`; `s1 ^= s2`; `s0 ^= s3`; `s2 ^= t`; `s3 = rotate_left(s3, 45)`.
- **Seeding.** The module function `seeded(seed: uint64)` fills the four words with successive outputs of SplitMix64 started at the seed: add 0x9E3779B97F4A7C15 to the state; take `z` as the new state; `z = (z ^ (z >> 30)) × 0xBF58476D1CE4E5B9`; `z = (z ^ (z >> 27)) × 0x94D049BB133111EB`; output `z ^ (z >> 31)`; all wrapping. The source writes these constants in decimal (A5). `from_entropy() → Result<Random>` requests 8 bytes from `neura.entropy.fill`, reads them as a little-endian `uint64`, and seeds with that.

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
| `shuffle<T>(items: T[list])` | Fisher–Yates: for `i` from the last index down to 1, swap `i` with `next_int_below(i + 1)`. Generic, with no callback. |
| `choose<T>(items: T[list]) → T` | Traps with `no such element` for an empty list. |

The same seed gives the same sequence of results from every member, on every runtime, in every library version with the same major number. `Random` is not suitable for secrets; use `Std.Crypto.Random` ([section 21.3](Stdlib-Design#213-stdcryptorandom)).

**`Uuid`** is an `#Immutable` value of 16 bytes. The module function `random(random: Random)` makes a version 4 identifier from `fill_bytes`, then sets the version and variant bits. `to_string` writes the 36-character hyphenated form in lowercase. `parse(text) → Result<Uuid>` accepts either case and needs T1. It has `compare_to`, `equals`, and `hash_code` over its bytes.

### 13.1 `Std.Encoding`

Everything here needs T1 except the `Json` value type itself.

- **`Utf8`:** `encode(s)` (a built-in `uint8` list); `decode(bytes) → Result<string>`; `decode_lossy(bytes) → string`; `validate(bytes) → int` (the offset of the first invalid byte, or -1). `validate` works on bytes alone. The kernel `neura.encoding.utf8_validate` computes it (P2a).
- **`Hex`:** `encode(bytes) → string` (lowercase); `decode(text) → Result<uint8[list]>` (either case; an odd length or a non-hex character fails with an `Encoding` error). The kernels `neura.encoding.hex_encode` and `hex_decode` compute it (P2a).
- **`Base64`:** the standard and URL-safe alphabets of RFC 4648. `encode`, `encode_url`, and their `_unpadded` forms; `decode` and `decode_url`. Decoding is strict: padded forms require correct padding, unpadded forms reject padding, whitespace is rejected, and unused trailing bits must be zero. The kernels `neura.encoding.base64_encode` and `base64_decode` compute every form (P2a).
- **`Csv`** (RFC 4180): `parse(text)` returns a `Result` of a built-in list of built-in lists of strings, and `write(rows) → string`. Fields are separated by commas and records by LF or CRLF. A quoted field may contain commas, line breaks, and doubled quotes. A quote inside an unquoted field, or text after a closing quote, fails with a `Parse` error. A final line break does not add an empty record. The writer quotes a field only when it contains a comma, a quote, a CR, or an LF, and ends each record with LF.
- **Internal `Deflate`** (`Std.Encoding.Internal.Deflate`, 0.3.1): DEFLATE (RFC 1951), raw and in the zlib (RFC 1950) and gzip (RFC 1952) formats, for the library's own use; programs cannot import it (`E0702`). `Std.Net.Realtime.Ws.PermessageDeflate`, `Std.Net.Rpc.Framing` and `Std.Crypto.Token.Jwe` (`zip`) use it. Every decompressor takes the largest output it may produce and fails with the Custom error `encoding.deflate.output_limit` as soon as more would be needed; malformed data fails with an `Encoding` error at the input offset being read. Decoding applies the checks of zlib's reference decoder `puff.c`. A zlib stream with a preset dictionary is refused, and its header's window size is enforced. Only one gzip member is read, and data after it is refused. `Inflater` and `Deflater` take a window of 8 to 15 bits and keep it between calls for context takeover. The compressor uses hash chains and picks stored, fixed or dynamic Huffman per block. Its output depends only on its input: the zlib header is `78 9C`, and the gzip header has MTIME 0 and OS 255. The test `backend-encoding-deflate-internal` checks it against Python's `zlib` in both directions.

**`Json`** (RFC 8259).

**`JsonValue` is a recursive payload enum.** It is read with `match` and walked with mutually recursive functions.

| Variant | Payload |
| --- | --- |
| `Null` | None |
| `Boolean` | `bool` |
| `Number` | `string`: the number's JSON text |
| `Text` | `string` |
| `Array` | A built-in list of `JsonValue` |
| `Object` | A built-in list of `(string, JsonValue)`, in member order |

- **Objects are member lists.** They keep insertion order in the serialized representation. Lookup is a linear scan. `Json.index(members)` builds a `StringMap<JsonValue>` when callers need repeated lookups.
- **Numbers keep their text**, so no precision is lost in a round trip. The payload must be valid JSON number text; the writer checks it and traps with `invalid argument: number text` otherwise.
- **Aliasing.** The payloads of `Array` and `Object` are built-in lists: they are mutable, and the same list can be reached from more than one value. A `JsonValue` is therefore not a frozen tree. Changing a list changes every value that holds it, and a list can be made to contain a value that holds the same list. `write`, `equals`, and `hash` do not detect such a cycle and end with the frame-limit fault. The parser always produces a tree with no sharing.

The module `Json`:

| Function | Behavior | Needs |
| --- | --- | --- |
| `number_of_int64(v: int64) → JsonValue` | A `Number` with the integer's text. | None |
| `number_of_float64(v: float64) → JsonValue` | A `Number` with the float's text. NaN and infinities trap. | N1 |
| `member(members, name: string) → Optional<JsonValue>` | The first member with that name. | T1 |
| `number_to_int64(text: string) → Optional<int64>` | `Some` when the text has no fraction or exponent and fits. | T1 |
| `number_to_float64(text: string) → float64` | The nearest value. | T1, N1 |
| `number_to_big_decimal(text: string) → BigDecimal` | Exact. | T1 |
| `parse(text: string) → Result<JsonValue>` | Below. | T1 |
| `write(value) → string`, `write_pretty(value, indent: int) → string` | Below. | T1 |
| `equals(a, b) → bool`, `hash(value) → uint32` | Structural. Numbers are equal when their exact decimal values are. Objects are equal when they have the same number of members and each member of one has an equal value under the same name in the other, regardless of order. | T1 |

- **Parsing** is strict recursive descent: no comments, no trailing commas, no leading zeros, only the four JSON whitespace characters. String escapes include `\uXXXX`, with surrogate pairs combined; an unpaired surrogate fails. Nesting deeper than 512 fails. For a repeated member name, the last value wins and the name keeps its first position. Anything but whitespace after the value fails. Errors are `Parse` errors with the byte offset.
- **Writing.** `write` produces no whitespace. `write_pretty` puts each element and member on its own line, indented by `indent` spaces per level, with `: ` after names; empty arrays and objects are `[]` and `{}`. Strings escape `"`, `\`, and characters below 0x20 (using `\b`, `\f`, `\n`, `\r`, `\t`, and otherwise `\u00XX` with lowercase hex). Nothing else is escaped. Every member of an object is written, including repeated names.

### 18.1 Language and layout

- **Receivers.** A method cannot name its own receiver, so a member that returns "the same object" needs a stored self reference. `StringBuilder` keeps one, set by its factory `create()`. Classes whose invariants need a factory (`StringBuilder`, `Random`, `File`, `TcpStream`, `TcpListener`) take a module-private token or an internal handle in their constructors.
- **Constructor visibility.** An unexported `init` is private to its class, not to its module, so a module function cannot call it. `Regex` exports its constructor for that reason; an object built directly with it traps on use.
- **Module file names.** `Std.Core.UInt8` and `Std.Core.BFloat16` live in `u-int8.nra` and `b-float16.nra`, following the PascalCase to kebab-case mapping of [Project structure](ProjectStructure).
- **Optional and Result** import each other (`to_result` and `to_optional`); both contain only declarations. Files that import each other initialize as one cycle after the files the cycle imports ([Modules](Modules#initialization)).
- **Extra members.** `Error` and `Result` have `equals`, `hash`, and `to_string`, and `SimpleDetail` compares its code and message, so errors compare structurally. `Comparable<T>` is `Std.Core.Comparable`. The collection interfaces declare `add(T) → bool` for every mutable collection (lists return true), and a sorted map's `first`, `last`, `range`, and `descending` give entries while `floor`, `ceiling`, `lower`, and `higher` give keys, with `_entry` forms for entries.

### 18.5 Time, randomness, and logging

- **Duration text.** `parse` accepts an optional sign, `P`, an optional day count, and `T` with hours, minutes, and seconds (seconds with up to nine fraction digits); days are read but never written.
- **Instant** normalizes the nanoseconds of `of_epoch_seconds` by floor division and writes every `int64` second count; `parse` accepts years -999,999 through 999,999.
- **ZoneOffset** holds whole minutes; hours and minutes share a sign, and `compare_to` orders by total seconds.
- **Clocks.** `Clock.sleep` returns at once for a zero or negative duration. `FixedClock.of(instant)` makes a fixed clock whose monotonic reading is the total of its advances and sleeps; `advance` traps for a negative duration. `Stopwatch.create(clock)`; `start` and `stop` return `Result<Unit>` and trap when repeated.
- **Calendar arithmetic** splits off 400-year cycles with one 64-bit division and works within a cycle in 32-bit arithmetic, which keeps images that format dates several megabytes smaller.
- **Random.** `seeded` and `from_entropy` are the only constructors; `from_entropy` fails with `InvalidData` when the host returns other than 8 bytes. **Uuid** stores two big-endian `uint64` halves and has `to_bytes`.
- **Trap details.** `invalid date`, `date out of range`, `invalid time`, `invalid zone offset`, `day of week`, `negative duration`, `bound must be positive`, `low must be below high`, and `negative count` after `invalid argument: `; `stopwatch is running` and `stopwatch is stopped` after `invalid state: `.
- **Logger.** `is_enabled(Off)` is false.
