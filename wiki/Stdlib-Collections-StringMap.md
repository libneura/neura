# `Std.Collections.StringMap`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Collections.StringMap`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Collections.StringMap`](#exported-declarations)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **StringMap** · [`export let StringMap = class<V> implements MutableMap<string, V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L23)
  A mutable hash table that visits entries in insertion order. Tagged `.NotThreadSafe`.
- **StringMap.StringMap** · [`export let init = func(seal: Seal, hash_table: hash_core.HashCore)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L34)
  Initializes a map over the empty table supplied by the module factory.
- **StringMap.StringMap** · [`export let size = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L39)
  Returns the number of entries.
- **StringMap.StringMap** · [`export let is_empty = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L42)
  Returns true when there are no entries.
- **StringMap.StringMap** · [`export let clear = func`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L45)
  Removes all entries, resets the table to its original size, and invalidates iterators.
- **StringMap.StringMap** · [`export let contains_key = func(key: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L52)
  Reports whether an entry exists for `key`.
- **StringMap.StringMap** · [`export let get = func(key: string) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L56)
  Returns the associated value as `Some`, or `None` when the key is absent. Tagged `.NoDiscard`.
- **StringMap.StringMap** · [`export let get_or = func(key: string, fallback: V) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L65)
  Returns the associated value, or `fallback` when the key is absent.
- **StringMap.StringMap** · [`export let require = func(key: string) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L71)
  Returns the associated value. Traps with `no such element` when the key is absent.
- **StringMap.StringMap** · [`export let set = func(key: string, value: V)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L80)
  Stores the value for `key`. Replacing an existing value preserves the key and iterator validity.
- **StringMap.StringMap** · [`export let put = func(key: string, value: V) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L91)
  Stores the value for `key` and returns its previous value as `Some`, or `None` for a new key.
- **StringMap.StringMap** · [`export let delete = func(key: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L104)
  Removes the entry for `key`. Returns true if an entry was present.
- **StringMap.StringMap** · [`export let remove = func(key: string) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L114)
  Removes the entry for `key` and returns its value as `Some`, or `None` when absent.
- **StringMap.StringMap** · [`export let keys = func -> List<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L125)
  Copies the keys to a new built-in list in insertion order.
- **StringMap.StringMap** · [`export let values = func -> List<V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L140)
  Copies the values to a new built-in list in insertion order.
- **StringMap.StringMap** · [`export let entries = func -> List<(string, V)>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L155)
  Copies the `[key, value]` tuples to a new built-in list in insertion order.
- **StringMap.StringMap** · [`export let iterator = func -> Iterator<(string, V)>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L171)
  Returns a fail-fast iterator over `[key, value]` tuples in insertion order.
- **StringMap.StringMap** · [`export let put_all = func(other: StringMap<V>)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L175)
  Sets each entry of `other` in its iteration order.
- **StringMap.StringMap** · [`export let for_each = func(action: func(string, V) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L188)
  Calls `action` with the key and value of each entry in insertion order. The action leaves the map structure unchanged.
- **StringMap.StringMap** · [`export let remove_if = func(drop: func(string, V) -> bool) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L205)
  Calls `drop` once per entry in insertion order, then removes the matches and compacts at most once. The predicate leaves the map structure unchanged. The number of removed entries.
- **StringMap.StringMap** · [`export let get_or_put = func(key: string, make: func() -> V) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L237)
  Returns the associated value, or calls `make` once, stores its result, and returns it when absent. The factory leaves the map structure unchanged.
- **StringMap.StringMap** · [`export let merge = func(key: string, value: V, combine: func(V, V) -> V) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L254)
  Stores and returns `value` when the key is absent. Otherwise stores and returns `combine(old, value)`. The combiner leaves the map structure unchanged.
- **StringMap.StringMap** · [`export let compute = func(key: string, f: func(string, V?) -> V?) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L273)
  Calls `f` with the key and its optional current value. Stores a `Some` result or removes the entry for `None`. The callback leaves the map structure unchanged. The result of the callback.
- **StringMap.StringMap** · [`export let contains_value = func(value: V) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L303)
  Tests whether `value.equals(held_value)` is true for any entry.
- **StringMap.StringMap** · [`export let trim = func`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L317)
  Compacts to the smallest table that holds the live entries and invalidates iterators.
- **StringMap.StringMap** · [`export let validate = func`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L323)
  Traps with "invalid state: ..." on a broken table invariant or when a live key's hash differs from its cached hash.
- **StringMap.StringMap** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L340)
  Another StringMap with the same size in which, for each of its entries, this map holds an equal value for the key.
- **StringMap.StringMap** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L363)
  The wrapping sum over entries of the key hash exclusive-or the value hash.
- **StringMap.StringMap** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L380)
  Formats entries as `{k: v, k2: v2}` in iteration order. The map prints "(this collection)" where its own text reaches it again.
- **StringMap** · [`export let create = func<V> -> StringMap<V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L539)
  Creates an empty map with the default table size.
- **StringMap** · [`export let with_capacity = func<V>(capacity: int) -> StringMap<V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/string-map.nra#L543)
  Creates an empty map sized for `capacity` entries. Traps with `invalid argument: capacity` outside 0 through 2^29.
<!-- END SOURCE API -->

## Detailed contracts

The following sections are taken from the [standard library specification](Stdlib-Design) and the module's source comments. The source and the [language status](Status) identify shipped behavior.

### 9.1 Contracts

This section fixes the member sets that the concrete classes and the interfaces in [section 9.10](Stdlib-Design#910-interfaces-and-read-only-views) share.

The **Needs** column names the compiler facilities of [section 3](Stdlib-Design#3-language-facilities) that a member uses.

**List contract** (`ArrayList`, `LinkedList`)

| Member | Behavior | Needs |
| --- | --- | --- |
| `size() → int`, `is_empty() → bool` | | |
| `get(index) → T`, `set(index, value)` | `set` is not structural. | |
| `first() → T`, `last() → T` | Trap with `no such element` when empty. | |
| `add(value)`, `add_at(index, value)`, `add_all(items: List<T>)` | `add` appends. `add_at` accepts an index equal to the size. | |
| `remove_at(index) → T`, `remove_first() → T`, `remove_last() → T` | The last two trap when empty. | |
| `swap(i, j)`, `reverse()`, `fill(value)`, `truncate(size)`, `clear()` | `truncate` traps for a size above the current size. | |
| `slice(start, end)` | A new collection of the same class. It copies; there are no sublist views. | |
| `to_list()` | A new built-in list in order. | |
| `iterator()` | [Section 5.4](Stdlib-Design#54-iteration). | |
| `first_or_none()`, `last_or_none()` `→ Optional<T>` | | G2 |
| `for_each(action: (T) → void)` | In order. | G1 |
| `remove_if(drop: (T) → bool) → int`, `retain_if(keep: (T) → bool) → int` | The callback runs exactly once per element, in order. Returns how many were removed. | G1 |
| `index_where(test: (T) → bool) → int` | The first matching index, or -1. | G1 |
| `sort(c: (T, T) → Ordering)`, `binary_search(value, c) → int` | [Section 9.11](Stdlib-Design#911-sorting-and-searching). | G1 |
| `sequence() → Sequence<T>` | | G1 |
| `contains(value) → bool`, `index_of(value) → int`, `last_index_of(value) → int`, `remove(value) → bool` | By `equals`. | G3 |
| `equals(other)`, `hash_code()`, `to_string()` | [Section 9.2](Stdlib-Design#92-equality-of-collections). | G3 |

**Queue and deque contracts** (`ArrayDeque`, `LinkedList`; the queue part also `PriorityQueue`)

| Member | Behavior | Needs |
| --- | --- | --- |
| `size()`, `is_empty()`, `clear()`, `to_list()`, `iterator()` | | |
| `enqueue(value)`, `dequeue() → T` | `dequeue` traps when empty. For a deque, `enqueue` is `add_last` and `dequeue` is `remove_first`. | |
| `add_first(value)`, `add_last(value)`, `remove_first() → T`, `remove_last() → T`, `first() → T`, `last() → T` | Deques only. | |
| `peek() → Optional<T>`, `try_dequeue() → Optional<T>` | | G2 |

**Map contract** (`Map`, `TreeMap`, `IntMap`, `StringMap`, `OrdinalMap`)

| Member | Behavior | Needs |
| --- | --- | --- |
| `size()`, `is_empty()`, `clear()` | | |
| `contains_key(key) → bool` | | |
| `get_or(key, fallback: V) → V` | | |
| `require(key) → V` | Traps with `no such element` when the key is absent. | |
| `set(key, value)` | Associates the value, replacing any previous one. | |
| `delete(key) → bool` | Removes the key; returns whether it was present. | |
| `keys()`, `values()`, `entries()` | New built-in lists of `K`, of `V`, and of `(K, V)`, in iteration order. They are copies. | |
| `iterator()` | Yields `(K, V)`. | |
| `put_all(other)` | From a map of the same class, in its iteration order. | |
| `get(key) → Optional<V>`, `put(key, value) → Optional<V>`, `remove(key) → Optional<V>` | `put` and `remove` return the previous value. | G2 |
| `for_each(action: (K, V) → void)`, `remove_if(drop: (K, V) → bool) → int` | | G1 |
| `get_or_put(key, make: () → V) → V` | Returns the existing value, or stores and returns the new one. | G1 |
| `merge(key, value, combine: (V, V) → V) → V` | Stores `value` when absent, otherwise the combination of old and new. | G1 |
| `compute(key, f: (K, Optional<V>) → Optional<V>) → Optional<V>` | Stores a `Some` result and removes the key for `None`. | G1, G2 |
| `contains_value(value) → bool`, `equals`, `hash_code`, `to_string` | | G3 |

`set` and `delete` avoid constructing an `Optional` when the caller does not need the previous value.

**Set contract** (`Set`, `TreeSet`, `BitSet`): `size`, `is_empty`, `clear`, `contains(value)`, `add(value) → bool` (false for a duplicate), `remove(value) → bool`, `to_list`, `iterator`, `add_all(items: List<T>)`, and `is_subset_of`, `is_disjoint_from`, `union`, `intersection`, `difference` with a set of the same class (each of the last three returns a new set of that class: this set's elements first, then for `union` the other's new elements). With G1: `for_each`, `remove_if`, `retain_if`. With G3: `equals`, `hash_code`, `to_string`.

**Sorted contract** (`TreeSet`, `TreeMap`): `first`, `last` (trap when empty), `range(from, to)` (a built-in list of the elements or entries from `from` inclusive to `to` exclusive, ascending), `descending()` (a built-in list in descending order), and `remove_first`, `remove_last`. With G2: `floor`, `ceiling`, `lower`, `higher`, and for maps the `_entry` forms, each returning `Optional`.

### 9.6 Hash collections

Hash collections iterate in **insertion order**, so output never depends on hash values, and the load factor is fixed at one half.

The index and entry tables are built-in lists grown by `append`. The shared probing core uses indices and hash values. Constructors can use specialized default value members or accept caller-supplied key operations.

#### Layout comparison

| Layout | Storage operations per successful lookup | Objects per entry | Removed entry released | Verdict |
| --- | --- | --- | --- | --- |
| Parallel lists: an integer index plus dense lists of hashes, keys, and values | Index read, hash read, key read, value read | None | At the next compaction, which is bounded (below) | **Chosen.** Probing touches only integers, insertion order is free, and nothing is allocated per entry. |
| One list of entry objects, with a shared empty object in removed slots | Index read, entry read, then a field read for each of hash, key, and value | One | Immediately | One more operation on every probe that reaches an entry, and an allocation per insertion. |
| Chained bucket nodes | A bucket read, then per node a field read for hash, key, and next | One | Immediately | Needs a second structure to keep insertion order. |

#### `HashCore`

`Std.Collections.Internal.HashCore` is a **non-generic** class. It knows hashes and entry numbers. It never sees a key. The owning collection keeps the keys and values in its own dense lists, indexed by entry number, and does the key comparison itself. One core therefore serves every hash collection, including `IntMap` and `StringMap`.

| Field | Type | Meaning |
| --- | --- | --- |
| `index` | `int` list of length `T` | Open-addressed table. Each slot holds an entry number, -1 (`Empty`), or -2 (`Tombstone`). Bit 30 of an occupied slot is its *passed* mark; entry numbers are below 2^29. `T` is a power of two, at least 8. |
| `hashes` | `uint32` list | Each entry's hash, in insertion order. Its length is `used`. |
| `live` | `bool` list | False for a removed entry. Same length. |
| `count` | `int` | Live entries. |
| `modifications` | `uint64` | The modification count ([section 5.4](Stdlib-Design#54-iteration)). |

`E`, the entry capacity, is `T / 2`. At most half of the index is ever non-empty, because each entry occupies one slot. One half is chosen to keep searches short: with well-distributed hashes at half load an unsuccessful search inspects at most a little over 2 slots on average, fewer where the passed mark ends it, and a successful one about 1.5, and every inspected entry costs a comparison circuit. The index holds only integers, so a sparse table is cheap.

The core's operations, as the owner uses them:

- **Slots of a key.** With `h` the key's 32-bit hash, the first slot is `h` masked with `T - 1`, the home slot. Consecutive integers therefore never share it. The other slots come from a mixed hash: `a` = (`h` xor (`h` >> 16)) × 2,246,822,507, `b` = (`a` xor (`a` >> 13)) × 3,266,489,909 and `m` = `b` xor (`b` >> 16), each product cut to its low 32 bits. The second slot is `m` masked with `T - 1`, and each further one lies ((`m` >> 17) bitwise or 1) slots after the one before, wrapping. This step is odd and `T` a power of two, so the walk visits every slot. Keys whose home slots coincide part at the second slot. The mixing is fixed, so it does not protect against keys chosen to collide ([adversarial keys](Collections#map-and-set)), and different keys with the same hash share all their slots.
- **Passed mark.** A slot is marked when an insertion's walk goes past the entry in it. Every slot on an entry's walk before the entry's own slot is therefore a `Tombstone` or marked. A mark stays when the entry that caused it is removed, and goes at the next rebuild of the index.
- **Lookup.** The owner computes the key's hash and visits the key's slots in this order; it computes the mixed hash only when the home slot does not end the search. `Empty` ends the search: absent. `Tombstone` continues. An entry number whose cached hash equals the probe's hash is a candidate: the owner compares its stored key with the probe key, and stops on a match. The probe key is the first argument to the equality. After each equality call the owner reads the slot again, since the function may have changed the collection: a matched entry that it removed is a bounds failure where the entry is used, and the search goes on past a slot that was marked or became a `Tombstone` meanwhile. When the function made the collection replace its index, by growth, compaction, `trim()` or `clear()`, using the result or going on is a bounds failure, because the core fills an index that it replaces with 2^31 - 1 (`Discarded`), the number of no entry. An unmarked entry that does not match ends the search: absent. The loop terminates because at least half the slots are `Empty`.
- **Claim.** For a new key the owner remembers the first `Tombstone` it passed, or else the slot that ended the search. When that slot holds an entry, the core follows the walk to the first slot without one and marks the slots it passes. It appends the hash and `true` to its lists, writes the new entry number into the slot, marked if the slot was a tombstone, and advances `count` and the modification count. The owner appends the key and value to its lists in the same step, so entry numbers agree.
- **Release.** The core visits the slots of the entry's cached hash up to the one that holds the entry number. The slot becomes `Tombstone` if it is marked and `Empty` otherwise, the entry's `live` flag becomes false, `count` decreases, and the modification count advances. If the released entry is the last one, it and any dead entries before it are removed from the ends of all the dense lists at once, so stack-like use retains nothing.
- **Compaction.** The core returns the old entry numbers of the live entries in order. The owner builds new key and value lists in that order; the core rebuilds `hashes`, `live`, and `index` by probing from each cached hash for the first `Empty` slot, marking the slots passed. No hash or equality function is called. It runs in a helper function that returns the new lists ([section 5.5](Stdlib-Design#55-resources)).

When compaction happens:

1. A new key arrives and `used` equals `E`, or the live entries plus the tombstones in the index fill `E` (trailing releases leave tombstones behind). If `count` is greater than `E / 2`, `T` doubles first. A `T` above 2^30 traps with `invalid argument: capacity`.
2. A release leaves more dead entries than live ones and at least 8 dead entries. `T` is unchanged.

**Retention bound.** A removed key and value stay in the owner's dense lists, and so stay reachable, until the next compaction. Rule 2 bounds this: a hash collection never holds more dead entries than `max(count, 7)`. Compaction costs time proportional to `count` and happens after more than `count` releases, so removal stays amortized constant time. Nothing observable depends on the retained references, since reclamation runs no code; only heap use does.

`clear` replaces every list with a new one of the initial size. The table never shrinks on its own; `trim()` compacts at the smallest `T` whose `E` holds `count`.

**Costs.** Lookup, insertion, and removal are expected constant time with well-distributed hashes and linear in `used` in the worst case. There is no conversion of long probe sequences into trees. Code that hashes adversarial keys uses `TreeMap`.

#### The collections

| Class | Keys | Key operations | Needs |
| --- | --- | --- | --- |
| `IntMap<V>` | `int` | `Int32.hash` and `==`, called directly | Nothing |
| `StringMap<V>` | `string` | `Strings.hash` and `Strings.equals` | T1 |
| `Map<K, V>`, `Set<T>` created with `with_keys<K, V>(hash: (K) → uint32, same: (K, K) → bool)` | Any | The two function values, stored in the collection | G1 |
| `Map<K, V>`, `Set<T>` created with `create<K, V>()` | Any | `hash_code` and `equals` | G3 |

- `IntMap` and `StringMap` are permanent, not stopgaps. They follow the map contract with their key type fixed, call their key operations directly without a function value, and are the right choice for those key types after `Map` exists.
- `Map` stores its two key operations as fields either way. `create` fills them with the universal members, so the rest of the class is written once.
- `Set` owns a `HashCore` and a keys list. `Map` owns a `HashCore`, a keys list, and a values list.
- `with_capacity` variants of each constructor choose the smallest power-of-two `T` that is at least `max(8, 2n)`; a negative `n` or one above 2^29 traps.
- Setting a value for an existing key overwrites the value only: the entry keeps its position and the modification count does not change. A key removed and added again goes to the end of the order.
- Iteration visits entry numbers in order and skips dead entries.
- A callback passed to `get_or_put`, `merge`, or `compute` must not modify the map ([section 5.6](Stdlib-Design#56-callbacks)).

### 13.1 `Std.Encoding`

Everything here needs T1 except the `Json` value type itself.

- **`Utf8`:** `encode(s)` (a built-in `uint8` list); `decode(bytes) → Result<string>`; `decode_lossy(bytes) → string`; `validate(bytes) → int` (the offset of the first invalid byte, or -1). `validate` works on bytes alone. The kernel `neura.encoding.utf8_validate` computes it (P2a).
- **`Hex`:** `encode(bytes) → string` (lowercase); `decode(text) → Result<List<uint8>>` (either case; an odd length or a non-hex character fails with an `Encoding` error). The kernels `neura.encoding.hex_encode` and `hex_decode` compute it (P2a).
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

- **Objects are member lists.** They keep insertion order in the serialized representation. Lookup is a linear scan. `Json.index(members)` builds a `TreeMap<string, JsonValue>` ordered by `Strings.compare` when callers need repeated lookups; for a repeated name the last value wins.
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

### 18.7 Encodings and digests

- **Additions.** `Crc32.create()` and `Sha256.create()` make fresh digests; `Base64.decode_unpadded` and `decode_url_unpadded` read the unpadded forms, which reject padding.
- **Utf8** delegates to `Strings`, so its errors match `Strings.from_bytes`; `validate` returns the length of the longest valid prefix, the offset `decode` reports.
- **Hex errors.** `invalid hex digit` at the byte; `odd number of hex digits` at the text length, reported only when every digit is valid.
- **Base64 errors.** `invalid character`, `invalid padding`, and `unexpected padding` at the byte; `unexpected end of data` at the text length; `nonzero trailing bits` at the last character. The first structural error wins.
- **Csv.** A CR that does not start a CRLF is data. An empty line is a record with one empty field, and a record with no fields is written as an empty line. Errors: `quote in unquoted field` and `text after closing quote` (Syntax), `unterminated quoted field` (UnexpectedEnd).
- **Json parse errors.** `Empty` for empty or all-whitespace text; `UnexpectedEnd` at the text length; `Syntax` for structure; `InvalidCharacter` inside a token, with escapes reported at the backslash; `OutOfRange` at the bracket that opens level 513. Top-level scalars are accepted.
- **Json values.** Numbers compare by a canonical decimal text, including exponents beyond `int64`. `hash` starts each variant from its position (Null 1 through Object 6), and an object's hash combines its member count with the wrapping sum of its distinct member hashes, so it agrees with order-insensitive equality even when names repeat. `number_to_int64` is `None` for anything but a plain integer. `index` keeps the last value of a repeated name. A `StringMap<JsonValue>` supports lookups; its `equals` and `to_string` are rejected at build time because `JsonValue` has no built-in value members.
- **Json traps.** `number is not finite`, `negative indent`, `number text`, and `number exponent out of range`, after `invalid argument: `.
- **Sha256** kept rolled loops while it was Neura code: unrolling cut steps by about four but grew the image by 1.5 to 3.6 MB. It now calls kernels (P2a), which cut the `sha256` benchmark from 163,795 steps and 861,597 image bytes to 31,043 steps (mostly building the input) and 600,765 bytes.

### 18.9 Hash collections, trees, and sequences

- **Compaction rule 1** also compacts when live entries plus tombstones fill `E`. Trailing releases leave tombstones behind, so without this addition the index could fill and a lookup for a missing key would not terminate.
- **Modification counts are `uint64`**, as [section 5.4](Stdlib-Design#54-iteration) states; compaction and `trim()` advance them, so an iterator traps after either. `clear()` returns to the table size chosen at construction.
- **Bulk removal.** `remove_if` and `retain_if` call the callback on every entry, then release the chosen entries and compact at most once. `compute` returns the result of its callback. A `with_keys` collection hashes with its stored function, so `hash_code` agrees with its equality.
- **IntMap and StringMap** are generated from `map.nra` with the key operations called directly (`tests/stdlib/hash-map/generators/gen_maps.py`); `StringMap` uses the string's built-in `hash_code` and `==`, which equal `Strings.hash` and `Strings.equals`, because `Std.Text` is above `Std.Collections` in the dependency order.
- **Extra members.** `with_keys_and_capacity`; `trim` and `validate` on every hash collection; `TreeMap.key_iterator`, `key_range`, and `descending_keys`, which `TreeSet` uses to avoid a tuple per element; `Sequence.from_iterator`, a public `Sequence` constructor from two functions, and `Sequence.iterator()` so that a sequence works once in for-each. Constructors of these collections take a module-private token, so only their module functions build them.
- **Sequence choices.** `range(from, to)` on a sorted collection is empty when `to` is not above `from`. `windowed` emits only full windows. `zip` and `chain` mark the other sequence used. `from_list` fails fast on a structural change to its list. `sum_float64` starts from the first element, so `[-0.0]` sums to `-0.0`, and an empty sequence sums to `0.0`. Maps and sets have no `sequence()` member; `ArrayList` and `LinkedList` build theirs with `from_iterator`.
- **Trap details.** `duplicate key`, `negative count`, `chunk size`, and `window size` after `invalid argument: `; `invalid state: hash table …` and `invalid state: tree …` for a failed `validate()`.
