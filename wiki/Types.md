<!-- Generated from docs/lang/Types.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Types

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

Types describe values used in declarations, parameters, and return values.
Bindings and function parameters put the type after the name.

<!-- example: check -->
```neura
let count: int32 = 1;
const advance = func(count: int32) -> int32 {
    return count + 1;
};
```

## Built-in types

The built-in types are listed below. [Numbers](Numbers) specifies the numeric types' representation, literals, arithmetic, overflow, rounding, and conversions.

| Type | Purpose |
| --- | --- |
| `bool` | Boolean value. |
| `byte` | A byte of data: another name for `uint8`. |
| `int8`, `int16`, `int32`, `int64` | Signed integers of the indicated width in bits. |
| `uint8`, `uint16`, `uint32`, `uint64` | Unsigned integers of the indicated width in bits. |
| `int` | General-purpose integer: another name for `int32`. |
| `float16`, `float32`, `float64` | IEEE 754 binary16, binary32, and binary64 floating point. |
| `float` | Another name for `float32`. |
| `bfloat16` | Brain floating point (BF16): binary32's 8-bit exponent with a 7-bit fraction. |
| `char` | One Unicode scalar value: a code point from U+0000 through U+10FFFF that is not a surrogate. See [Characters](#characters). |
| `string` | Immutable UTF-8 text with bytewise equality and byte-indexed primitives. |
| `class` | An umbrella reference type for every class instance. |
| `void` | No return value. |

Low-precision formats such as FP8 and packed integer formats are not part of the language. Every numeric operation is computed by neuron circuits, so no type depends on hardware support.

Arrays and lists are built-in collection types, written `string[]` and `List<string>` respectively. Arrays have a fixed length; lists can grow and shrink. The two forms nest: `List<int[]>` is a list of arrays and `List<int>[]` an array of lists. See [Arrays and lists](Collections) for their syntax and safety rules.

### Built-in type names

The names of the built-in types in the table above other than `class`, together with `List`, [`type`](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md#the-type-type) and [`any`](#the-type-any), are built-in type names: wherever a type is read, such a name means the built-in type, whatever the file declares or imports. No declaration that names a type takes one: a class, record, interface, tagged union, type alias, type parameter, or an import item or alias of a type is [E0589](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0589.md) when it does, in every scope, a module's members and the modules a file imports included. A module, an import alias of a module (`import Std.Core.Int32 as int32;`), a function, field, parameter or local binding with such a name keeps its meaning. `any` is reserved more widely: no module or import alias takes it either ([E0311](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0311.md)). (`class` is a keyword, so nothing takes it.) The rule exists because such a declaration would either be unreachable as a type, as a class named `string` is, or change what a program means: 0.3.0 allowed a program's own `List`, and `List<int>` now names the built-in list.

### Text primitives

String equality compares UTF-8 bytes. `text.byte_length` returns the byte count as `int` and `text.byte_at(index)` returns a checked `uint8`. `text.slice(start, end)` accepts a half-open range with endpoints on UTF-8 character boundaries. `string.from_utf8(bytes)` copies a `uint8[]` or `List<uint8>` and returns `(bool, string)`. Invalid input returns `(false, "")`. Valid empty input returns `(true, "")`.

### Characters

A `char` holds one Unicode scalar value, a code point from U+0000 through U+10FFFF outside the surrogates U+D800 through U+DFFF. It is a value: two characters are equal when their code points are, `<`, `<=`, `>` and `>=` compare code points, `hash_code()` is the code point, and `to_string()` is the one-character string in UTF-8. A `char` is neither an integer nor a string: it has no arithmetic, and it is not an operand of string `+`. Besides a literal and a conversion, text gives characters: `s.characters()` is the `char[list]` of a string's scalars and `s.character_at(offset)` the one at a UTF-8 byte offset ([String](StandardLibrary#string)).

A character literal is one character between single quotes, `'A'` or `'é'`, or one escape: `\n`, `\r`, `\t`, `\0`, `\\`, `\'`, `\"`, `\xHH` up to `\x7F`, and `\u{H}` with one to six hexadecimal digits naming a scalar value. A literal is a `char` wherever it stands. A byte is written as a [byte literal](CoreLanguage#byte-literals), `b'A'`.

`as` converts a `char` to and from `uint32` only. `c as uint32` is the code point. `u as char` checks the value and traps with `invalid argument: not a Unicode scalar value` for a surrogate or a value above U+10FFFF, so no expression produces a `char` that is not a scalar value; `Character.try_of(u)` gives `None` instead. When `u` is a literal expression ([Conversions](Numbers#conversions)) the check is made when the program compiles: `55296 as char`, a surrogate, and `1114112 as char`, above U+10FFFF, are [E0424](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0424.md).

<!-- example: check -->
```neura
let letter = 'A';
let accent: char = 'é';
let smile = '\u{1F600}';
let code = smile as uint32;
let back = code as char;
let ordered = letter < accent && back == smile;
let text = accent.to_string() + smile.to_string();
```

A range with `char` bounds, `'a' .. 'z'` or `'a' ..= 'z'`, is a range of characters. It skips the surrogate block: `'\u{D7FF}' ..= '\u{E000}'` has two elements. Its step, after `:`, is an `int32` that counts scalar values, so `: 2` across the block takes every second scalar of the sequence without the block, and a negative step goes down. The range is built as an array of `char`, so `.length` is its count, without the surrogates it skips.

Code written for the retired class `Character` ([E0587](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0587.md)) changes meaning in three places without a diagnostic: `==` on two characters compared the objects and compares the code points, so `character.of(65) == character.of(65)` was `false` and is `true`; a character in an `any` matches a `char` arm and no longer a class arm; and `typeof` gives `char`. A 0.3.0 character literal was an integer, and is a `char` now: where its use fixes a type, as in `let n: int32 = 'A'` or `'A' + 1`, that is an error, and where nothing does, as in `let x = 'A'`, the binding is a `char` without one. No automatic step rewrites these literals; convert a code point with `'A' as uint32`.

`Std.Core.Character` is the companion of `char` (below): `c.is_letter()`, `c.to_upper()` and `c.get_type()` call its functions on the character, and `Character.of(u)`, `try_of(u)` and `from_text(text)` give a `char`, an `Optional<char>` and an `Optional<char>`. A `char` takes part in generics, collections and map keys like any value type, and in a `match` arm `c: char`. It is `Ordered<char>`, which the companion declares, and not `Comparable<char>`: a generic function that compares characters bounds its parameter with `Ordered`. A `&char` parameter, binding or field is accepted as a `&uint32` one is, and refers to the storage of a `char`. The image holds a `char` as its code point, one `uint32` word; an `any` holding one carries the tag of `char`, so `a is char` and `a is uint32` stay distinct.

### Primitive companions

Booleans, sized integers and floats, strings and characters have [standard library companions](Stdlib-Design#7-primitive-companion-modules). A primitive-qualified call such as `int32.parse("42")` looks up an exported function in that companion. A call on a value passes it as the first argument to a function whose first parameter has the same primitive type.

<!-- example: check -->
```neura
let score: int16 = -7;
let magnitude = score.abs();
let suffix = "préfixe".substring(4);
```

Aliases use the companion of their resolved type. Built-in members take precedence. The compiler resolves the companion from the trusted standard library on first use and emits an ordinary module call with primitive values.

### Primitive references

Prefix a Boolean, integer, float, character, or string type with `&` to declare a non-null alias to mutable storage of that exact type. An ordinary read through the alias yields the stored primitive value. Assigning through the alias changes the stored value and leaves the alias pointing at the same storage. A record is borrowed too, as `&R`, by a parameter only ([Records](#records)), and so is a record's `let` component of one of these types, `&p.x` ([Exclusivity](#exclusivity)). In generic code `&T` takes the type that its instance gives `T`, which must be one of these types or a record; such a `&T` is the type of a parameter or a binding, not of a field or a result (E0428).

<!-- example: check -->
```neura
const increment = func(value: &int) {
    value += 1;
};

let count: int = 10;
let alias: &int = &count;
increment(&alias);
alias = 20;
// count is now 20.
```

A reference initializer, argument, or return takes a mutable place or an existing reference to the same resolved primitive type, written with `&` before it: `increment(&count)`, `let alias: &int = &count;`, `return &total;` or `=> &total` from a function that returns `&T`. Without `&`, such a place is [E0286](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0286.md), and `neura check --fix` writes it. A reference that a call returns is not a place and is bound without `&`, a receiver is never marked, and a plain argument that a by-value overload takes needs none, a reference already held included, which the overload reads: in an overload group, `&` selects the `&T` alternative. `&` stands only at the start of an argument, an initializer, a returned value or an arrow body ([E0285](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0285.md)), and a `&` before a value bound any other way, or before something that is not a place, is [E0293](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0293.md). The constructor's first assignment to a reference field binds it, so its place takes `&` too, `alias = &seed;`, and is E0286 without it; a later assignment writes through the reference and takes none, and a `&` there is E0293. Mutable locals, ordinary parameters, globals, static fields, and instance fields can supply storage, and so can a record's `let` component of one of these, through `let` components only (`let r: &int = &p.x;`, `&p.q.n`, E0402 otherwise); the binding is the component itself, so a write to the whole record is seen through it, and a borrow of it is held by the function that makes it (E0452). Literals, temporary values, collection elements and components under them, constant primitive bindings, and `nil` are invalid in this context: a binding does not take `&xs[i].x` ([E0428](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0428.md)), which a call's argument borrows for the call. Use an explicit reference type when a declaration must preserve an alias. A `const` reference binding still writes through to its mutable referent because the alias itself is fixed.

Local and global reference declarations require initializers. Static reference fields are unavailable. An instance reference field can bind in its declaration or in its constructor. For a field without a declaration initializer, the first assignment in the constructor binds it to storage, written with `&` before the place: `alias = &seed;`. Each successful constructor path must establish that binding before returning. Later assignments write through the established reference.

A constructor can bind a field in separate branches. Binding for the first time inside a loop body or step is rejected, as is an assignment reached with the field bound on only some paths. Direct reads of a field before binding are errors.

A borrow of a local or value parameter is valid within the binding's activation region. A call can use that borrow if its parameter does not retain it. Returning the borrow, storing it in a heap field, or capturing it in an escaping closure is [E0452](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0452.md). A value that holds a borrow, in an enum payload, a tuple element or an array element at any depth, obeys the same rules as the borrow itself. For a borrow of a local or value parameter:

- **Allowed:** using the value in the borrow's own block or an inner one, assigning it to a binding of that block, and passing it to a named function that neither keeps nor returns it.
- **E0452:**
  - returning it, including from the function that received it as a parameter;
  - storing it in a field or a global;
  - storing it in a list element, or in an element of an array of an outer block;
  - assigning it to a binding of an outer block;
  - keeping it in the boxed payload of a [recursive enum](#recursive-enums), even within its frame;
  - capturing it in an escaping closure or a task;
  - passing it to a function that captures its `&T` parameter in a lambda, escaping or not, or keeps it in any other way: such a function retains the parameter, and a borrow of a global or of a field of a long-lived owner may be passed to it and kept;
  - passing it to a closure, a function value or a generic function that may keep or return it, even within its frame.
- **Library generics:** a generic that keeps or returns its type argument cannot be instantiated with a type that holds a borrow, even when only borrows of globals are stored. `Map<int, S>`, `IntMap<S>` and `value_or<S>` are E0452 at the program's use, as `Map<int, int[]>` is E0451. `ArrayList<S>`, `Cell.of<S>` and `Optional.map` are accepted.

A borrow of a global, a static field or a field of a long-lived owner may be kept and returned. A function returning `&T` can return a borrow of a global, static field, or field of an explicitly constructed owner. A field borrow keeps its owner reachable for collection. After explicit destruction of that owner, accessing the borrow traps with `invalid reference handle`. Reading an uninitialized referent also traps. Primitive references are unavailable as generic type arguments. See [primitive-references.nra](https://github.com/libneura/neura/blob/main/examples/types/primitive-references.nra).

### Exclusivity

A call borrows each argument written with `&` for a `&T` or `&R` parameter, a record's `let` component among them (`&p.x`, on the places a `mut` call takes, through `let` components only, E0402 otherwise), each argument of a variadic tail of `&T` elements (`rest: ...&int`), and the receiver of a [`mut` method](#records). Each borrow is the place itself for the call. Two borrows of one call conflict when they are the same place or one contains the other ([E0599](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0599.md)). The check is made at the call, between that call's own borrows, from the places as written, and it is the same for every form of call: a function, a method, an interface's or a virtual method, a generic function, a constructor, `super.init`, a static requirement called through a type parameter, an extension function (whose receiver is its first parameter), a function value or a bound method, a call through `?.`, a spawned call, and labelled arguments in parameter order.

A place as written is a path from one binding, a local, a parameter, a global, a static however it is qualified, or `instance`, through fields, components and elements. Different fields or components below one binding do not conflict. Two elements of one array or list always conflict in this revision, whatever their indices, and so do any two places inside them. A place contains another only through inline storage, its record components: what lies behind a class or list reference that it holds is not part of it (an array is never held in a component or a field, E0451, and an interface's property is not borrowed, E0524), so `both(&p, &p.c.count)` and `both(&h, &h.items[0])` are accepted, while two places behind one such reference are still compared (`add(&p.c.count, &p.c.count)`). A binding of type `&T`, or a parameter `&T` or `&R`, is a binding of its own: two borrows through it conflict, but a borrow through it and a borrow of the storage it borrows are two bindings and are not compared.

| Conflicting (E0599) | Accepted |
| --- | --- |
| `add(&n, &n)`, `add(&c.a, &c.a)`, `add(&count, &instance.count)` in a method, and `add(&c.s, &C.s)` for a static: one place | `add(&c.a, &c.b)`: two fields of one object |
| `both(&q, &q.inner)`: a record and its component | `pair(&q.inner, &q.other)`: two components of one record |
| `swap(&xs[i], &xs[j])` and `k(&xs[i].a, &xs[j].b)`: elements of one array or list | `grow(&xs[0], xs)`: the array passed by value beside its element |
| `both(&h.p, &h.p.x)`: a record held in a class field and its component | `add(&a.count, &b.count)`: two bindings, even when `a` and `b` hold one object, and `both(&h, &h.items[0])`: a record and an element of a list it holds |
| `p.take(&p)`, `h.p.take(&h.p)`, `q.inner.absorb(&q)` and `xs[0].take(&xs[1])`: a `mut` receiver and an argument that overlaps it | `q.inner.take(&q.other)`: a receiver and another component |
| `add(&n, &m, &n)` for `add(total: &int, rest: ...&int)`: a variadic tail | `bump(&c.count, c)` and `c.bump(&c.count)`: a class reference is not the storage, and a class method's receiver is not borrowed |
| `add(n, n)`: two places that the call borrows, written without `&` | `add(&g, pick())` where `pick` returns `&g`: a borrow returned by a call is not a place as written |
| | `add(&r, &n)` after `let r: &int = &n;`: a borrow through `r` and one of `n` |
| | `add_one(&n, add_one(&n, 1))`: a call in argument position, whose borrow ends before the outer call begins |

Arguments are evaluated left to right. An `&` argument evaluates its place's receivers and indices where it stands, and an element's bounds and a list's version are taken there: a class or list reference on its path is read once, there, so a call that reassigns that field or binding leaves the borrow on the object or list it held before, while a record's components are inline storage and are borrowed in place, so a call that replaces the whole record is seen through the borrow; a call in a later argument runs to its end before the outer call begins, so the outer call sees every write it made. When that later argument removes the borrowed element or appends to its list, the callee's first access through the borrow traps with the reason a for-each loop has for the same event ([Collections](Collections#iteration)).

Some places are never borrowed, so they have no rule of containment: a tuple's element and an optional's payload, even after narrowing ([E0293](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0293.md)); a local that a lambda captures, which is a copy taken when the lambda is made (E0293); a field with accessors ([E0524](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0524.md)); an element that is not a record, and `&T?` ([E0428](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0428.md)); and a component of an optional's record, even after narrowing, since a test narrows reads and a read is a copy ([E0402](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0402.md), as for an assignment to it, [E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md)). A borrow of a component or an element is held by the function that writes it, whatever holds the place, even a global: it is not returned, and a call that keeps its `&` parameter is not given one ([E0452](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0452.md)). Two places through two bindings, a borrow returned by a call, a borrow through an `&` binding beside the storage it borrows, and reads and writes through another path during the call, such as a class reference, a global or a captured borrow, are not errors: they reach one storage, and every write is seen at once through each of them. No compiler stage, tier or native code assumes that two borrows of a call are distinct, so such a program computes the same values at every tier and optimization level, and a `.nir` that passes one place to two borrows is accepted and runs the same.

Two arguments written without `&` that a call would borrow and that overlap are E0599, not [E0286](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0286.md), and `neura check --fix` leaves the call as it is: writing both marks would write the overlap. E0286 offers no fix either where the `&` it would write makes the call [E0452](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0452.md), as for a call that keeps its `&` parameter; a known limit of this revision: when lowering stops at another error first, that is not known, and the fix is offered and applied. Copy one of the places into a `let` binding, pass that, and assign it back; pass a value where the callee only reads it; and to exchange two elements, assign them together, `xs[i], xs[j] = xs[j], xs[i];`, which borrows nothing.

<!-- example: error: E0599 -->
```neura
const P = record (let x: int, let y: int);
const swap = func(a: &P, b: &P) {
    const t = a.x;
    a.x = b.x;
    b.x = t;
};
const exchange = func(xs: P[]) {
    swap(&xs[0], &xs[1]);
};
```

Section 14's two examples: two components of one record are two places, and a `mut` receiver contains its own components.

<!-- example: check -->
```neura
const P = record (let x: int, let y: int);
const swap = func(a: &int, b: &int) {
    const t = a;
    a = b;
    b = t;
};
const exchange = func() -> P {
    let p = P(1, 2);
    swap(&p.x, &p.y);
    return p;
};
```

<!-- example: error: E0599 -->
```neura
const Point = record (let x: int, let y: int) (
    export mut const translate = func(by: &int) {
        x += by;
        y += by;
    };
);
const move = func() {
    let point = Point(1, 2);
    point.translate(&point.x);
};
```

<!-- example: check -->
```neura
let Counter = class (
    export let count: int = 0;
    export let total: int = 0;
);
const add = func(total: &int, amount: &int) { total += amount; };
const settle = func(a: Counter, b: Counter) {
    add(&a.total, &a.count);
    add(&a.total, &b.total);
};
```

## Tuples

A tuple has one or more ordered elements, each with its own static type. It is
written in parentheses: the type `(T1, T2, ...)`, the value `(value1, value2,
...)`, the destructuring `let (a, b) = ...` and the pattern `(x, y)`. A tuple of
one element has a comma before `)`, `(int32,)` and `(7,)`, since `(T)` and `(e)`
are a group. `()` is not a tuple ([E0204](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0204.md)). Tuple types
may appear in bindings, fields, function signatures, type arguments, and
collection element types, where `(int32, string)[]` is an array of tuples.
Square brackets are an array's: the bracket spelling of a tuple type,
destructuring or pattern is [E0276](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0276.md), and a bracket
literal where a tuple is expected is [E0288](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0288.md), each
with the fix that writes parentheses (0.3.1).

<!-- example: check -->
```neura
const measure = func() -> (int, float) {
    return (42, 0.5);
};

let (count, weight) = measure();
const (label, _) = ("answer", count);
let pair: (string, float) = (label, weight);
let description = pair[0];
```

Destructuring evaluates its initializer once. Each name introduces a new
binding with the corresponding element type. `_` ignores an element while
preserving its evaluation. `let` creates mutable bindings and `const` creates
constant bindings. A tuple can be indexed with a zero-based integer
literal in range. The tuple's elements are immutable. A reference stored in a
tuple retains the behavior of the referenced value.

A tuple is stored inline, not allocated: its elements are a fixed run of value
words wherever it lives, in a binding, a parameter, a result, a field, a
captured variable, or an element of an array or list, and a nested tuple is
flattened into the run. A tuple of more than 64 value words is
[E0449](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0449.md). Copying a tuple copies its words, so a
reference stored in it keeps the identity of the object it names. See
[Backend](Backend#tuples-and-enums-are-words).

### Typed destructuring

A destructuring declaration can annotate its names with a tuple type:

```text
destructuring := ("let" | "const") "(" names ")" [":" tuple-type] "=" expression ";"
names         := name ("," name)* [","]
```

The annotation checks the value, and a tuple literal takes it as its
expected type. A count of types that differs from the number of names is
[E0436](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0436.md), and an annotation that is not a tuple type
is [E0437](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0437.md). The declaration is a statement in a block
or at file level; a module or class body declares its members one at a time.

Names in parentheses take a single tuple. Several names with one value each
are a [multiple declaration](CoreLanguage#multiple-declarations), `let a, b
= x, y;`, without parentheses; it can also take a single tuple apart, and
gives each name its own type, as in `let a, b: int = pair;`. The 0.3.0
spelling with parentheses, `let (a, b) = x, y;`, is
[E0224](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0224.md), whose fix writes the multiple declaration.

<!-- example: check -->
```neura
let Point = class (
    export let x: int = 0;
    export let init = func() {
    } or func(x0: int) {
        x = x0;
    };
);

let (width, height): (int, int) = (640, 480);
const origin, corner: Point = new, new(width);
let label: string, scale: float64 = "zoom", 2.0;
```

## Type overlays

A type definition can give an existing type another name. These overlays describe the role of a value without introducing a separate representation or a distinct type.

<!-- example: check -->
```neura
let Types = module (
    export let UserId = int32;
    export let DisplayName = string;
    export let default_user_id: UserId = 1;

    export let next_user_id = func(user_id: UserId) -> UserId {
        return user_id + 1;
    };
);
```

Overlays can refer to other overlays. See `examples/types/overlay.nra` for more examples.

## Classes

A class defines a type with fields and methods. Mark members `export` to expose them and use `new` to create an instance.
Inside an instance method, constructor, or field initializer, `instance` names the current receiver if no ordinary binding supplies that name.

<!-- example: check -->
```neura
let LogEntry = class (
    export let level: string = "";
    export let message: string = "";

    export let format = func() -> string {
        return "[" + level + "] " + message;
    };
);

let entry = new LogEntry();
entry.level = "INFO";
```

### Class headers

A class may have a header: a parenthesized list of components after `class` and its generics, the same grammar as a [record's](#records). Each component declares a field and a parameter of the class's one constructor, in order. The body follows the header and is optional, and `implements` stands between them.

<!-- example: check -->
```neura
let Named = interface (
    let name = func -> string;
);

export let Session = class (export id: int64, let user: string = "guest") implements Named (
    export let name = func -> string => user;
);

let Point = class (export x: int, export y: int);

let session = new Session(7);
let origin = new Point(0, 0);
```

| Rule | Detail |
| --- | --- |
| A component is a field. | `[export] [let] name: type [= default]`, preceded by tags and a documentation comment as a member is. It is `last` unless written `let`, and unexported unless written `export`, as any member is. Any other word before the name, such as `const`, `static` or `last` (`last a: int` and `export last a: int` alike), is [E0202](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0202.md). A component is not named `last`, a keyword, `init`, which is the constructor, or `instance`, which the constructor's parameter of that name would hide ([E0311](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0311.md)). |
| The header declares the one constructor. | It is exported: it can be called wherever the class can be named. It is `const` in a `const` class. A class that needs a narrower constructor writes an explicit `init` instead of a header. |
| The components are stored before the body's field initializers run. | `new` evaluates its arguments, and the defaults of the components it does not give, left to right; the constructor stores the components in order; then the field initializers of the body run, in the order they are declared. |
| A class with a header has no other `init`. | A second `init` is [E0302](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0302.md). |
| A class with a base has no header. | Its constructor is an explicit `init` that calls `super.init(...)` first ([E0202](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0202.md)). |
| A default is a literal constant. | As for a function's parameter, a default names no binding and no other component in this revision ([E0485](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0485.md)). It is evaluated at the call. |

After `class` and its generics, the first `(` group is a header exactly when it begins as a component does, with any tags, then `export` or `let` or neither, then a name, and has no `;` at its top level; otherwise it is the body. So `class ()` is an empty body, and `class (let x: int = 1)` is a header with one `let` component. A `;` inside a string, an island or a nested block is not at the top level. A body whose members all end with `;` is never read as a header. Neither is a group that begins with the `|` of a hook clause, the `static scope` of a startup block, or a word no component takes, such as `override`, `const` or the `let.` of an accessor, so an unfinished member such as `class (override let f = func => 1)` is reported as a body's missing `;`. Such words followed by a name and `:`, as in `class (const x: int)`, or a keyword followed by `:`, begin a header, whose component is reported as above.

The constructor stores the components in written order, then runs the body's field initializers in written order. A field initializer of the body may read the components and the body's fields declared before it; reading a field declared after it, using `instance` or calling a method is [E0593](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0593.md), as on any partly built instance ([Object lifecycle](ObjectLifecycle#definite-initialization)). The body of a closure an initializer creates follows the same rule, called at once or stored in a field, and a reference component is bound before the initializers run. The order differs from a class with an explicit `init`, whose field initializers run before the body of `init` ([Object lifecycle](ObjectLifecycle#construction)): a header class whose field initializers read its components has no twin with an explicit `init` and the same initializers. It is the class whose `init` stores the components and then gives each of those fields its value.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

let Range = class (export low: int, export high: int) (
    export let width: int = high - low;
);

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(new Range(3, 10).width.to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
7
```

A header is the short form for the plain case: its constructor can be called wherever the class can be named, carries no tags and calls no base constructor. A class whose constructor needs a tag, such as `.Internal`, `.Deprecated` or `.Experimental`, or that has a base writes `init`. A tag before `class` is the class's and a tag on a component is its field's, so a header has no position for its constructor's tags; and a header has no place for the base constructor's arguments.

<!-- example: check -->
```neura
let Base = class ();

let Derived = class : Base (
    export last x: int;

    .Experimental
    export let init = func(x: int) {
        super.init();
        instance.x = x;
    };
);
```

The constructor shorthand `init = func(x, y: int) => set;` is retired ([E0296](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0296.md)). `neura check --fix` writes the header in its place, or the explicit `init` with one assignment per parameter where a header would change the class: a base, a tagged constructor, a constructor that is not exported, fields in another order or with an initializer, an accessor or tag of their own, or a comment the rewrite would move. The explicit `init` keeps the constructor's tags and, in a class with a base, calls `super.init()` first. A shorthand without parameters stores nothing: the fix removes it, and the class has the constructor of a class without `init`. The fix never widens or narrows who can construct the class.

### Class inheritance

Class inheritance parallels module inheritance: put a colon and the base class after `class`.

<!-- example: check -->
```neura
let LogEntry = class (
    export let level: string = "";
    export let message: string = "";
);

let NamedEntry = class:LogEntry (
    export let name: string = "";
);
```

The derived class extends the base class's interface. A derived instance can be passed where its base type is expected, and an overridden method dispatches to the implementation for the actual instance. Declare an override with `override let` or `override const`. See [Polymorphism](Polymorphism) for interfaces and generics and [Object lifecycle](ObjectLifecycle) for construction and cleanup.

### Static members

Add `static` before `let` or `const` in a class or interface. Static fields
belong to the declaring type. Static functions and nested types do not need
an enclosing instance.

<!-- example: check -->
```neura
let Limits = class (
    export static const Max = 100;
    export static let calls: int = 0;

    export static const record = func -> int => ++calls;

    export static let Label = class (
        export let text = "limits";
    );
);

let first = Limits.record();
let label = new Limits.Label();
```

Access a static member through the class or interface name, or by its
unqualified name in scope. An instance expression can also qualify a
static field or a class's static function. The expression is evaluated once
and its result is discarded. A qualifier of an optional type `C?` is
[E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md), as for any member: write the class name. A derived class
inherits exported static members. It can hide a static field with another
field, or hide a static function with another static function that has the
same parameter types and a compatible result type. A static function does
not implement an interface's instance requirement. An interface's static
fields are constants, and its static functions belong only to that interface.

A static function needs a body. It may use the surrounding class's static
members, and needs an explicit instance to access instance members. A
generic class shares its static members across all type arguments, so they
cannot use the enclosing class's type parameters. A static field of an
optional type may omit its initializer and then starts absent; every other
static field ([E0595](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0595.md)) and every static constant
requires an initializer.

#### Static initialization

A class or interface initializes once per execution on its first active use.
Constructing a class, invoking a static function, assigning a static field,
or reading a static field with a runtime initializer or a mutable binding
are active uses. Access to an inherited static member initializes the type
that declares it. A read of a compile-time constant, a type annotation, a
type test, and a checked cast are passive. Taking a static function as a
value delays the active use until that function is invoked.

A static `const` of numeric, Boolean, or string type is a compile-time
constant when its initializer can be resolved from literals, other
compile-time static constants, and scalar expressions whose evaluation is
known to complete without a trap. Const bindings initialized by calls
follow the same first-use rule as other runtime initializers.

Initialization runs before evaluating constructor arguments. For a static
call or simple assignment, any qualifier and the arguments or right operand
are evaluated first. A compound assignment or increment initializes the
declaring type when it reads the old field value.

A class first initializes its base class. It then initializes each interface
in its inheritance tree that declares an instance method with a default
body, visiting interface parents before their children in declaration order.
An interface's own initialization leaves its parents untouched. The
declaring type then evaluates its static field initializers in source order.
Generic type applications share the initialization state of their
declaration.

On reentry, the active initializer continues without running a second time.
A read of a static field whose initializer is pending, of any type, faults
as a read of an uninitialized file global does: the run ends with `read of
an uninitialized global` (status 139). A store during reentry initializes
the field, and the field's own initializer then stores over it. A direct
forward read is [E0306](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0306.md). A static field has an
initializer unless its type is optional, `T?`, in which case it starts
absent; any other static field without one is
[E0595](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0595.md). Such a field has no initializer to wait
for, so it is never pending: it is absent from the start of its type's
initialization, and a read at any point of it gives `nil`, while one written
`= nil` has an initializer and faults when read before it has run. A trap during initialization ends the
execution.

Initialization runs on the root task, the task that runs `main`. A spawned
call that could run a static initializer is therefore not
[task-safe](#task-safe-calls): the compiler rejects it at the `spawn`. That
covers constructing a class, calling a static function, and reading or
assigning a static field of any type that has a run-time static initializer,
or that inherits one from a base class or an interface with a default
method. A type whose static fields are all compile-time constants has
nothing to initialize, so a spawned call can use it. The rule follows the
call graph and not the state of the run, so initializing the type earlier on
the root task does not make the call acceptable; pass the value the task
needs as an argument instead.

### Singletons

A `singleton` declares a class with one instance. A singleton binding
names that instance in expressions and its type in annotations. The program
initializes the instance before entry, and every alias refers to the same
state.

<!-- example: check -->
```neura
export const counter = singleton (
    let index = 0;

    export const next = func -> int => index++;
);
```

Singletons can be declared at file scope, in modules, or as static class
members. Construction of a nested singleton at startup follows its
declaration position. Reading that singleton alone is a passive use of the
enclosing class. A singleton may implement interfaces. It cannot be
subclassed, constructed with `new`, or destroyed. See
[Object lifecycle](ObjectLifecycle#singleton-lifecycle) for its
initialization rules.

### Umbrella class and nil

`class` is a type in annotation, parameter, result, and type argument positions. Every class instance can be stored in it. An interface reference can also be passed as `class`. The runtime keeps the concrete identity and dispatches methods to the instance's implementation.

<!-- example: check -->
```neura
let LogEntry = class (
    export let level: string = "";
    export let message: string = "";
);

let entry: class = new LogEntry();
let missing: LogEntry? = nil;

if (entry is LogEntry) {
    let exact = entry as LogEntry;
    exact.message = "ready";
}
```

- A class or interface type is never absent; its optional `C?` may be, and `nil` is its absent value ([Optional types](#optional-types)). An instance field without an initializer whose type is not optional is assigned by every constructor ([definite initialization](ObjectLifecycle#definite-initialization)); an optional one starts absent, and `= nil` says so.
- `==` and `!=` call `equals`, whose default compares identity, and `===` and `!==` compare references by identity ([Equality](#equality)). Use `is` to test a reference against a class or interface. A checked reference cast with `as` traps for an incompatible instance; on an optional `C?`, `is` and `as` follow [Casts and optionals](#casts-and-optionals).
- An absent `C?` has no heap allocation and tracing skips it. Its members are read through `?.`, a test or `as` ([E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md)).
- `class` supplies `equals(other: class) -> bool`, `hash_code() -> uint32`, and `to_string() -> string`. A class can override those signatures. The defaults use identity and a qualified class name with an identity number, such as `Acme.Shapes.Circle#3`. The runtime assigns that number at first use by default hashing or formatting. An equality override must agree with its hash. `other` is never absent: `a == b` with an optional operand calls `equals` only when both are present.
- The built-in value members of scalars, tuples, arrays, and lists use value semantics. Generic and aggregate value operations treat nil as a distinct value with hash zero and text `nil`. A tuple's text is written as the source writes a tuple, `(1, a)`, and `(7,)` for one element; an array's and a list's in brackets, `[1, 2]`. `typeof` and reflection name a tuple type the same way, `(int32, string)` and `(int32,)`. A direct method call on a nil class reference follows the receiver trap rule.

### Optional types

`T?` is the optional of `T`, the library's `Std.Core.Optional<T>`: it holds a `T` or is absent. `?` applies to the type directly before it, and the layers compose, so `T??` is an optional of a `T?`. A type written without `?` is never absent.

A `T` is accepted where `T?` is expected, and is wrapped in exactly one layer: in the initializer of a binding or field, an assignment, an argument, a `return` value or a result written with `=>`, an element of a collection literal, a payload or record field in a construction, and each arm of an `if` or `match` expression whose expected type is `T?`. A `T?` where `T??` is expected gains one layer, and a `D?` where `B?` is expected, with `D` a subclass of `B`, keeps its absence. A `T` is never lifted to `T??` ([E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md)). In overload selection a lift ranks below an exact match, an upcast and a contextual literal, and above packing into `any` ([Function overloads](CoreLanguage#function-overloads)).

A literal that fits a parameter's type matches it contextually, which ranks above lifting the literal into an optional parameter: below, `describe(200)` takes the `uint8` alternative, while an `int` variable, which does not fit `uint8`, is lifted into `int?`.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

const describe = func(value: uint8) -> string => "uint8 " + value.to_string()
    or func(value: int?) -> string => "int? " + (value ?? 0).to_string();

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let count: int = 200;
        console.print_line(describe(200));
        console.print_line(describe(count));
        return program.ExitCode.Ok;
    };
);
```

```text
uint8 200
int? 200
```

Inference takes a parameter's optional layer from the argument: a parameter `T?`, at any depth of its type, infers `T = C` from an argument of type `C` (which it lifts) or `C?`, and `T = C?` from a `C??`; a parameter `T` infers `T = C?` from a `C?`. `nil` gives no type. Two arguments that give `C` and `C?` give `C?`; any other two types are [E0480](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0480.md). A parameter `T??` with an argument `C` infers `T = C`, and the argument is then refused, since a lift adds one layer: write `x as C?`.

<!-- example: check -->
```neura
let Box = class ( export let size: int = 1; );
const wrap = func<T>(value: T?) -> T? => value;
const first_or = func<T>(value: T?, fallback: T) -> T => value ?? fallback;
const size = func(box: Box, maybe: Box?) -> int => first_or(maybe, box).size + (wrap(box) ?? box).size;
```

`nil` has no type of its own. In the same places, where an optional type is expected, it is that type's absent value; anywhere else it is [E0425](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0425.md).

`x == nil` and `x != nil` test an optional for absence, and `nil` there takes the type of the other operand, which must be optional. An equality operator, `==`, `!=`, `===` or `!==`, with an optional operand tests absence first: two absent operands are equal, one absent and one present are not, and only two present operands are compared, with the operator's meaning for their type. The other operand is lifted exactly as an initializer of the optional operand's type would be, by one layer: with `n: int??`, `n == five` with `five: int?` compares, and `n == 5` is [E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md), as `let n: int?? = 5;` is. So `x == nil` never calls `equals`, and `a == b` with `a: C?` calls `a.equals(b)` only when both are present.

A member of an optional is not read with `.` ([E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md)): `x?.m` reads it when `x` is present and is absent otherwise, `x ?? d` unwraps one layer or gives `d`, and postfix `x?` returns `nil` from a function whose result is optional ([Optional access and coalescing](CoreLanguage#optional-access-and-coalescing)).

<!-- example: check -->
```neura
const take = func(value: int?) -> int? => value;
let given = take(7);
let missing: string? = nil;
let items: int?[] = [1, nil, 3];
let unset = missing == nil;
```

In a `match` on an optional, `nil` is the pattern of the absent value of the outermost layer, and the variant patterns of `Optional` stay patterns for the present value. Inside a variant pattern, `nil` matches an absent payload, so a `C??` has the three cases `nil`, `Optional.Some(nil)` and `Optional.Some(Optional.Some(c))`. `nil` and `Optional.None` match the same value, and coverage treats them as one. A `nil` pattern where the matched value is never absent is [E0425](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0425.md).

<!-- example: check -->
```neura
import * from Std.Core.Optional;
let Box = class ( export let size: int = 1; );
const describe = func(box: Box??) -> int => match (box) {
    nil => 0,
    Optional.Some(nil) => 1,
    Optional.Some(Optional.Some(present)) => present.size + 1,
};
```

#### Narrowing

A read of an optional place that a test proves present has the payload type, for as long as the place cannot change. The tests are `x != nil`, `x !== nil`, `x == nil` and `x === nil` negated, `x` as a condition when it is an optional class or interface reference, and `x is T`. A test narrows through `!`, `&&` and `||`: in the first arm of an `if` statement or expression where the condition is true, in the `else` arm where it is false, in the right operand of `&&` or `||`, in a loop whose test is true, and in a `match` arm whose guard is true. A `match` arm whose pattern proves the subject present (a literal, tuple, record, variant other than `None`, or a type pattern of a type that is not optional) narrows the subject in its guard and result, and so does every arm after an unguarded `nil` (or `Optional.None`) arm, which can run only when the subject is present; a guarded `nil` arm narrows nothing after it. It also narrows in the code after an `if` whose other arm cannot complete, as `if (x == nil) { return 0; }` does. A narrowing holds across calls and `yield`, since only the function's own code can assign its bindings.

An assignment to the binding ends its narrowing, and a loop that assigns it anywhere does not keep a narrowing from before the loop. A test outside a lambda or generator does not narrow a binding it captures, and neither does a test in a `defer` call; a binding the function passes anywhere as a `&` argument is never narrowed. Inside a lambda or generator, a captured binding is the body's own copy, which nothing can assign ([E0402](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0402.md)): a test of it there narrows it there, across calls, as a test of a `last` field does, and a `last` or `const` field read through it is narrowed as through a local. That test narrows only the copy, never the enclosing function's binding.

A field is narrowed when it is `last` or `const` and is read through a path that no call can change: `instance` (or the field's bare name in a method, a constructor or the initializer of a later field), a local or a parameter of the function, or a `const` global or module member, followed by `last` or `const` fields, as `config.endpoint` with `config` a parameter and `endpoint` a `last` field, or `settings.config.endpoint` with both fields `last`. A `last` field is assigned once, so once it has been read present it stays present. An assignment to the path's root, or to a field of the same name anywhere, ends the narrowing, as does a loop that makes such an assignment. A `let` field, a `let` global, a property with an accessor and an element of a collection are never narrowed: bind the value to a local first, `const endpoint = config.endpoint;`, or, in a field initializer, to an earlier `last` field. An owner in such a field cannot be copied out ([E0461](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0461.md)): test it and unwrap it, `(holder.owner as UniquePointer<Point>).move()`. A test in a field or global initializer narrows as one in a body does.

<!-- example: check -->
```neura
let Endpoint = class ( export let port: int = 443; );
let Config = class ( export last endpoint: Endpoint? = nil; );
const port = func(config: Config) -> int {
    if (config.endpoint == nil) {
        return 0;
    }
    return config.endpoint.port;
};
```

A local, `let` or `const`, and a parameter can be assigned only by its own function's body: a closure, a nested function, a generator or a task body that captures it holds a copy and cannot assign it ([E0402](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0402.md)), and a deferred call is evaluated where it is written. So a call never ends a local's narrowing, whatever it is handed, and only an assignment does: the narrowing ends at an assignment on any path that reaches the read, including an assignment later in a loop body, which reaches the read through the next iteration, an assignment in one arm of an `if`, `match` or `select`, and one on a path that continues the loop. A `for` element or a pattern binding with the same name is a new binding and leaves the outer local as it was. A `let` field can change in any call, so it is never narrowed, even with no call in between: reading it again after the test is [E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md).

<!-- example: error: E0592 -->
```neura
let Endpoint = class ( export let port: int = 443; );
let Config = class ( export let endpoint: Endpoint? = nil; );
const port = func(config: Config) -> int {
    if (config.endpoint != nil) {
        return config.endpoint.port;
    }
    return 0;
};
```

Bind the value to a local and test the local; the local stays narrowed until it is assigned, and after an assignment it is tested again:

<!-- example: check -->
```neura
let Endpoint = class ( export let port: int = 443; );
let Config = class ( export let endpoint: Endpoint? = nil; );
const refresh = func(config: Config) {};
const port = func(config: Config) -> int {
    const endpoint = config.endpoint;
    if (endpoint != nil) {
        refresh(config);
        return endpoint.port;
    }
    return 0;
};
```

<!-- example: check -->
```neura
let Node = class (
    export let value: int = 0;
    export let next: Node? = nil;
);
const sum = func(first: Node?) -> int {
    let total = 0;
    let node = first;
    while (node != nil) {
        total += node.value;
        node = node.next;
    }
    return total;
};
```

### Casts and optionals

`e as T` and `e is T` with an optional on either side remove or add one optional layer, never two at once, and never collapse a layer. The static types of `e` and `T` choose the row; the first row that matches decides.

| `e` | `T` | Result | Traps when |
| --- | --- | --- | --- |
| `C?` | `C` | the present value | absent: `nil class reference` |
| `B?` | `D`, a subclass | the present value, cast down | absent: `nil class reference`; then a value of another class: `invalid class cast` |
| `B?` | `D?` or `A?`, a class | absent stays absent; a present value is cast | a present value of another class: `invalid class cast` |
| `C` | `B?` or `D?` | the cast, then one layer | as the cast |
| `C??` | `C?` | the outer layer removed: `Some(nil)` gives the absent `C?` | the outer layer absent: `absent optional value` |
| `V?`, any other `V` | `V` | the present value | absent: `absent optional value` |
| `T?` in a generic body | `T` | one layer, at every instantiation | absent: as the row the instantiation selects |
| `nil` | `T?` | the absent value | never |

In these rows `C`, `B` and `D` are classes or interfaces, the root `class` included: their optionals are one word. `any` is a `V`.

Any other cast through an optional layer is [E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md): `C??` to `C` (write `(e as C?) as C`), `V?` to a numeric `U` (write `(e as V) as U`), a conversion method through an optional, `C` to `C??`, and an optional to `any`, which needs `??`, a test, or an expected `any?`. `nil as C` is [E0425](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0425.md).

`e is T` is true exactly when `e as T` would not trap: `x is D` with `x: B?` is present and a `D`, `x is D?` is absent or a `D`, `o is C?` with `o: C??` is the outer layer present, and `v is V` with `v: V?` is present. `v is T` with `v: any?` and a type `T` an `any` can hold is false when `v` is absent and the test of an `any` on its value otherwise, though `v as T` is [E0493](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0493.md). On a `C??`, `o is C` is both layers present, as the pattern `c: C` is, though `o as C` is [E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md); the same holds for the inner type of any two-layer optional. A row that converts or lifts is not a test, and an optional `T` on an `e` that is never absent is [E0415](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0415.md), with the fix that removes the `?`. `if (x is v: D?)` binds `v` as a `D?`, and on `o: C??`, `if (o is v: C?)` binds `v` as a `C?` when the outer layer is present. In a `match` on an optional reference, `nil` matches its absence and a type pattern a present reference of that type.

<!-- example: check -->
```neura
let Shape = class ( export let sides: int = 0; );
let Circle = class : Shape ( export let radius: int = 1; );

const radius = func(shape: Shape?) -> int => (shape as Circle).radius;
const circle = func(shape: Shape?) -> Circle? => shape as Circle?;
const describe = func(shape: Shape?) -> string => match (shape) {
    Circle => "a circle",
    nil => "nothing",
    _ => "another shape",
};
```

### Conversions

A class converts to another type `T` by conforming to `Convertible<T>` from `Std.Core.Convertible` and declaring `convert`, an exported instance method without parameters that returns `T`. `value as T` calls it. A class may list `Convertible` once for each of several types; it is the one interface that a class may list with different type arguments. The `convert` alternatives then form one overload group, written with `or`, whose alternatives differ by their result alone, which no other overload group may do ([E0433](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0433.md)). Each alternative implements one of the conformances, and each conformance needs one ([E0504](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0504.md)). An interface that extends `Convertible<T>` may give `convert` a default, which implements the conformance for a class that declares no alternative for `T`, as any interface default does. A record conforms as a class without a base does, by specialization with no interface value: it declares its `convert` alternatives with `export const`, `as T`, a call of `convert` and a function bounded by `T: Convertible<U>` at a record argument call the record's alternative directly, and a record that lists `Convertible<T>` without an alternative for `T` is E0504. A `convert` that is a `mut` method implements no requirement ([E0274](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0274.md)), so a record converts through a `const` binding.

`T` is not the class itself, one of its bases or an interface it implements ([E0588](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0588.md)): `as` reaches those types without calling user code. A generic class whose type arguments make such a target, or make two of its conformances one, as `Box<int64>` does for `class<T> implements Convertible<T>, Convertible<int64>`, is rejected where it is instantiated ([E0588](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0588.md), [E0503](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0503.md)).

<!-- example: check -->
```neura
import { Convertible } from Std.Core.Convertible;

let Reading = class implements Convertible<int64>, Convertible<string> (
    let value: int16 = 0;

    export let init = func(initial: int16) {
        instance.value = initial;
    };

    export let convert = func -> int64 => value as int64
        or func -> string => "reading " + value.to_string();
);

const accept = func(value: int64) -> int64 => value;
const measure = func<T: Convertible<int64>>(item: T) -> int64 => item as int64;

let reading = new Reading(7);
let wide = reading as int64;
let text: string = reading.convert();
let passed = accept(reading as int64);
let bounded = measure<Reading>(reading);
```

`as` resolves statically: it uses the conformance of the source's static type, a class, an interface reference or a type parameter whose bound lists `Convertible<T>`, to exactly `T`. When there is none, the usual numeric or checked reference cast rules apply. A call of `convert` itself selects the alternative by the type expected where it stands, and is ambiguous where nothing is expected ([E0409](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0409.md)). Through a `Convertible<T>` reference, or a type parameter bounded by one, the call dispatches to the instance's alternative for `T`. An interface that extends several instances of `Convertible`, or a type parameter bounded by several, reaches one requirement for each: `as T`, and a call of `convert` where a `T` is expected, go through the instance whose argument is `T`, and a call where nothing is expected is ambiguous. `is` always tests the reference type. Converting a nil receiver traps like any other instance method call.

A value is converted only where `as T` is written. An argument, an assignment or a returned value is never converted implicitly. Among the alternatives of an overloaded function, one that takes the arguments as written wins over one that would need a conversion, whatever their ranks: `log(new Meters())` calls `log(value: any)` rather than `log(value: int64)`. A conversion gives an alternative no rank of its own: where every alternative needs one, an argument it converts ranks with one packed into `any`, so the call may be ambiguous ([E0409](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0409.md)). Only where no alternative applies without a conversion is the argument one that was converted where it was passed before 0.3.1, which is [E0584](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0584.md); its fix writes `as T`, with `T` spelled as the parameter declares it where that spelling names the type at the argument. The retired declaration `let.as T = func -> T` is [E0223](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0223.md), whose fix writes the conformance. A conversion that can fail is a method of its own that returns an optional or a result; there is no `TryConvertible`.

Optional layers are part of the target. `e as T` uses the conformance to exactly `T`: a class that conforms to both `Convertible<string>` and `Convertible<string?>` converts with the `string?` alternative in `value as string?`. Only when there is no such conformance and `T` is `U?` does `as` convert to `U` by the same rule and lift the result, so `value as string??` takes the `string?` alternative and adds one layer, and a class that conforms only to `Convertible<string>` gives `value as string?` by lifting its `string`. A conformance to `string?` does not convert to `string`: `value as string` is then [E0415](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0415.md), whose help names `as string?`. No conversion runs under an optional layer. With `k: K?` and `K` conforming to `Convertible<Base>`, `k as Base?` and `k as Base` are [E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md), as `k as string?` is, and the help unwraps first; the class row of [casts and optionals](#casts-and-optionals) applies only when the two classes are related by inheritance, and there the built-in cast is used, never a conformance. An argument for a parameter `U?` that converts to `U` only through a conformance is E0584 with the fix `as U`, after which the argument is lifted. An initializer is not converted either: `const text: string? = value` is E0403, as `const text: string = value` is.

A class inherits its base's conformances and their alternatives, and declares only the conversions it adds or replaces. An alternative whose result type a base converts to overrides that base's alternative, and the declaration is written with `override`; an alternative with a type of its own adds a conversion, for a `Convertible<T>` the class lists. `override` where no alternative replaces one, or no `override` where one does, is [E0502](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0502.md). `as` resolves by the static type to the nearest class that declares the alternative, and the call runs the most derived alternative for its result type, as any method call does. An override replaces the base's conversion and cannot call it, since `super` calls only the base constructor ([E0506](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0506.md)). A base's `convert` that implements no conformance is an ordinary method, which a derived class overrides only with the same signature.

<!-- example: check -->
```neura
import { Convertible } from Std.Core.Convertible;

let Length = class implements Convertible<int64> (
    export let convert = func -> int64 => 1;
);

let Labelled = class:Length implements Convertible<string> (
    export override let convert = func -> int64 => 2
        or func -> string => "two";
);

let item: Length = new Labelled();
let number = item as int64;
```

### Match

`match (value) { arms }` evaluates the subject once, tries the arms in written order, and evaluates only the arm it selects. A match expression uses expression arms with a common type; when no surrounding type is available, the first arm establishes the result type. A match statement uses a statement block in each arm. An arm is `pattern => result` or `pattern if guard => result`.

A pattern is one of:

| Pattern | Matches | Binds |
| --- | --- | --- |
| `_` | every value | nothing |
| a name in a payload, element or component position | every value | the name, a constant |
| `nil` | the absent value of an optional's outermost layer | nothing |
| a literal: an integer (with `-`), a character, a string, `true` or `false` | a value of the literal's type equal to it | nothing |
| `Enum.Variant`, `Enum.Variant(p, ...)`, `Enum.Variant { field: p, label }` | that variant, whose payloads match their sub-patterns | what the sub-patterns bind |
| `(p, q)`, `(p,)` | a tuple whose elements match the sub-patterns | what the sub-patterns bind |
| `Record { component: p, label }`, `Record(p, q)` | a record whose components match the sub-patterns; the braced form names the components it tests, the positional form lists all of them in the order of the header | what the sub-patterns bind |
| `record { field: p, label }` | an [anonymous record](#anonymous-records) whose named fields match the sub-patterns; only the braced form, since its fields have no written order | what the sub-patterns bind |
| `name: Type` | a value of type `Type`, the subject's own type or a type derived from it | `name`, a constant of type `Type` |
| `Type`, `_: Type` | a value of type `Type` | nothing |

A whole pattern that is a name names a variant of the matched enum, or else a type; a name that is neither is [E0412](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0412.md), and a name of one of the enum's variants is the variant even where a type has that name. A variant is written with its enum, `Light.Red`: on an enum subject an unqualified variant name is E0412 with the help to qualify it, also when a class or another declaration has that name, because a type of that name does not win on an enum subject. In a payload, element or component position a single unqualified name binds, and a name that names a visible type is [E0499](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0499.md): write `_: T` to test the type or `n: T` to bind it. A name is bound at most once in a pattern ([E0301](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0301.md)). Pattern bindings are constant and visible only in their arm. A variant's payload pattern specifies each field, using `_` to ignore one, and named payloads allow `field: pattern` and the shorthand `field`.

A record pattern names the components of the record wherever the record is declared: in the same file before or after the `match`, in another file, in a prebuilt module, or in the standard library. Each component is read as `value.component` is, so its tags apply. Outside the library of a record with an [`.Internal`](Tags#internal) component, a pattern matches that component only with `_` in its position of the positional form, or leaves it out of the braced form: a binding, a literal or another pattern in its position, and its name in a braced pattern, `component: _` included, are [E0911](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0911.md), as reading it there is. There, E0410 shows a value that no arm covers in the positional form, such as `'Account(1, _)'`.

A literal pattern compares with the built-in equality of its type: an integer by its value, a character by its code point (`'b'`, `'\u{62}'` and `'\x62'` are one pattern), a string by its bytes, a Boolean. No `equals`, `==` of a class, or other user code takes part, and a literal of another kind than the value's, such as an integer on a string, is [E0490](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0490.md). The literal takes the type of the value it matches, as an initializer takes its declared type, so a literal out of that type's range is [E0424](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0424.md) and a literal whose suffix names another type is [E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md): `10u32` on an `int8` is a type error, as `let x: int8 = 10u32;` is. A floating-point literal is not a pattern, since IEEE equality makes `0.0` match `-0.0` and no literal is NaN; range patterns (`1..5`), or-patterns (`p | q`), rest patterns and a binding of a whole pattern (`name @ p`) are not patterns of 0.3.1. A floating-point literal, a range and a rest element are [E0231](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0231.md); bind the value and test it in a guard.

On an optional, `nil` matches the absent value of the outermost layer, and every other pattern of the payload's type matches a present value whose payload it matches: a literal, a variant of the payload's enum, a tuple, a record, or a type pattern. `Optional.Some(p)` and `Optional.None` stay patterns. Details are in [Optional types](#optional-types).

A type pattern tests the type of the value as `x is T` does, without converting it, and runs no initializer or getter: a class or interface pattern matches a live reference of that type or a type derived from it, a scalar or string pattern matches a value of exactly that type (`int32` never matches an `int64`), and on [`any`](#the-type-any) a pattern matches what the `any` holds. A `name: D?` pattern on a `C?` matches an absent value or a `D`, as `x is D?` does, and binds a `D?`. On a two-layer `P??`, a `name: P?` or `_: P?` pattern is the payload's own type: it matches when the outer layer is present and binds the `P?`, which may itself be absent, as `name: T` on a `T?` does; `nil` matches the absent outer layer. On an `any?`, `nil` matches absence and an optional type pattern is E0490; a `nil` pattern on a value of a type that is not optional, `any` included, is [E0425](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0425.md), since such a value is never absent. On a value of a type parameter's type `T`, `x: T` matches every value; any other type pattern needs a class bound or `as any` ([E0411](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0411.md)). A pattern that the value's type can never match is [E0490](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0490.md).

**Order.** The subject is evaluated once, into a constant. The arms are tried in written order. Within an arm, its tests run and its names are bound in written order, payloads, elements and components each projected or read for that arm; a record component is read as `value.component` is read anywhere. The guard is a `bool` expression that runs after the whole pattern has matched and bound, and sees those bindings; when it is false the next arm is tried, with the guard's effects kept. In an arm after an unguarded `nil` arm, and in an arm whose pattern proves the subject present, a subject that is a stable name (a narrowable binding or field, as [Narrowing](#narrowing) lists them) reads as its payload type; any other subject keeps its optional type there ([E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md)). An optional type arm, `name: P?` on a `P??`, proves the subject present only when the subject is a parameter or a binding with a written type; on a subject whose type is inferred it narrows nothing. A `name: T` arm binds `name` as before, a constant that a nil test in the guard or the arm narrows as it narrows a `const`; so does the binding of `x is y: T`.

**Coverage.** The unguarded arms must cover every value the subject's type allows, and an arm that the unguarded arms before it already cover is [E0491](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0491.md), labelled with the arm that covers it; when the arm is a plain fallback, its fix removes it. A plain fallback is an unguarded `_` arm whose result is a literal (a negated number included), `nil`, a name or a member chain from one of those such as `Color.Red` (a call anywhere in the chain is not plain), or whose block is empty or holds exactly one statement: a `return` with no value or with such a value, a `break` or a `continue`. Any other statement, a second statement or a comment inside the arm makes it not plain. The fix removes the arm with its comma (the comma before it when it is the last arm and has none) and, when the arm is alone on its line, the whole line with a line comment that ends it. It is safe because the arm never runs: the arms before it cover every value, so removing it changes no behavior. An arm with a call or more is left for the programmer, since its text may be meant to run elsewhere. A guarded arm covers nothing. Enums, `bool` and optionals have a known set of values: every variant, `true` and `false`, `nil` and every present value. A tuple or record is covered when every combination of its parts is. Integers, characters and strings are never listed in full, except an 8-bit integer type whose 256 values each have an arm, so a match on them ends with `_` or a binding. A type pattern covers every value when its type is the value's static type or a base of it, on a class, an interface, `class`, `any` or a type parameter alike; one of a type derived from the value's type covers only that part, which never makes a match exhaustive, since a class that is open today may gain subclasses. So a `C?` needs `nil` (or `_`) besides a `c: C` arm, and a `_` after `c: C` on a `C` is unreachable. A match that does not cover every value is [E0410](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0410.md), which shows one value that no arm covers as a pattern, or, when only a type pattern could cover it, names the type.

A match whose last arm tests its value is exhaustive by its patterns. If an artifact nevertheless brings it a value that no arm matches, which a program checked by the compiler cannot do, it traps with the message `no match arm matches the value` instead of running an arm.

<!-- example: check -->
```neura
let Shape = class ( export let sides: int = 0; );
let Circle = class : Shape ( export let radius: int = 1; );
const Light = enum (Red, Yellow, Green);
const Tree = enum (Leaf(int), Node(Tree, Tree));
const Point = record (x: int, y: int);

const leftmost = func(tree: Tree) -> int => match (tree) {
    Tree.Leaf(value) => value,
    Tree.Node(Tree.Leaf(value), _) if value >= 0 => value,
    Tree.Node(left, _) => leftmost(left),
};

const pair = func(a: Light, b: Light) -> int => match (a, b) {
    (Light.Red, _) => 1,
    (_, Light.Red) => 2,
    _ => 3,
};

const describe = func(value: int, text: string, on: bool) -> int => match (value, text, on) {
    (0, "", _) => 0,
    (-1, _, true) => 1,
    (_, "stop", false) => 2,
    _ => 3,
};

const size = func(shape: Shape?) -> int => match (shape) {
    nil => 0,
    circle: Circle if circle.radius > 4 => 2,
    Circle => 1,
    other: Shape => other.sides,
};

const origin = func(point: Point) -> bool => match (point) {
    Point { x: 0, y: 0 } => true,
    Point(_, _) => false,
};
```

A match whose arms all name variants with one level of bindings and no guard keeps the lowering and the errors of 0.2. `match.is (subject)`, the type match of 0.3.0, is retired ([E0299](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0299.md)); its fix writes `match (subject)`, and each of its arms (`_`, `nil`, `name: Type`, `Type`, guards) keeps its meaning there.

### Narrowing

`if (x is y: T)` tests `x` as `x is T` does and, where the test succeeded, binds `y`, a constant of type `T` made by the checked refinement of `x`, as the arm `y: T` of a `match` binds it ([design](https://github.com/libneura/neura/blob/main/docs/design/Expressions030.md#narrowing), implemented, proposed). A narrowing is allowed as the whole condition of an `if` (an `else if` included) or as a top-level operand of the `&&` chain that is the whole condition; anywhere else, including inside parentheses, under `!`, as an operand of `||`, and in loop conditions, it is [E0265](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0265.md), and `x is y` followed by `:` keeps its meaning elsewhere, as in the specification of an interpolated string's hole, `$"{x is T:>8}"`. The subject is evaluated once when its conjunct is reached, conjuncts run left to right and stop at the first false one, and the subject types and rejections are those of a type pattern in `match`. `y` is visible in the later conjuncts and in the true branch, not in `else` or after the `if`; it may hide an outer name, the subject included. Assigning `x` in the branch does not change `y`.

`if (x !is y: T) A else B` binds `y` in `B`, and, when `A` cannot complete normally (it ends every path with `return`, `break`, `continue` or a trap), also for the rest of the enclosing block, which makes a guard clause. `!is` with a binding is allowed only as the whole condition ([E0266](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0266.md)). A narrowing `if` builds the same program as the `match` it stands for: `if (x is y: T && rest) A else B` as `match (x) { y: T if rest => A, _ => B }`, where `T` is narrower than the type of `x`. Where `T` is the type of `x` itself, the test always succeeds: the `if` form is accepted, binds `y` and never runs `B`, which is how generic code over a type parameter reads when it is instantiated with the subject's own type, while the `match` form is [E0491](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0491.md) because its `_` arm is unreachable. `if (x !is y: T)` with the own type is accepted too, and its guard-clause binding holds after it.

<!-- example: check -->
```neura
let Shape = class ( export let sides: int = 0; );
let Circle = class : Shape ( export let radius: int = 1; );

const describe = func(shape: Shape) -> string {
    if (shape is circle: Circle && circle.radius > 0) {
        return "circle of radius " + circle.radius.to_string();
    }
    return "a shape";
};

const radius = func(shape: Shape) -> int {
    if (shape !is circle: Circle) {
        return 0;
    }
    return circle.radius;
};
```

### The type of a value at run time

`typeof(value)` gives a `Std.Reflect.Core.TypeInfo` describing the class of the object a class or interface reference holds (`Circle` for a `Circle` held as `Shape`; an optional, such as `Shape?`, is described by its static type), the type of the value an `any` holds, and the static type of every other value; `typeof(Type)` describes a type. See [typeof](CoreLanguage#typeof) (implemented, proposed).

### Accessors

An exported instance field can have a getter and a setter. Each is an accessor clause written after the field's `;`, indented under the field. Code outside the class still reads and writes the field as a member: `my_data.data` calls the getter and `my_data.data = text` calls the setter. There is no call syntax and no visible accessor method.

<!-- example: check -->
```neura
import Std.Core.Failure as failure;

let MyData = class (
    export let data: string = "";
        | set: data = value;
        | get: data;

    export let code = "XY729H08";
        | get: code;

    export let non_zero = 18000;
        | get: non_zero;
        | set: {
            if (value == 0) {
                failure.trap("non_zero must not be zero");
            }
            non_zero = value;
        };
);

let my_data = new MyData();
my_data.data = "payload";
let my_var = my_data.data;
my_data.non_zero += 1;
```

```text
field     = "export" ("let" | "const" | "last") name [":" type] ["=" expression] ";" { accessor }
accessor  = "|" "get" ":" (expression | block) ";"
          | "|" "set" ":" (simple-statement | block) ";"
```

- `get`, `set`, and `value` are contextual. They have this meaning only in an accessor clause and stay ordinary identifiers everywhere else.
- A field has at most one `get` and one `set` clause, in either order. Every clause ends with `;`, including one whose body is a block: `| set: { ... };`.
- A getter's expression has the field's type. A block getter returns a value of that type on every path or traps.
- In a setter, `value` names the incoming value, which has the field's type. The body is one simple statement, such as an assignment or a call, or a block. A setter that never assigns its field is accepted with the warning `setter-never-stores` ([W0005](https://github.com/libneura/neura/blob/main/docs/diagnostics/W0005.md)), which `.Allow` and `.Deny` on the field or an enclosing declaration control ([Tags](Tags#allow-and-deny)).
- A setter rejects a value with a trap such as `Std.Core.Failure.trap` ([Errors](Errors)). The trap ends the run.

**Inside and outside the class.** Within the declaring class (its methods, constructors, field initializers, the accessor bodies, and closures in them), a bare field name and `instance.data` name the field's storage. That is why `data = value` in a setter stores the value instead of calling the setter again, and why a constructor can write `instance.data = data`. Every other access calls the accessors:

- an explicit receiver other than `instance`, such as `other.data`, even inside the declaring class;
- all code outside the class;
- a subclass, including its bare name of the inherited field.

A field with only `get` is read-only outside its class: assigning it there, or updating it with a compound assignment, `++`, or `--`, is error `E0510`. A field with only `set` is write-only outside its class: reading or updating it there is error `E0515`. Inside the declaring class, an access whose accessor is missing uses the storage. A field without accessors behaves as before.

**Evaluation order.** `object.field = expression` evaluates the receiver, then the expression, then calls the setter. A compound assignment such as `object.field += expression`, and `++` and `--` in prefix or postfix form, evaluate the receiver once, call the getter, evaluate any right operand, compute the new value with the field's type, and call the setter. Checked arithmetic traps before the setter runs. A postfix update yields the getter's value and a prefix update the new value, as for any variable ([Numbers](Numbers)). In a chain such as `holder.counter.count = 5`, `holder.counter` is a read through its getter and `count` is then set on the result.

**Places.** A primitive reference cannot alias a field that is reached through its accessors. Passing `my_data.non_zero` to an `&int` parameter, or binding it to a reference, is error `E0524`. Copy the value into a local, pass the local, and assign the result back.

**Limits in this release.** An unmarked accessor resolves statically to the declaring class: it is not virtual and cannot be overridden, and a subclass cannot redeclare the field. An interface requires a property with bodyless clauses ([Interface properties](Polymorphism#interface-properties)), which a field, with or without accessors, satisfies. Accessors are allowed only on exported instance fields (`E0516`, `E0517`, `E0518`, `E0519`). A `const` or `last` field can have a getter but not a setter (`E0521`). A field named `value` cannot have a setter (`E0522`). A primitive reference field cannot have accessors (`E0523`). Calling an accessor through a nil reference traps like any instance method. A getter or setter call is an ordinary method call to the [task-safety](#task-safe-calls) analysis and the optimizer. In NeuraIR the clauses are the hidden methods `$get_<field>` and `$set_<field>`, linked from the field by the [1.10 attributes](NirFormat#revision-110-symbol-attributes-and-deferred-initialization) `accessor.get`, `accessor.set`, and `accessor.of`, so a program that imports the class from a `.nir` file uses the same accessors. See [accessors.nra](https://github.com/libneura/neura/blob/main/examples/types/accessors.nra).

### Class hooks

A class has no hook clauses. Class hooks (`| get:` and `| set:` written after a class's `(`, before its first member) were removed in 0.3.1: a rule that ran on every read and store of a reference made each such read a call, gave references a second word and forced a policy onto `nil`, while the cases it served have direct forms. A `|` clause at the head of a class, interface, module, enum or anonymous class body is [E0295](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0295.md). A `|` clause after a member's `;` is still an [accessor](#accessors) of that member.

Write instead:

- for a hook that rejected nil, a reference of a non-optional class type, which is never absent ([Optional types](#optional-types));
- for a hook that checked or replaced a reference, a call of that code where the value is read or stored, or a field with [accessors](#accessors).

Images built by 0.3.0 that use class hooks still run ([NVR](NVR#class-hooks-18)).

### Anonymous records

`record (x: int, y: int)` written where a type is expected is an anonymous record type, and `record { x: 1, y: 2 }` is a value of it. It is a [record](#records) without a name: a value stored in its words wherever it is held, compared field by field with `==`, copied with `with`, never `nil` (its optional is `record (x: int)?`).

```text
anonymous-record-type  := "record" "(" field ("," field)* [","] ")"
field                  := tag* name ":" type
anonymous-record-value := "record" "{" name ":" expression ("," name ":" expression)* [","] "}"
```

<!-- example: check -->
```neura
const point = func(x: int, y: int) -> record (x: int, y: int) => record { y: y, x: x };

const total = func(p: record (y: int, x: int)) -> int => p.x + p.y;

const moved = func() -> int {
    let p = point(1, 2);
    let q = with(p) { x: 10 };
    return total(q);
};
```

**Identity.** An anonymous record type is the set of its fields, each a name and a type: two anonymous record types with the same fields are one type, whatever order the fields are written in, in every module and in the prebuilt modules a program links. Above, `record (x: int, y: int)` and `record (y: int, x: int)` are one type. A named record is a different type from the anonymous record with the same components. The fields' canonical order is by name; it is the order of the record's components, so `to_string`, `hash_code`, `equals` and reflection visit the fields in it.

**Values.** A value lists every field once, `name: value`, in any order. The values are evaluated in the order they are written. Its type is the anonymous record type of the values' types; where the value is expected to have an anonymous record type with the same field names, each value takes its field's type as its expected type, so `let wide: record (n: int64) = record { n: 1 };` holds an `int64`. A field may have any type a record component may have: not a reference type such as `&int` ([E0571](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0571.md)), and an array only as far as an array may be stored ([E0451](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0451.md)). A field's type may use a type parameter of the enclosing generic declaration: `record (item: T)`.

**Patterns.** `record { x: 0, y }` in a `match` arm matches an anonymous record whose field `x` is 0 and binds `y`; it names only fields of the subject's type ([E0427](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0427.md)), and on a value that is no anonymous record it is [E0490](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0490.md). A generic record's bare name, `Box(v, n)`, matches each of its instances.

**Fields.** Every field is `last`: an anonymous record has no `let` field and no default value ([E0570](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0570.md)); `with(p) { x: 3 }` is the copy with a field replaced. A field is never named `init`, `deinit`, `equals`, `hash_code`, `to_string` or `instance`, an anonymous record needs at least one field, and a field is written once ([E0303](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0303.md)). A field may carry a documentation tag, such as `.Note("...")`, which is kept nowhere. Any other tag on a field is [E0570](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0570.md): every anonymous record with the same fields is one type, so a field keeps no tag of one occurrence, and a tag that reflection or a codec reads needs a named record.

**Names.** An anonymous record type's text is its type syntax with the fields in canonical order and each type spelled as `typeof` spells it, such as `record (x: int32, y: int32)`, the same in every build. Diagnostics and `typeof` name the type by it, and so does the default `to_string`, as it names a named record: `record (x: int32, y: int32)(x: 1, y: 2)`.

**Separate compilation.** Each set of field names has one generic record, declared in a generated file of its own named after the names ([NeuraIR format](NirFormat#anonymous-records)); an anonymous record type is its instance at the fields' types. Every module that writes those field names declares the same file, and linking pairs it like any file two artifacts share.

The anonymous class, a class body written where a type is expected, is retired ([E0298](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0298.md)). Its fix writes an anonymous record for a body of exported `let` fields; any other body becomes a named class.

### Records

*Status: implemented. Records became value types in 0.3.1; see [language status](Status).*

A record is a nominal value type declared by its components: `const User = record (id: int64, name: string);`. It is stored in its words wherever it is held, as a tuple of its components is, and copying it copies those words. It is never `nil` and never allocated.

```text
record    := "record" [generics] "(" component ("," component)* [","] ")"
             ["implements" type ("," type)*] ["(" member* ")"]
component := tag* ["let"] name ":" type ["=" expression]
```

`record` is a contextual word. It begins a record only as the first token of the initializer of a `let` or `const` declaration without a type annotation, when `<`, `implements`, or `(` followed by any tags and then a name and `:`, follows it; elsewhere `record` is a [reserved word](CoreLanguage#reserved-words) that names only a member, so `names.record("B")` keeps its meaning.

The header is the record's one constructor. Each component becomes an exported field and a parameter, in order, and may have a default. A record is constructed by calling it by name, with the arguments in order, by [name](CoreLanguage#named-arguments), or left to their defaults: `User(7, "Ada")`, `User(name: "Ada", id: 7)`. `new` before a record is [E0585](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0585.md), which `neura check --fix` removes. A generic record takes its type arguments where it is constructed, or from the expected type: `Box<int?>(nil)`.

The optional body after the header holds methods and static members. A record has no other instance fields: its components are its fields ([E0570](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0570.md)). A component is `last` unless written `let`; a `last` component is never assigned after construction. A record cannot be extended ([E0503](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0503.md)) and cannot be destroyed ([E0514](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0514.md)).

**Changing a record in place.** A `let` component is assigned through a writable place: `p.x = 1.0`, `p.x += d`, `p.x++` and `p.start.x = 0.0` on a `let` local, a parameter, a `let` global or static, a `let` field of a class instance, or an array or list element, `xs[i].x = 1.0`. Every component on the path is `let`. Through a `const` or `last` binding or field, a captured binding, a field with accessors, a call's result or another value that is not a place, and through a `last` component, it is [E0402](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0402.md). The store writes the whole record back into its place: the place's receivers and indices are evaluated once, left to right, then the value, then the place's other components are read and the record is stored, with nothing evaluated between. So `h.p.x = f()` keeps a write that `f` makes to `h.p.y`, and `xs[i].x = g()` traps at the store when `g` removes element `i`. A compound assignment reads the old component before its right operand, as for any place. A list's version is unchanged.

A method receives a copy of its record, taken at the call, and cannot assign its components. A method written `mut`, `export mut const translate = func(dx: float64) { x += dx; };`, receives the caller's place instead, borrowed for the call: its writes reach the place at once, and a read of the place through another path during the call, such as a class reference to the object that holds it, sees them. A `mut` method is called on a writable place: a `let` local, parameter, global or static, a `let` field of a class instance, an element of an array or a list, a record's component reached through `let` components of a writable place, an `&R` parameter, or `instance` and its components in another `mut` method; on anything else it is E0402. A generic record has `mut` methods too. A `mut` method cannot assign `instance` as a whole, cannot be a generator ([E0477](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0477.md)), does not take labelled arguments out of order ([E0484](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0484.md)), and does not implement an interface's requirement, since an interface has no `mut` requirement in this release ([E0274](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0274.md)). A lambda in a `mut` method does not use `instance`, its components or its methods: copy what it needs into a local first, `const s = scale;` ([E0452](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0452.md)).

A parameter `p: &R` borrows a record in the same way, written `&place` at the call, on the same places as a `mut` call; in a `mut` method, `&instance` passes on the caller's place that the method borrows. Through a borrow a function assigns the record's `let` components; the owner of the place replaces the record, so assigning `p` as a whole is E0402, and so is `x = v` through `x: &T` in generic code at an instance whose `T` is a record. A borrow of an element is the element in place: the borrow records the list and the index, and the index is checked against the bounds when the borrow is taken. While it lasts, the callee may read and assign the list's elements, but after an append or a removal through any path, the next access through the borrow traps with the reason a for-each loop has for the same event ([Collections](Collections#iteration)). An array cannot change length, so an array element's borrow needs no further check. A borrow of a component is the component of its record's place, of any type that `&` takes: `swap(&p.x, &p.y)` borrows two `int` components of `p` ([Exclusivity](#exclusivity)). `&` takes a primitive or a record: an element of another type is [E0428](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0428.md), and `&R` is the type of a parameter only, never of a field, a binding or a result (E0428). A lambda, a `new func` or a nested function does not capture an `&R` parameter, even one it only calls within the borrow's call (E0428): copy the record into a local first, or give the lambda an `&R` parameter of its own. A bound method value takes a copy of the record, and a spawned call is not given a borrow ([E0602](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0602.md)).

Two borrows of one call conflict when they name the same place or one inside the other ([E0599](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0599.md)), for records and primitive references alike; [Exclusivity](#exclusivity) gives the rule. In a `mut` method, `&instance` overlaps `&instance.c`, `&c` and the receiver of a `mut` call on `instance`.

A component holds any value but a primitive reference such as `&int` ([E0571](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0571.md)): a number, a `char`, a string, a tuple, an enum, `T?`, another record, a list or an array, or a class or interface reference. A record that holds itself inline, through its components, tuples, other records or `T?`, has no finite size and is [E0448](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0448.md), reported at the declaration of the record that holds itself: a generic record whose own declaration holds itself, as `R<T>` holding `R<T>?` or `R<(T, T)>?`, is refused whatever its type arguments and whether or not it is used, and a cycle that a type argument closes, `Box<Node>` holding `Node?`, is refused at the record that writes that argument; link it through a list, a class, or an enum, whose recursive payload is boxed. A record of more than 64 value words is [E0449](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0449.md). Neither is ever boxed to fit.

A record implements interfaces, written after its components, with its own methods. It gets the default methods of its interfaces as a class does, the most specific default of a name replacing its ancestor's and the record's own method replacing a default, each as a copy whose receiver is the record: a default may call members on its receiver, but one that uses the receiver as a value of the interface, by returning it, passing it on or capturing it in a lambda, is [E0596](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0596.md) where the record calls it, labelled at the use of the receiver, at the call and, for a call in generic code, where that code is instantiated. A default that nothing calls on a record is not checked. A default whose lambda calls a member of its receiver is refused on a record in this release. An interface it implements is a bound that a type parameter can take, and generic code bound by it calls the record's own method or its copy of the default. A record is not converted to `class`, a class or an interface ([E0596](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0596.md)), and `any` does not hold one ([E0492](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0492.md)).

Every record has three value members, which it does not declare and which cannot be redeclared:

| Member | Result |
| --- | --- |
| `equals(other: R) -> bool` | The components compared in declaration order, each with its own `equals`: a float by its bit pattern, so every NaN equals itself and `0.0` differs from `-0.0`; a class component with its `equals`; an absent optional equals only an absent one. |
| `hash_code() -> uint32` | Start with 1; for each component in declaration order, 31 times the hash plus the component's hash, wrapping. |
| `to_string() -> string` | The qualified name, `(`, each component as `name: text` separated by `, `, `)`, such as `App.User(id: 7, name: Ada)`. |

`==` and `!=` compare the components, each as `==` compares its type: a float by IEEE 754, so `0.0 == -0.0` and NaN is unequal to itself; a class or interface component with its `equals`, as `==` on the reference does; an optional by its absence first. A character component compares by code point, as a character does. `==` on a record with a list, array, `any` or function component is [E0413](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0413.md), the same four parts a tuple's `==` refuses (list equality is not decided, [Status](Status)): `equals` and `hash_code` compare and hash such a record unless it holds a function or `any`. A type-parameter component compares as its argument does. A record has no identity, so `===` and `!==` on a record or an optional record are [E0597](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0597.md). Generic code compares a type parameter with `.equals()`, records included, so a record works as a map key, in a set, and in the search of a list. The text and hash use no identity number and no image-local name, so they are the same in every build and without the `NAME` and `SMAP` sections.

<!-- example: check -->
```neura
const Point = record (x: int, y: int = 0);
const Path = record (start: Point, end: Point, label: string) (
    export const length_squared = func() -> int {
        const dx = end.x - start.x;
        const dy = end.y - start.y;
        return dx * dx + dy * dy;
    };
);

let a = Path(Point(1, 2), Point(4, 6), "diagonal");
let b = Path(label: "diagonal", start: Point(1, 2), end: Point(4, 6));
let same = a == b;
let text = a.to_string();
let size = a.length_squared();
```

`same` is true, and `size` is 25.

#### Copy construction

`with(source) { field: value, ... }` copies a record with some components replaced. Its type is the type of `source`, which must be a record type ([E0572](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0572.md)); the form is never target-typed. Each replacement names a component of that record once ([E0305](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0305.md), [E0303](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0303.md)) with a value assignable to it ([E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md)). The braces are required and may be empty: `with(user) { }` is a copy of `user`. `with` is a reserved word: before `(` or a name it always begins a copy, and it names only a member. The spelling with `new`, `new with(source) { ... }`, is retired: it is [E0283](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0283.md), and `neura check --fix` removes `new`.

The source is evaluated once, then the replacements in written order; the components without a replacement are read from the source, and the record is constructed from the values in declaration order.

<!-- example: check -->
```neura
const User = record (id: int64, name: string, active: bool);
let user = User(7, "Ada", true);
let renamed = with(user) { name: "Grace" };
let unchanged = with(user) { };
```

## Enums

An enum declares a closed set of named variants. Variants are written qualified by the enum's name.

<!-- example: check -->
```neura
export const Light = enum (Red, Yellow, Green);

const next = func(current: Light) -> Light {
    if (current == Light.Red) {
        return Light.Green;
    }
    return Light.Red;
};
```

An enum can annotate bindings, fields, parameters, results, collection elements, and type arguments. Its variant names are visible wherever the enum is visible. Each enum declares at least one variant, and names are unique. An entirely fieldless enum supports `==` and `!=`. The checked conversion `variant as T` converts one of its values to its zero-based declaration ordinal in integer type `T`. `Std.Program.ExitCode.Ok` is the entry function's status 0.

Generic enums declare parameters after `enum`. Qualify a value constructor with an explicit instance, such as `Optional<int>.Some(4)` or `Optional<int>.None`. Patterns such as `Optional.Some(value)` get their payload types from the subject. A type overlay for a concrete instance can also qualify constructors and patterns.

<!-- example: check -->
```neura
const Optional = enum<T> (None, Some(T));
let IntOptional = Optional<int>;
let value: IntOptional = IntOptional.Some(4);
```

The library's `Optional<T>`, written `T?`, prints the shortest text that denotes its value: `nil` when it is absent, its payload's text when it is present, and its payload's text inside `Some(...)` when the payload is itself an optional that is absent at its innermost layer. So an `int??` prints `nil`, `Some(nil)` or `7`, and a `Node???` prints `nil`, `Some(nil)`, `Some(Some(nil))` or `Node(value: 7)`. The rule holds for `to_string`, an interpolated hole, `Optional.to_string`, and the derived text of a record, tuple or enum that holds an optional; the variant names stay the patterns and constructors. `typeof` names the type as it is written, such as `int32?` or `Node??`, and so does the type's reflection descriptor, which is distinct from its payload's. Its `hash_code`, reached through a type parameter or as an element of a tuple, array or list, is 0 when it is absent and its payload's `hash_code()` when it is present, so `nil`, `Some(nil)` and every absent layer hash to 0.

An enum can mix unit variants, positional payloads, and named payloads. A
constructor evaluates its fields in written order, even when named arguments
are reordered. The payload belongs to the selected variant and is read through
a match. `==` compares two values of an enum with payloads by variant and then
payload by payload ([Equality](#equality)); such an enum has no numeric cast.

A payload may hold the enum itself, directly or through tuples and other
enums, so a tree needs no link class:

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

const Tree = enum (Empty, Leaf(int), Branch { left: Tree, right: Tree });

const sum = func(tree: Tree) -> int => match (tree) {
    Tree.Empty => 0,
    Tree.Leaf(value) => value,
    Tree.Branch { left, right } => sum(left) + sum(right),
};

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let tree = Tree.Branch { right: Tree.Leaf(2), left: Tree.Branch { left: Tree.Leaf(1), right: Tree.Empty } };
        console.print_line(sum(tree).to_string());
        console.print_line(tree.to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
3
Branch{left: Branch{left: Leaf(1), right: Empty}, right: Leaf(2)}
```

A payload enum is stored inline, as a tuple is: a value is a `uint32` tag
and the words of its payloads, wherever it lives, and copying it copies those
words. A payload that holds its own enum, such as `left` and `right` above,
is boxed instead ([Recursive enums](#recursive-enums)). An enum's payload
words are shared among its variants by type, a boxed payload counting as one
word, and an enum of more than 64 value words is
[E0449](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0449.md). See
[Backend](Backend#tuples-and-enums-are-words).

A `match` selects a variant and reads its payload, and its arms must cover every variant ([Match](#match)).

### Recursive enums

A payload whose type holds its own enum by value, directly or through tuples
and other enums, is *boxed*: the enum keeps one word for it, a reference to a
heap object that holds the payload's words. In `Tree` above, `left` and
`right` are boxed and `Leaf`'s `int` stays inline. In `A = enum (Stop, X(B))`
with `B = enum (Y(A), Z(int))`, the payloads of `X` and `Y` are both boxed,
and in `Expression = enum (Number(int), Sum((Expression, Expression)))` the
tuple of `Sum` is one box. Every other payload stays inline. The compiler
decides after generic code is specialized, so `Optional<Tree>` inside `Tree`
is decided for that instance, and the choice depends only on the types, not
on the order of the declarations or files. Before 0.3.1 such an enum was
[E0448](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0448.md).

A box is written once, while its value is built, and never again, so a
recursive enum keeps value semantics. Copying, passing, returning or storing a
value copies its words and shares its boxes, and no operation can tell: an
enum with payloads has no identity, and `==`, `.equals()`, `hash_code` and
`to_string` read through the boxes, giving the results of the same value
stored inline. A constructor evaluates its payloads in written order and then
allocates one box for each boxed payload, which `--max-heap-cells` counts as
it counts any allocation. Matching on a boxed payload reads its box.

Building, matching and copying a value take the same steps at any depth, and
a loop over a long chain of values adds no frames. The generated `equals`,
`hash_code` and `to_string` follow a variant's last payload, when it has the
enum's own type, with a loop: a list such as `Cons(int, Ints)` of any length
costs them no frames, and the results are those of following it by recursion.
A function that recurses over the value, including those members through any
other payload of the enum's type (the first payload of `Node(Tree, Tree)`),
adds frames for each level it visits, so a value deeper than the frame limit
(`--max-frames`, 10,000 by default) ends in the frame-limit trap, the same one
in every tier.

Reflection sees a boxed payload as one reference word of the variant's layout,
and the payload's descriptor names the enum itself. `Std.Reflect.Dynamic.Variant`
reads, builds and encodes a recursive value through its boxes as a program
does, but its walk recurses for every level, so encoding a value deeper than
the frame limit with `Std.Reflect.Codec.JsonBridge` ends in the frame-limit
trap.

A box is heap storage, so a boxed payload cannot keep an array, a global one
included: that is [E0451](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0451.md) at the construction, as for
a class field. A list is the owned alternative. Nor can a boxed payload keep a
borrow (`&T`) of a local or value parameter, even one used only in its frame
([E0452](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0452.md)): a recursive enum holds borrows of locals
only in payloads that are not boxed, so a list or tree of borrowed elements
borrows from globals or fields of a long-lived owner, or holds the values
themselves. A class or a list still links values by reference where sharing is
wanted. A generic enum whose payload instantiates it with ever larger type
arguments, such as `Node(E<(T, T)>)` inside `E<T>`, has no finite set of
instances and is [E0808](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0808.md). A recursive enum crosses
between tasks as any payload enum does
([Concurrency](Concurrency#51-transferable-types)), and `derive json`
still rejects it ([E0590](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0590.md)).

## The type any

`any` is a built-in value type that holds one value of a fixed set of types together with which type it is ([design](https://github.com/libneura/neura/blob/main/docs/design/Matching030.md), implemented on the milestone branch, proposed). It holds a `bool`, each sized integer, `float16`, `bfloat16`, `float32` and `float64`, a `string`, and a class or interface reference including `class`. It is never absent: `any?` is its optional. It does not hold an array, a list, a tuple, a [record](#records), an enum (`Optional` and `Result` included), a function value, a primitive reference or a [scope-bound](#scope-bound-types) value ([E0492](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0492.md)); a class that wraps such a value can be held as a reference.

A value is packed where an `any` is expected: a binding, field or parameter of type `any`, an assignment to one, a `return` from a function that returns `any`, an element of a collection of `any`, each argument of a variadic `...any`, and each result of a conditional or `match` whose expected type is `any`. `value as any` packs anywhere. Nothing else produces an `any`: inference never solves a type parameter to `any` unless an argument is one, and packing ranks below every other match in overload selection. Packing an `any` gives the same `any`, and packing keeps a scalar's bits, width and signedness, a string's text and a reference's identity. An optional, `C?`, `V?` or `any?`, is not packed into an `any`, and neither is `nil`: an optional where an `any` is expected is [E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md), with the fixes `??`, a test that proves it present, or an expected `any?`, and `nil` is [E0425](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0425.md). Where `any?` is expected, a value is packed and lifted, an absent `C?` or `V?` becomes the absent `any?` and a present one packs its value, and `nil` is the absent `any?`; a `C??` there is E0403, since its two layers would become one. An argument of an untyped variadic parameter (`args: ...`) that is a class or interface `C?` is packed as `Argument.Object` with its absence, since that payload is a `class?`; any other optional argument there is E0403. A bare `nil` argument, of `...any` or of an untyped variadic, has no type and is E0425: give it one, as `let missing: Label? = nil;`, and pass `missing`.

A class type test inspects the saved reference without calling its getter. A binding such as `item: Session` in `match` reads the reference and admits it to `item` before the guard runs. The getter runs only when `item` is read, so the pattern has matched before it runs, whatever it returns. Using `item` in the guard or result performs its own ordinary read.

The only operations on an `any` are to copy, pass, return and store it, `is`, and [`match`](#match). An `any?` is tested the same way, `is`, which is false when it is absent, and `match` with a `nil` arm for its absence, and a test for `nil` narrows it to `any` as it narrows any optional ([Narrowing](#narrowing)). Arithmetic, `==`, member access, `as`, `equals`, `hash_code`, `to_string` and formatting are [E0493](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0493.md): match first. An `any?` in an interpolated string hole is E0493 too, absent or not. An `any` is not [transferable](#transferable-types), and it is not the result of a spawned call ([E0498](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0498.md)). A parameter of type `any` takes no default. No type, module, alias or type parameter is named `any` ([E0311](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0311.md)); a function, field, parameter or local named `any` keeps its meaning.

<!-- example: check -->
```neura
const count_integers = func(values: ...any) -> int {
    let integers = 0;
    for (let value: any in values) {
        if (value is int64) {
            integers += 1;
        }
    }
    return integers;
};

let count = count_integers(7 as int64, "seven", 7.0, true);
```

An `any` uses four words: a `uint32` tag, a `uint64` for the scalar bits, a text handle and a root class reference. Packing preserves text and object handles and clears the inactive words. Source and NeuraIR 1.12 modules compile to independently executable images.

## Scope-bound and transferable types

[Tasks](CoreLanguage#tasks-scopes-and-select) are isolated: a task's mutable objects, arrays, and lists stay with it, and another task can affect them only by sending a message. Three rules of the type system enforce this. The compiler checks them on the whole linked program, including prebuilt NeuraIR modules, and reports a violation at the span of the offending expression. [Concurrency](Concurrency#5-isolation-between-tasks) specifies them with the runtime.

#### Deriving a JSON codec

A file or module can declare a JSON codec for an acyclic record or enum. The resulting module exports `to_json` and `from_json` for JSON trees and `encode` and `decode` for text. Each returns a `Result`. Two codecs for the same type can choose different wire names.

<!-- example: check -->
```neura
import Std.Encoding.Json as json;
const Account = record (id: uint64, label: string);
let AccountJson = derive json.Codec<Account> {
    field Account.label: "display_name";
};
```

Encoding `Account(7, "Ada")` with this codec produces `{"id":7,"display_name":"Ada"}`. Fields are read once in declaration order. A record is never absent, so it is never JSON null. A field of type `T?` omits the member when it is absent, and a missing member and `null` both decode to `nil`. A field of type `T??` omits the member when the outer layer is absent and writes `null` for `Some(nil)`, and a missing member decodes to `nil` and `null` to `Some(nil)`. A missing member of a component with a default takes the default, as construction evaluates it: the record is constructed from the members of the components without one. An optional component with a default takes the default when its member is missing and `nil` when it is `null`. A field whose type is not optional fails to decode when its member is `null`, or missing where it has no default, with the `json.codec.missing` error. Encoding leaves out an absent optional whose default is `nil` or that has no default, and writes `null` for an absent optional whose default is not `nil`, so that every encoded value decodes back to itself. `Std.Reflect.Codec.JsonBridge` writes and reads absence and defaults the same way ([Stdlib](Stdlib-Design#22-stdreflect)). An optional anywhere else in a schema, or a field with more than two optional layers, is rejected ([E0590](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0590.md)). Tuples use arrays of the declared length. An enum uses an object with a `variant` string and, for a variant with fields, a `payload` array or named object.

The decoder scans for repeated known names before decoding fields in declaration order. Unknown members are ignored. Integers retain their full width and require an integer-form JSON number. A `char` is a JSON string of that one character; decoding refuses a string of any other length in scalar values, and any other JSON value, with `json.codec.type`. Float encoding and decoding return an error for nonfinite values. Syntax errors retain the JSON parser's category and byte offset. A codec error carries a `json.codec.*` code and a message beginning with the affected path. Input text is limited to 16 MiB. [All wire and failure rules](https://github.com/libneura/neura/blob/main/docs/design/Records030.md#the-json-codec)

### Scope-bound types

`Std.Concurrent.Task<T>` and `Std.Concurrent.Scope` are *scope-bound*, and so is an array, list, or tuple with a scope-bound element. A scope-bound value must not be reachable after the `scope` block that created it exits.

| A scope-bound value can | A scope-bound value cannot |
| --- | --- |
| Be held in a local declared inside the scope, including a local list or array of handles | Be returned from a function, or be the result of a spawned call |
| Be passed as an argument to a call, and be the type of a parameter | Be stored in a field, a global, or an enum payload |
| Be an element of an array, list, or tuple held in such a local | Be captured by a lambda |
| | Be passed to `spawn`, or sent on a channel |
| | Be a type argument, as in `Optional<Task<int>>` or a channel of tasks |
| | Be converted to `class`, to an interface or to [`any`](#the-type-any), by assignment, an argument, `as`, or an argument of an untyped variadic parameter: the result would no longer be known to be scope-bound. From 0.3.0 ([design](https://github.com/libneura/neura/blob/main/docs/design/Matching030.md)); compare task handles with `==` |
| | Be assigned to a binding declared outside the innermost enclosing scope. A parameter is not a local of the scope, so a function cannot `append` a task it received to a list it received. |

Each violation is reported with the form `a value of type Task<int32> cannot leave its scope: it cannot be returned from a function`, naming the rule that applies.

### Transferable types

A value given to another task through `spawn` (the callee value, a method's receiver, and each argument), through a channel, or to a parallel map must have a *transferable* type. The check is recursive and runs on the specialized program, so a generic function is checked at each specialization.

| Type | Transferable |
| --- | --- |
| `bool`, integers, floating-point types, `string` | Yes |
| A fieldless enum | Yes |
| An enum with payloads | When every payload of every variant is transferable. `Optional<int>` is; `Result<int>` is not, because the `Custom` variant of `Std.Core.Error` holds an object. |
| A tuple | When every element is |
| A [record](#records) | When every component is, as the tuple of its components is: its words are copied, and a reference component shares its object as the reference in a tuple does |
| A function value | When every closure of its type that the program creates has transferable captures. A named function has no captures. A closure that captures an object, array, or list is not transferable, because a copy of a closure shares what it captured. |
| A `Std.Concurrent` handle: `Sender<T>`, `Receiver<T>`, `Closer<T>`, `Timer`, `AtomicInt64`, `Semaphore`, `Guarded<T>` | Yes, and its fields are transferable |
| An instance of a class marked `.Immutable` ([below](#immutable-classes)) | When its fields are, which a specialization with mutable type arguments may not be; tasks share the instance |
| An instance of a monitor, a class whose exported methods are all `synchronized` ([below](#monitors)) | Yes, for a task: tasks share the instance. Not for a parallel map item, which receives copies |
| Any other class instance, including library collections, `StringBuilder`, classes whose fields are all constant but that are not marked `.Immutable`, and classes marked `.NotThreadSafe` | No |
| An array or a list | No. Its elements can be assigned, so a variadic call whose arguments are packed into an array cannot be spawned. |
| A primitive reference, `MemorySegment`, and every native handle | No |
| `Task<T>` and `Scope` | No; they are scope-bound |

<!-- example: check -->
```neura
const total = func(items: int[]) -> int => items.length;
```

`spawn total(items)` is rejected at `items` with `a value of type int32[] is not transferable, so it cannot be given to a spawned task`. A channel opened as `channels.open<result.Result<int>>(1)` is rejected with `a value of type Result<int32> is not transferable, so it cannot be a channel's element type`. An error is sent as its transferable copy, `Std.Core.Error.PortableError` ([Standard library](StandardLibrary)). A task returns its result to the task that joins it whatever the result's type, because nothing else can reach what the finished task built.

### Immutable classes

A class marked `.Immutable` promises that no field of an instance changes after its constructor returns, and the compiler checks it ([Tags](Tags#immutable)): every instance field is declared `last` or `const` and has an *immutable type*, and every base and subclass is `.Immutable` too.

| Type | Immutable |
| --- | --- |
| `bool`, integers, floating-point types, `string` | Yes |
| A tuple, or an enum whose payloads are immutable | When every element or payload is |
| A class marked `.Immutable` | When its type arguments are |
| A type parameter of the declaring generic class | Counts as immutable; each specialization is judged with its concrete types |
| Arrays, lists, function values, interfaces, and other classes | No |

<!-- example: check -->
```neura
.Immutable
let Money = class (
    export last currency: string;
    export last cents: int64;

    export let init = func(code: string, amount: int64) {
        currency = code;
        cents = amount;
    };

    export let plus = func(other: Money) -> Money => new Money(currency, cents + other.cents);
);
```

Tasks share the instances of an `.Immutable` class: passing one to `spawn` or sending it on a channel gives the other task the same object, which neither task can change. A `const` binding of an immutable type may be read by a `.Pure` function ([Tags](Tags#pure)).

### Monitors

A *monitor* is a class whose exported methods are all `synchronized`: each runs with exclusive access to its receiver, under a guard per instance, and a method may call the methods of its own receiver. Tasks share a monitor's instances when its fields have transferable types and its state is reached only through the receiver of its own methods. [Concurrency, section 8.1](Concurrency#81-monitors) gives the rules, the guard, and the choice between a monitor and `Guarded<T>`.

### Task-safe calls

A value check is not enough: a function can reach shared mutable state without being handed it. The call a `spawn` starts must be *task-safe*. Neither it nor anything it can call, transitively, may

- read or write a module, file, or static binding that is reassignable or whose type is not transferable (reading a `const` of transferable type is allowed);
- make an active use that could run a [static initializer](#static-initialization);
- issue a request to a native library;
- call a function or method marked `.NotThreadSafe`. A class marked `.NotThreadSafe` is different: a task may create and use its own instance, and what is rejected is giving an instance to another task.

For a virtual call or a call through a function value, the compiler takes the union over every override and over every function value of that type that code which can run creates (the program's own functions, initializers, and what they reach), so it can reject a call because of an implementation that never runs. Narrow the type, or pass the needed value as an argument. The diagnostic lists the chain of calls from the `spawn` to the offending operation. `neura check --task-safety` prints the verdict for every function of the program. The task that runs `main` is not restricted.

Under the last rule a program cannot both use tasks and use `Std.DynamicForeign` or `import c(...)`. The compiler rejects the combination for any scheduler operation, not only a `spawn`: a scope, a channel, a timer, a guard, a select, or a parallel map. A parallel map's worker must also issue no host request, use no scheduler operation, and not use an object's identity; [Concurrency](Concurrency#12-multicore-parallelmap) gives the rule.

## Inference, conversions, equality, and absence

An initialized binding without an annotation takes the initializer's type: `let total = 5;` has type `int32`. A call of a generic function infers the type arguments it does not write: `id(7)` is `id<int32>(7)` ([Polymorphism](Polymorphism#type-argument-inference)). Public APIs should use explicit parameter and return types. Empty collection literals require an expected type as described in [Collections](Collections).

There are no implicit numeric conversions: operands of an operation have the same type, and `expression as Type` converts explicitly with the checked rules of [Numbers](Numbers#conversions). Floating-point equality follows IEEE 754. String equality compares bytes. Equality of every kind of operand is described in [Equality](#equality). Basic scalar comparisons are illustrated in [core.nra](https://github.com/libneura/neura/blob/main/examples/guide/core.nra).

Absence is the optional type `T?` ([Optional types](#optional-types)), whose absent value is `nil`, and an expected failure is `Std.Core.Result<T>` ([Errors](Errors)). Generic syntax and its limitations are described in [Polymorphism](Polymorphism).

### Equality

`==` and `!=` compare values, and `===` and `!==` compare the identity of class and interface references. The left operand's type selects the row:

| Operand | `==` / `!=` | `===` / `!==` | `.equals()` / `hash_code()` |
| --- | --- | --- | --- |
| integers, `bool`, `string`, a character, a fieldless enum | by value | [E0597](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0597.md) | as `==` |
| floats | IEEE 754: `-0.0 == 0.0`, and NaN is unequal to itself | E0597 | by the bit pattern: every NaN equals every other and they hash alike; `0.0` and `-0.0` differ |
| a [record](#records), a tuple, a payload enum | part by part, each part as `==` compares its type, a character by code point; a list, array, `any` or function part: [E0413](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0413.md) | E0597 | part by part, with `.equals()` and `hash_code()` |
| a class or interface | calls `a.equals(b)`, whose default is identity | identity | overridable; the default is identity |
| `T?` against `T?` or `T`, at any depth | both absent: equal; one absent: unequal; both present: the payloads, as `==` compares `T` | a class `C?`: identity, an absent operand identical to an absent one; a value `T?`: E0597 | the same three cases with `.equals()`; absent hashes to 0, present to its payload's `hash_code()` |
| `x == nil`, `x != nil` | a test for absence, which never calls `equals` | a class `C?`: the same test; a value `T?`: E0597 | — |
| a type parameter | as `==` on the type argument: a float by IEEE 754, a class argument through its `equals`; at `T = U?` the `T?` row | E0597 | as the type argument's |
| map and set keys | — | — | always `.equals()` and `hash_code()` |

<!-- example: check -->
```neura
let Point = class (export x: int, export y: int) (
    export override let equals = func(other: class) -> bool =>
        other is Point && (other as Point).x == x && (other as Point).y == y;
    export override let hash_code = func() -> uint32 => (x * 31 + y) as uint32;
);

let a = new Point(1, 2);
let b = new Point(1, 2);
let same_value = a == b;
let same_object = a === b;
```

`same_value` is true and `same_object` false. A comparison calls `equals` each time it is evaluated, once: no `a == a` is folded and no two comparisons are merged, so an `equals` that has an effect, traps, or is false for the same object behaves as written. An optional operand is tested for absence before `equals` is called, so `equals` never receives an absent value. A member cannot be read through an optional ([E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md)), so `.equals()` on a `T?` receiver is an error, and `==` compares it. In generic code `==` compares as `==` on the type argument does, and `.equals()` as its `equals` does: at `float64` the first by IEEE 754 and the second by the bits.

A type parameter bounded by an interface may have a value argument, such as a `float64` for `Additive<T>`; `==` on it compares as `==` on `float64` does, by IEEE 754, and calls `equals` only at a class argument. A tuple, payload enum or record with a part `==` does not compare (a list, an array, `any` or a function) has no `==` ([E0413](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0413.md)); a type parameter part compares as its argument does, and an argument that holds such a part is E0413 where the generic code is specialized for it.

Code written before 0.3.1 had the class rows the other way round: `==` on class references compared identity and `===` called `equals`. The text is valid either way, so no diagnostic finds such a comparison; [Equality in 0.3.1](https://github.com/libneura/neura/blob/main/docs/lang/Neura0.3.1.md#equality) describes the migration.
