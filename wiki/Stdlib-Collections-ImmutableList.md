# `Std.Collections.ImmutableList`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Collections.ImmutableList`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Collections.ImmutableList`](#exported-declarations)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **ImmutableList** · [`export let ImmutableList = class<T> implements ListView<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L14)
  A positional collection with its own shallow copy of the supplied list. Tagged `.Final`, `.NoDiscard`.
- **ImmutableList.ImmutableList** · [`export let init = func(values: T[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L19)
  Copies `values`.
- **ImmutableList.ImmutableList** · [`export let size = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L31)
  Returns the number of elements.
- **ImmutableList.ImmutableList** · [`export let is_empty = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L34)
  Returns true when there are no elements.
- **ImmutableList.ImmutableList** · [`export let get = func(index: int) -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L37)
  Returns the element at zero-based `index`. An invalid index causes a bounds trap.
- **ImmutableList.ImmutableList** · [`export let first = func -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L40)
  Returns the first element. Traps with `no such element` when empty.
- **ImmutableList.ImmutableList** · [`export let last = func -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L48)
  Returns the last element. Traps with `no such element` when empty.
- **ImmutableList.ImmutableList** · [`export let first_or_none = func -> optional.Optional<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L57)
  Returns the first element as `Some`, or `None` when empty. Tagged `.NoDiscard`.
- **ImmutableList.ImmutableList** · [`export let last_or_none = func -> optional.Optional<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L66)
  Returns the last element as `Some`, or `None` when empty. Tagged `.NoDiscard`.
- **ImmutableList.ImmutableList** · [`export let contains = func(value: T) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L74)
  Tests membership with `value.equals(element)`.
- **ImmutableList.ImmutableList** · [`export let index_of = func(value: T) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L77)
  Returns the lowest index where `value.equals(element)` is true, or -1 when absent.
- **ImmutableList.ImmutableList** · [`export let last_index_of = func(value: T) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L90)
  Returns the highest index where `value.equals(element)` is true, or -1 when absent.
- **ImmutableList.ImmutableList** · [`export let index_where = func(test: func(T) -> bool) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L102)
  Returns the first index accepted by `test`, or -1 if no element matches.
- **ImmutableList.ImmutableList** · [`export let for_each = func(action: func(T) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L115)
  Calls `action` once for each element in list order.
- **ImmutableList.ImmutableList** · [`export let slice = func(start: int, end: int) -> ImmutableList<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L127)
  A new ImmutableList with the elements from `start` inclusive to `end` exclusive. Traps with "invalid argument: range" unless 0 <= start <= end <= size().
- **ImmutableList.ImmutableList** · [`export let binary_search = func(value: T, c: func(T, T) -> ordering.Ordering) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L142)
  Returns the first comparator-equal index, or `-insertion_point - 1` when absent. The list is already sorted by `c`.
- **ImmutableList.ImmutableList** · [`export let to_list = func -> T[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L146)
  A new built-in list in order.
- **ImmutableList.ImmutableList** · [`export let iterator = func -> Iterator<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L158)
  Returns an iterator over the stable list in index order.
- **ImmutableList.ImmutableList** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L162)
  Another ImmutableList with the same element type, size, and equal elements at each index.
- **ImmutableList.ImmutableList** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L179)
  Folds the element hashes in list order from 1, multiplying by 31 before each addition with 32-bit wraparound.
- **ImmutableList.ImmutableList** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L183)
  `[a, b, c]`. The elements exist before the list, so it can never contain itself.
- **ImmutableList** · [`export let of = func<T>(items: T[list]) -> ImmutableList<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/collections/immutable-list.nra#L217)
  Copies `items`.
<!-- END SOURCE API -->

## Detailed contracts

The following sections are taken from the [standard library specification](Stdlib-Design) and the module's source comments. The source and the [language status](Status) identify shipped behavior.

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
- `ImmutableList<T>`, `ImmutableSet<T>`, and `ImmutableMap<K, V>` are classes that copy their contents at construction and implement only the read-only interfaces. Their module functions `of` take a built-in list (for the map, a list of `(K, V)`; a duplicate key traps). They hold their contents in a list or a library collection, so they are not marked `#Immutable` and are not transferable.
- Members that an interface declares, such as `size()` and `is_empty()`, stay methods in every class, because an interface cannot require an [accessor](Types#accessors); `ArrayList.items()` stays a method with them. The immutable classes and `Sequence` are `#Final` and `#NoDiscard`, and every query that returns an `Optional` (`get`, `first_or_none`, `peek`, `floor`, and the like) is `#NoDiscard` ([Tags](Tags)).
- `Lists.same_elements`, `Sets.same_elements`, and `Maps.same_entries` compare collections of different classes through the read-only interfaces. They also need G3.
- For-each accepts an `Iterable<T>` through G5.
