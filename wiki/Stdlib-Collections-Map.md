# `Std.Collections.Map`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Collections.Map`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Collections.Map`](#exported-declarations)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Map** · [`export let Map = class<K, V> implements MutableMap<K, V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L22)
  A mutable hash table that visits entries in insertion order. Tagged `.NotThreadSafe`.
- **Map.Map** · [`export let init = func(seal: Seal, hash_table: hash_core.HashCore, hash: func(K) -> uint32, equal: func(K, K) -> bool)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L37)
  Initializes a map over the empty table supplied by the module factory.
- **Map.Map** · [`export let size = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L44)
  Returns the number of entries.
- **Map.Map** · [`export let is_empty = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L47)
  Returns true when there are no entries.
- **Map.Map** · [`export let clear = func`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L50)
  Removes all entries, resets the table to its original size, and invalidates iterators.
- **Map.Map** · [`export let contains_key = func(key: K) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L57)
  Reports whether an entry exists for `key`.
- **Map.Map** · [`export let get = func(key: K) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L61)
  Returns the associated value as `Some`, or `None` when the key is absent. Tagged `.NoDiscard`.
- **Map.Map** · [`export let get_or = func(key: K, fallback: V) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L70)
  Returns the associated value, or `fallback` when the key is absent.
- **Map.Map** · [`export let require = func(key: K) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L76)
  Returns the associated value. Traps with `no such element` when the key is absent.
- **Map.Map** · [`export let set = func(key: K, value: V)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L85)
  Stores the value for `key`. Replacing an existing value preserves the key and iterator validity.
- **Map.Map** · [`export let put = func(key: K, value: V) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L96)
  Stores the value for `key` and returns its previous value as `Some`, or `None` for a new key.
- **Map.Map** · [`export let delete = func(key: K) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L109)
  Removes the entry for `key`. Returns true if an entry was present.
- **Map.Map** · [`export let remove = func(key: K) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L119)
  Removes the entry for `key` and returns its value as `Some`, or `None` when absent.
- **Map.Map** · [`export let keys = func -> List<K>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L130)
  Copies the keys to a new built-in list in insertion order.
- **Map.Map** · [`export let values = func -> List<V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L145)
  Copies the values to a new built-in list in insertion order.
- **Map.Map** · [`export let entries = func -> List<(K, V)>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L160)
  Copies the `[key, value]` tuples to a new built-in list in insertion order.
- **Map.Map** · [`export let iterator = func -> Iterator<(K, V)>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L176)
  Returns a fail-fast iterator over `[key, value]` tuples in insertion order.
- **Map.Map** · [`export let put_all = func(other: Map<K, V>)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L180)
  Sets each entry of `other` in its iteration order.
- **Map.Map** · [`export let for_each = func(action: func(K, V) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L193)
  Calls `action` with the key and value of each entry in insertion order. The action leaves the map structure unchanged.
- **Map.Map** · [`export let remove_if = func(drop: func(K, V) -> bool) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L210)
  Calls `drop` once per entry in insertion order, then removes the matches and compacts at most once. The predicate leaves the map structure unchanged. The number of removed entries.
- **Map.Map** · [`export let get_or_put = func(key: K, make: func() -> V) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L242)
  Returns the associated value, or calls `make` once, stores its result, and returns it when absent. The factory leaves the map structure unchanged.
- **Map.Map** · [`export let merge = func(key: K, value: V, combine: func(V, V) -> V) -> V`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L259)
  Stores and returns `value` when the key is absent. Otherwise stores and returns `combine(old, value)`. The combiner leaves the map structure unchanged.
- **Map.Map** · [`export let compute = func(key: K, f: func(K, V?) -> V?) -> V?`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L278)
  Calls `f` with the key and its optional current value. Stores a `Some` result or removes the entry for `None`. The callback leaves the map structure unchanged. The result of the callback.
- **Map.Map** · [`export let contains_value = func(value: V) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L308)
  Tests whether `value.equals(held_value)` is true for any entry.
- **Map.Map** · [`export let trim = func`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L322)
  Compacts to the smallest table that holds the live entries and invalidates iterators.
- **Map.Map** · [`export let validate = func`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L328)
  Traps with "invalid state: ..." on a broken table invariant or when a live key's hash differs from its cached hash.
- **Map.Map** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L345)
  Another Map with the same size in which, for each of its entries, this map holds an equal value for the key.
- **Map.Map** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L368)
  The wrapping sum over entries of the key hash exclusive-or the value hash.
- **Map.Map** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L385)
  Formats entries as `{k: v, k2: v2}` in iteration order. The map prints "(this collection)" where its own text reaches it again.
- **Map** · [`export let create = func<K, V> -> Map<K, V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L557)
  Creates an empty map using `equals` and `hash_code` for its keys.
- **Map** · [`export let with_capacity = func<K, V>(capacity: int) -> Map<K, V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L562)
  Creates an empty table sized for `capacity` entries. Traps with `invalid argument: capacity` outside 0 through 2^29.
- **Map** · [`export let with_keys = func<K, V>(hash: func(K) -> uint32, same: func(K, K) -> bool) -> Map<K, V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L569)
  Creates an empty collection using the supplied hash and equality functions. Equality is an equivalence relation. Equal keys have equal hashes, and both results remain stable while stored. Neither function changes the collection it is called for. An operation during which one does may stop with a bounds failure.
- **Map** · [`export let with_keys_and_capacity = func<K, V>(hash: func(K) -> uint32, same: func(K, K) -> bool, capacity: int) -> Map<K, V>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/map.nra#L579)
  Creates an empty collection sized for `capacity` entries using the supplied key operations. Traps with `invalid argument: capacity` outside 0 through 2^29. Equal keys have equal hashes. Neither function changes the collection it is called for. An operation during which one does may stop with a bounds failure.
<!-- END SOURCE API -->

## Detailed contracts

The following sections are taken from the [standard library specification](Stdlib-Design) and the module's source comments. The source and the [language status](Status) identify shipped behavior.

### 5.4 Iteration

The loop form depends on the source value.

| Way | Available | Notes |
| --- | --- | --- |
| For-each over the built-in list from `ArrayList.items()`, or from any collection's `to_list()` | Yes | The built-in loop compares the list's structural version before each advance and traps with reason 5 on a change. `items()` is live; `to_list()` is a copy. |
| An index loop over `size()` and `get(index)` | Yes | For lists and deques. No modification check. |
| The collection's iterator object: `iterator()` returns a class with `has_next() → bool` and `next() → T` | Yes, as one concrete iterator class per collection | For a collection's iterator, `has_next` has no effect and can be repeated. For every iterator, a generator's included, `has_next` consumes nothing and repeating it repeats no work ([design](https://github.com/libneura/neura/blob/main/docs/design/Lifetime030.md), implemented, proposed). `next` returns the next element and advances, and traps with `no such element` at the end. An iterator is used once. |
| For-each directly over the collection | Yes | Lowers to the iterator protocol when the source implements `Iterable<T>`. Every public collection, `Sequence`, and `IntRange` implement it; `tests/stdlib/for-each` loops over each one. |

- **Iteration does not allocate per element.** `has_next` and `next` stay two calls. A single `next` returning `Optional<T>` would read well with `match`, but it would allocate an enum value for every element.
- **Map iteration yields tuples.** A map's iterator returns `(K, V)`. The tuple is an immutable snapshot of the entry, which is an immutable snapshot of one association.
- **No removal through iterators.** Collections remove in bulk with `remove_if` and `retain_if`.
- **Fail-fast iterator objects.** A wrapper over a single built-in list uses that list's `uint64` structural version. Other mutable collections use a `uint64` modification count and increment it after each structural change. An iterator records its version when created. `has_next` and `next` compare first and trap on a difference. Replacing an element by index or replacing the value for an existing key is not structural.
- The iteration order of every collection is specified in section 9.
- `Iterator<T>` and `Iterable<T>` are the interfaces for this protocol. Concrete iterator classes and collections implement these member signatures.
- A [generator](CoreLanguage#generators) is a function that returns a `Sequence<T>` over a generated `Iterator<T>`: its first `has_next` with nothing buffered runs the body to its next `yield`, and further calls run nothing until `next` takes the buffered value.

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

### 9.2 Equality of collections

All of this needs G3.

| Kind | Equal when | Hash | Text |
| --- | --- | --- | --- |
| List | Same class and size, with equal elements at each index | The list formula of [section 5.2](Stdlib-Design#52-equality-hashing-and-text) | `[a, b, c]` |
| Set | Same class and size, and this set contains each of the other's elements | The wrapping sum of the element hashes | `{a, b, c}` in iteration order |
| Map | Same class and size, and for each of the other's entries this map holds an equal value for the key | The wrapping sum over entries of key hash exclusive-or value hash | `{k: v, k2: v2}` in iteration order |
| `ArrayDeque`, `PriorityQueue`, `Sequence` | Identity | Identity | `[a, b, c]` in iteration order; `Sequence` prints `Sequence` |

`equals(other: class)` first tests whether `other` is an instance of the same collection type. It then downcasts and compares contents. Comparing an `ArrayList` with a `LinkedList` by content is the separate `Lists.same_elements` function over the list interface.

### 9.10 Interfaces and read-only views

All of this needs G4. The interfaces are declared in `Std.Collections` and the concrete classes are marked as implementing them; no member changes.

The read-only interfaces are `ListView<T>`, `SetView<T>` and `MapView<K, V>`; before 0.3.1 they were `List`, `Set` and `Map`, names that now belong to the built-in list `List<T>` and the hash classes `Map` and `Set` ([Map and Set](Collections#map-and-set)).

```text
Iterable<T>
└── Collection<T>            size, is_empty, contains, to_list, iterator
    ├── MutableCollection<T> add, remove, clear, ...
    ├── ListView<T> ──────── MutableList<T>
    ├── SetView<T> ───────── MutableSet<T>
    │   └── SortedSet<T>
    └── Queue<T> ─────────── Deque<T>

MapView<K, V> ── MutableMap<K, V>
└── SortedMap<K, V>
```

- Read-only and mutable interfaces are separate. A function that only reads takes the read-only interface, and no member simulates immutability by trapping.
- Members that need only other members (`is_empty`, `first`, `contains_all`, `for_each`) become default methods written once in the interface.
- `ImmutableList<T>`, `ImmutableSet<T>`, and `ImmutableMap<K, V>` are classes that copy their contents at construction and implement only the read-only interfaces. Their module functions `of` take a built-in list (for the map, a list of `(K, V)`; a duplicate key traps). They hold their contents in a list or a library collection, so they are not marked `.Immutable` and are not transferable.
- Members that an interface declares, such as `size()` and `is_empty()`, stay methods in every class, because an interface cannot require an [accessor](Types#accessors); `ArrayList.items()` stays a method with them. The immutable classes and `Sequence` are `const` and `.NoDiscard`, and every query that returns an `Optional` (`get`, `first_or_none`, `peek`, `floor`, and the like) is `.NoDiscard` ([Tags](Tags)).
- `Lists.same_elements`, `Sets.same_elements`, and `Maps.same_entries` compare collections of different classes through the read-only interfaces. They also need G3.
- For-each accepts an `Iterable<T>` through G5.
