<!-- Generated from docs/lang/Collections.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Arrays and lists

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

A [fixed array](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md#fixed-size-arrays) `T[N]` has a compile-time length. It has the same storage rules as `T[]` and can be used wherever `T[]` is expected. An explicit cast from `T[]` checks the length once and traps on a mismatch.

Arrays and lists are built-in, homogeneous collections. An array type adds the suffix `[]` to its element type; the growable list is `List<T>`:

| Type | Meaning |
| --- | --- |
| `string[]` | Array of strings. |
| `string[3]` | Array of exactly three strings. |
| `List<string>` | List of strings. |
| `string[][]` | Array of arrays of strings. |
| `List<List<string>>` | List of lists of strings. |
| `List<string>[]` | Array of lists of strings. |
| `List<string[]>` | List of arrays of strings. |

Read array suffixes from left to right: each `[]` wraps the type to its left. Nested collections are collections of collections, not necessarily rectangular matrices. Each inner collection has its own length; rows can have different lengths.

`List` is a [built-in type name](Types#built-in-type-names), as `string` is: `List<T>` is always the built-in list, and no class, record, interface, tagged union, type alias, type parameter or import of a type in any scope may be named `List` ([E0589](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0589.md)). A C struct named `List` is imported as `List_`. `List` takes exactly one type argument, its element type (`E0417` otherwise), and the element cannot be a primitive reference (`E0428`). A built-in list is not an instance of an interface: where a `Std.Collections` interface such as `ListView<T>` is expected, adopt it without copying with `ArrayList.wrap(list)`. Messages, `typeof` and reflection names write the type as `List<T>`, and the debugger writes `List<T>` with the element type the image names (a class element shows as `List<tuple>` or `List<object>`). The suffix spelling `T[list]` of 0.3.0 is retired: it is [E0297](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0297.md), and `neura check --fix` writes `List<T>`. Written as a type, the suffix is reported with the file's syntax errors, all at once, and the file's name and type errors wait until none remains; inside `typeof(...)`, where the parser reads `int[list]` as an index, it is reported only when the checking of names and types reaches it, which another error in the file can prevent.

## Construction and length

A bracketed literal constructs an array using the expected type. Its elements must be assignable to that type's element type. An empty literal requires an expected type. A list is constructed with `new`: `new([1, 2, 3])` where the list type is known from context, `new List<int>([1, 2, 3])` with the type written, `new` alone for an empty list of a known type, and `new(0 .. count)` or `new List<int>(0 .. count)` from a range. The elements, or the range's bounds, are evaluated once, in written order, straight into the list. A bare literal or range where a list is expected is the error `E0450`, and `neura check --fix` inserts the `new` and keeps the literal, its comments and its order. A nested list needs its own `new`, and a list that is already a value, such as the result of a call, needs none. For example:

<!-- example: check -->
```neura
let names: string[] = ["Ada", "Lin"];
let queue: List<string> = new(["first", "second"]);
let empty: List<string> = new;
let rows: string[][] = [["a", "b"], ["c"]];
```

An array's length is fixed when it is created, including when that length is determined at runtime. An unsized array type leaves the length open, so arrays of different lengths can both have type `string[]`. Elements can be replaced, but an array cannot be extended, shortened, or resized. Assigning a different array to a variable replaces its value; it does not resize the original array.

### Ranges

`start .. stop` constructs a collection starting at `start` and ending before `stop`. Supply a step with `start .. stop : step`. Braces may group a range as `{start .. stop : step}`. The step defaults to one. A negative step counts down. A range whose start has already reached or passed its stop in the selected direction is empty. A zero step traps, including for an empty range.

<!-- example: check -->
```neura
let numbers = {0 .. 5};                 // int[] containing 0, 1, 2, 3, 4
let evens: List<int> = new(0 .. 8 : 2); // [0, 2, 4, 6]
let descending = 5 .. 0 : -2;          // [5, 3, 1]
```

An expected array or list type determines the result and the integer type of the bounds and step; a list is constructed with `new(start .. stop)`. Without that context the result is an array and the start determines its element type. Bounds and step are evaluated once, from left to right. Construction checks the result length against the `int32` limit and the applicable stack or heap limit and does not advance past the last element. A constructed list starts with version zero.

`start ..= stop` is the inclusive range ([design](https://github.com/libneura/neura/blob/main/docs/design/Expressions030.md#ranges-with-), implemented, proposed): it also contains `stop` when the step reaches it, and otherwise has the typing, step, braces, evaluation order and failures of `..`. `3 ..= 3` has one element and `3 ..= 2` none. A range that ends at its type's largest or smallest value, such as `250 ..= 255` as `uint8`, is constructed without computing a value past it, and a range over a whole 32-bit or 64-bit domain fails with the length failure of an over-long `..` range. A range takes exactly two bounds, and `..=` does not combine with `..` (`E0263`). A statement that is exactly `place ..= value;` is not a range: on a string it is the retired append, [E0287](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0287.md), whose fix writes `place += value;`, and any other destination is `E0262`.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let digits = 0 ..= 9;                 // [0, 1, ..., 9]
        let countdown = 6 ..= 0 : -3;         // [6, 3, 0]
        let top: uint8[] = 250 ..= 255;       // ends at the uint8 maximum
        console.print_line(digits.length.to_string() + " " + countdown[2].to_string() + " " +
                           top[5].to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
10 0 255
```

Strings are joined with `+`, not `..`: when the first operand of `..` is a `string`, the expression is the retired [string chain](CoreLanguage#string-chains), [E0287](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0287.md), whose fix writes `+`. Binary operators bind more tightly than `..` and `..=`, and the conditional operator binds more loosely. Group a stepped range with parentheses or braces in a conditional's middle arm so its step colon stays separate from the conditional's colon. Ranges can be passed, returned, indexed after grouping, or used directly as a for-each source. A range literal written directly as a for-each source is counted without being built, so it allocates nothing and is not bound by the stack or heap limit ([Loops](CoreLanguage#loops)); its elements, evaluation order and failures are those of the built range.

A list can grow or shrink through its built-in operations. Both collections expose their current element count as `length`, of type `int` (`int32`). `append(value)` adds an element to a list, and `remove_at(index)` removes the element at an index and shifts subsequent elements left. These operations are not available on arrays.

A list's read-only `version` is a `uint64`. It starts at zero and advances modulo 2^64 on every successful append or removal. Element assignment leaves it alone. Wrappers can save it when they create an iterator and compare it before advancing, including after a structural change made through another reference to the same list.

## Array lifetime

A fresh array belongs to the lexical block that creates it, including each iteration of a loop. Leaving that block releases its storage. An inner block can borrow an outer array. Assignment aliases an array, with the same cells and identity. An assignment that would keep an array or any of its backing rows past their owner is an [E0451](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0451.md) error.

A function can return a fresh array and its backing arrays by transferring their storage to the caller. Returning a parameter, global array, or a row borrowed from either is an error. The rule also applies to arrays inside tuple and enum results.

<!-- example: check -->
```neura
const grid = func(limit: int) -> int[][] {
    last shared = 0 .. limit;
    return [shared, [9], shared];
};
```

A class field, list element, message, task argument, or escaping closure cannot retain an activation array. A non-retaining call can borrow it for the call. Use a list, including a list of lists for ragged data, when the collection needs to live in heap storage. An array initialized as a global or static field lives for the execution.

The runner counts region allocations against `--max-stack-cells` and reports their peak with `--stats`. List allocation counts against the heap limit.

## Indexing and safety

Indexing is zero-based. Reading or writing `collection[index]` is valid only when the index is an integer in the range `0 <= index < collection.length`. Every access is bounds checked; an invalid index, including a negative index, causes a bounds error and terminates the current operation before any out-of-bounds memory is accessed. `remove_at` has the same index requirement. An implementation may eliminate a check only when it can prove that doing so preserves this behavior. Nested indexing checks each level independently.

Collection operations must also check length and allocation arithmetic for overflow and fail safely if a requested size cannot be represented or allocated. Safe Neura code cannot use collection indexing or list operations to read or write outside the collection's storage. This guarantee does not by itself specify the safety of external native code.

The spelling of bounds and allocation errors, error handling, list ownership, collection equality, and general allocation APIs remain to be specified. In particular, a fixed array length does not imply immutable elements or exclusive ownership.

A negative index fails with trap reason 2 (bounds failure); an index at or past the length is a bounds fault detected by NVM. Both end the run with status 139, `ExitCode.SegmentationFault` ([Errors](Errors)).

## Iteration

`for (let element in collection) { ... }` visits an array's or a list's elements in index order ([Core language](CoreLanguage#loops)). Assigning to elements by index during the loop is allowed. Appending to or removing from a list while a for-each loop visits it, through any alias, makes the loop trap with reason 5 before its next advance; each list carries a structural version that every successful `append` and `remove_at` changes.

The same loop visits any value that implements `Std.Collections.Iterable<T>`, calling `iterator()` once and then `has_next()` and `next()` ([Core language](CoreLanguage#loops)). Every standard-library collection, `Sequence`, and `Std.Core.IntRange` implement it, and a program's own classes can too. A source that is not an array, list, or `Iterable<T>` is rejected, as is an element annotation that differs from `T`.

## Finite tables

A [`table<K, V>`](Module-Interfaces#tables) holds a value for every key of a finite type. The key type is `bool` or a non-generic enum. An arm names a variant without its payload. Lookup ignores the payload and returns the saved value for that variant.

<!-- example: check -->
```neura
const Page = enum (Home, Part { id: int64 }, Help);
const Paths = table (Page.Part => "/parts/{id}", _ => "/");
last path = Paths[Page.Part { id: 7 }];
```

The compiler checks coverage and rejects duplicate arms. Values run once, in source order. The final wildcard supplies the same saved value to every remaining entry. The table is immutable and supports lookup only. Its entries are stored inline in variant order, subject to the [64-word limit](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0449.md): a table holds at most 64 value words in all, so at most 64 keys for a one-word value and fewer for a wider value type. This is a stated limit of 0.3.1 ([Status](Status#outside-this-release)). A lookup reads the key's ordinal once and selects the entry with a balanced comparison tree, at most ⌈log₂ n⌉ comparisons for `n` keys.

A table bound with [`comptime`](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md#values-that-cross-to-run-time) is a compile-time value. Its values that cross to run time become a constant of its words, and a lookup at compile time and the same lookup at run time give the same value:

<!-- example: check -->
```neura
const Page = enum (Home, Part(int), Info);
comptime Labels = table<Page, string> (Page.Part => "part", _ => "other");
comptime PartName = Labels[Page.Part(3)];
```

## Map and Set

`Std.Collections.Map<K, V>` and `Std.Collections.Set<T>` are the library's hash collections, classes written in Neura ([Standard library](Stdlib-Design#96-hash-collections)). They were `HashMap` and `HashSet` before 0.3.1; the read-only interfaces they implement are `MapView<K, V>` and `SetView<T>`, as the list interface is `ListView<T>`, so that the short names belong to the classes a program constructs. These are renames only: nothing a program can observe changes but the names.

- **Order.** Iteration visits entries in insertion order. Setting the value of a key that is present keeps its place; removing a key and adding it again moves it to the end. The order does not depend on hash values, on the table's size, or on the run.
- **Missing keys.** `get` returns `Optional<V>`, and `require` fails with `no such element` (an explicit program failure, trap reason 3) when the key is absent.
- **Mutation during iteration.** Adding or removing a key while an iterator or a for-each loop walks the collection, through any alias, makes its next step fail with `collection modified during iteration` (an explicit program failure, trap reason 3, where the built-in list's loop traps with reason 5). Setting the value of a present key is not a structural change.
- **Growth and limits.** The table doubles as entries arrive and never shrinks on its own; a table that would pass 2^30 slots traps with `invalid argument: capacity`.
- **Keys.** `create<K, V>()` compares keys with `equals` and hashes them with `hash_code`; `with_keys(hash, same)` takes the two operations as function values. The two operations, a key class's own `equals` and `hash_code` included, must not change the collection they are called for. An operation during which they do may stop with a bounds failure, and `contains` may answer that a key is present although the comparison that matched it has just removed it. After an insertion whose comparison added the same key, the collection may hold that key twice. They may read that collection, and read and change others.
- **Adversarial keys.** `create` does not seed the hash: the same keys always build the same table, so step counts are reproducible. A lookup is expected constant time with well-distributed hashes and linear in the number of entries in the worst case, and a peer that chooses the keys can choose them to collide. The seeded form is `with_keys(keyed_hash, same)`, where `keyed_hash` hashes a key under a secret: a keyed cryptographic hash such as `Std.Crypto.Hash.Blake3.keyed_hash` under a 32-byte secret from `SecureRandom`, as below. A peer that does not know the secret cannot choose keys that collide. It costs a keyed hash, a cryptographic function run in neuron circuits, on every insertion, lookup and removal, many times the steps of `hash_code`; the program has to write each key as bytes and keep the secret; and step counts then vary with the secret from run to run. Iteration order does not depend on hash values in either form, only on the order of insertion, so a seeded table iterates as an unseeded one does. Where that cost is too high, `TreeMap` and `TreeSet` are logarithmic in the worst case without a secret, and iterate in key order.

<!-- example: check -->
```neura
import Std.Collections.Map as map;
import Std.Core.String as strings;
import Std.Crypto.Hash.Blake3 as blake3;

// A map of string keys seeded with a 32-byte secret, such as
// SecureRandom's fill_bytes(32).
const seeded = func(secret: List<uint8>) -> map.Map<string, int> {
    let hash = new func(key: string) -> uint32 {
        let digest = blake3.keyed_hash(secret, strings.get_bytes(key), 4);
        return (digest[0] as uint32) | ((digest[1] as uint32) << 8) | ((digest[2] as uint32) << 16) |
            ((digest[3] as uint32) << 24);
    };
    return map.with_keys<string, int>(hash, func(a: string, b: string) -> bool => a == b);
};
```

For keys a peer chooses, where a secret is not wanted, `tree_map.create<K, V>(comparator)` takes a comparator instead of a hash, so no choice of keys can make its lookups collide, and it iterates in the comparator's order:

<!-- example: run -->
```neura
import Std.Collections.TreeMap as tree_map;
import Std.Core.Int32 as int32;
import Std.Core.Ordering as ordering;
import Std.Core.String as strings;
import Std.Io.Console as console;
import Std.Program as program;

const by_name = func(a: string, b: string) -> ordering.Ordering =>
    int32.compare(strings.compare_to(a, b), 0);

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let seen = tree_map.create<string, int>(by_name);
        for (let name: string in ["mallory", "alice", "bob", "alice"]) {
            seen.set(name, seen.get_or(name, 0) + 1);
        }
        console.print_line(seen.to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
{alice: 2, bob: 1, mallory: 1}
```

## FrozenList

`Std.Collections.Frozen.FrozenList<T>` is a list that nobody can change, with storage nobody else holds. Its element type must be deeply immutable: `bool`, a number, `string`, a tuple or enum of such parts, an `.Immutable` class whose fields are too, or a `FrozenList` of them (`E0580` at the type argument otherwise, also when a generic function passes its type parameter on). The class is `.Immutable`, so a [UI state](StateAndComponents) may hold one. It cannot yet cross to another task: the image format admits no collection in a transferable layout, so sending a `FrozenList` on a channel or to `spawn` is `E0602` in 0.3.1.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Collections.Frozen as frozen;
import Std.Program as program;

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let source: string[] = ["bolt", "nut"];
        let parts = frozen.copy_of<string>(source);
        source[0] = "gear";
        let more = parts.appended("washer");
        console.print_line(parts.to_string() + " " + more.to_string());
        for (let part: string in more) {
            console.print_line(part);
        }
        return program.ExitCode.Ok;
    };
);
```

```text
[bolt, nut] [bolt, nut, washer]
bolt
nut
washer
```

| Member | Meaning |
| --- | --- |
| `frozen.copy_of<T>(array)`, `frozen.copy_of_list<T>(list)`, `frozen.of<T>(items...)`, `frozen.empty<T>()` | Copy the elements into new private storage. Nothing freezes a list in place, so a later change to the source is not seen. |
| `length()`, `is_empty()`, `get(index)`, `first_or_none()`, `last_or_none()`, `contains(value)`, `index_of(value)`, `for_each(action)`, for-each | Reads. `get` with an index out of range traps as a list index does. `contains` and `index_of` compare with `.equals()`. |
| `slice(start, end)`, `appended(value)`, `replaced(index, value)`, `removed(index)`, `concat(other)` | Return a new list and leave this one unchanged. They copy; no storage is shared between lists. |
| `to_list()` | A fresh built-in list; changing it changes nothing in the `FrozenList`. |
| `equals`, `hash_code`, `to_string` | Compare elements with `.equals()` at each index, fold the element hashes as a list does, and print `[a, b]`. `==` calls `equals`, and `===` compares the references. |

The storage is a `last` list field tagged [`.Frozen`](Tags#frozen), which only the standard library may write. The compiler checks that the constructor assigns it once, from a list the constructor created and only filled, and that the class reads it only by index and length (`E0581`); with that, the `.Immutable` check accepts the field. `ImmutableList`, `ImmutableSet` and `ImmutableMap` keep their meaning, read-only views of a shallow copy: they are not deeply immutable and are rejected where a deeply immutable type is required.

See [collections.nra](https://github.com/libneura/neura/blob/main/examples/types/collections.nra) for examples of indexing, mutation, and nested types; the test driver in `tests/backend/examples/collections-driver.nra` builds and runs it.
