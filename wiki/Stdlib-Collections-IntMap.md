# `Std.Collections.IntMap`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Collections.IntMap`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Collections.IntMap`](#exported-declarations)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **IntMap** · [`export let IntMap = class<V> implements MutableMap<int, V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L22)
  A mutable hash table that visits entries in insertion order. Tagged `.NotThreadSafe`.
- **IntMap.IntMap** · [`export let init = func(seal: Seal, hash_table: hash_core.HashCore)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L33)
  Initializes a map over the empty table supplied by the module factory.
- **IntMap.IntMap** · [`export let size = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L38)
  Returns the number of entries.
- **IntMap.IntMap** · [`export let is_empty = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L41)
  Returns true when there are no entries.
- **IntMap.IntMap** · [`export let clear = func`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L44)
  Removes all entries, resets the table to its original size, and invalidates iterators.
- **IntMap.IntMap** · [`export let contains_key = func(key: int) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L51)
  Reports whether an entry exists for `key`.
- **IntMap.IntMap** · [`export let get = func(key: int) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L55)
  Returns the associated value as `Some`, or `None` when the key is absent. Tagged `.NoDiscard`.
- **IntMap.IntMap** · [`export let get_or = func(key: int, fallback: V) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L64)
  Returns the associated value, or `fallback` when the key is absent.
- **IntMap.IntMap** · [`export let require = func(key: int) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L70)
  Returns the associated value. Traps with `no such element` when the key is absent.
- **IntMap.IntMap** · [`export let set = func(key: int, value: V)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L79)
  Stores the value for `key`. Replacing an existing value preserves the key and iterator validity.
- **IntMap.IntMap** · [`export let put = func(key: int, value: V) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L90)
  Stores the value for `key` and returns its previous value as `Some`, or `None` for a new key.
- **IntMap.IntMap** · [`export let delete = func(key: int) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L103)
  Removes the entry for `key`. Returns true if an entry was present.
- **IntMap.IntMap** · [`export let remove = func(key: int) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L113)
  Removes the entry for `key` and returns its value as `Some`, or `None` when absent.
- **IntMap.IntMap** · [`export let keys = func -> List<int>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L124)
  Copies the keys to a new built-in list in insertion order.
- **IntMap.IntMap** · [`export let values = func -> List<V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L139)
  Copies the values to a new built-in list in insertion order.
- **IntMap.IntMap** · [`export let entries = func -> List<(int, V)>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L154)
  Copies the `[key, value]` tuples to a new built-in list in insertion order.
- **IntMap.IntMap** · [`export let iterator = func -> Iterator<(int, V)>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L170)
  Returns a fail-fast iterator over `[key, value]` tuples in insertion order.
- **IntMap.IntMap** · [`export let put_all = func(other: IntMap<V>)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L174)
  Sets each entry of `other` in its iteration order.
- **IntMap.IntMap** · [`export let for_each = func(action: func(int, V) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L187)
  Calls `action` with the key and value of each entry in insertion order. The action leaves the map structure unchanged.
- **IntMap.IntMap** · [`export let remove_if = func(drop: func(int, V) -> bool) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L204)
  Calls `drop` once per entry in insertion order, then removes the matches and compacts at most once. The predicate leaves the map structure unchanged. The number of removed entries.
- **IntMap.IntMap** · [`export let get_or_put = func(key: int, make: func() -> V) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L236)
  Returns the associated value, or calls `make` once, stores its result, and returns it when absent. The factory leaves the map structure unchanged.
- **IntMap.IntMap** · [`export let merge = func(key: int, value: V, combine: func(V, V) -> V) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L253)
  Stores and returns `value` when the key is absent. Otherwise stores and returns `combine(old, value)`. The combiner leaves the map structure unchanged.
- **IntMap.IntMap** · [`export let compute = func(key: int, f: func(int, V?) -> V?) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L272)
  Calls `f` with the key and its optional current value. Stores a `Some` result or removes the entry for `None`. The callback leaves the map structure unchanged. The result of the callback.
- **IntMap.IntMap** · [`export let contains_value = func(value: V) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L302)
  Tests whether `value.equals(held_value)` is true for any entry.
- **IntMap.IntMap** · [`export let trim = func`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L316)
  Compacts to the smallest table that holds the live entries and invalidates iterators.
- **IntMap.IntMap** · [`export let validate = func`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L322)
  Traps with "invalid state: ..." on a broken table invariant or when a live key's hash differs from its cached hash.
- **IntMap.IntMap** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L339)
  Another IntMap with the same size in which, for each of its entries, this map holds an equal value for the key.
- **IntMap.IntMap** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L362)
  The wrapping sum over entries of the key hash exclusive-or the value hash.
- **IntMap.IntMap** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L379)
  Formats entries as `{k: v, k2: v2}` in iteration order. The map prints "(this collection)" where its own text reaches it again.
- **IntMap** · [`export let create = func<V> -> IntMap<V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L537)
  Creates an empty map with the default table size.
- **IntMap** · [`export let with_capacity = func<V>(capacity: int) -> IntMap<V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/int-map.nra#L541)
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

### 18.9 Hash collections, trees, and sequences

- **Compaction rule 1** also compacts when live entries plus tombstones fill `E`. Trailing releases leave tombstones behind, so without this addition the index could fill and a lookup for a missing key would not terminate.
- **Modification counts are `uint64`**, as [section 5.4](Stdlib-Design#54-iteration) states; compaction and `trim()` advance them, so an iterator traps after either. `clear()` returns to the table size chosen at construction.
- **Bulk removal.** `remove_if` and `retain_if` call the callback on every entry, then release the chosen entries and compact at most once. `compute` returns the result of its callback. A `with_keys` collection hashes with its stored function, so `hash_code` agrees with its equality.
- **IntMap and StringMap** are generated from `map.nra` with the key operations called directly (`tests/stdlib/hash-map/generators/gen_maps.py`); `StringMap` uses the string's built-in `hash_code` and `==`, which equal `Strings.hash` and `Strings.equals`, because `Std.Text` is above `Std.Collections` in the dependency order.
- **Extra members.** `with_keys_and_capacity`; `trim` and `validate` on every hash collection; `TreeMap.key_iterator`, `key_range`, and `descending_keys`, which `TreeSet` uses to avoid a tuple per element; `Sequence.from_iterator`, a public `Sequence` constructor from two functions, and `Sequence.iterator()` so that a sequence works once in for-each. Constructors of these collections take a module-private token, so only their module functions build them.
- **Sequence choices.** `range(from, to)` on a sorted collection is empty when `to` is not above `from`. `windowed` emits only full windows. `zip` and `chain` mark the other sequence used. `from_list` fails fast on a structural change to its list. `sum_float64` starts from the first element, so `[-0.0]` sums to `-0.0`, and an empty sequence sums to `0.0`. Maps and sets have no `sequence()` member; `ArrayList` and `LinkedList` build theirs with `from_iterator`.
- **Trap details.** `duplicate key`, `negative count`, `chunk size`, and `window size` after `invalid argument: `; `invalid state: hash table …` and `invalid state: tree …` for a failed `validate()`.
