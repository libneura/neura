# Neura syntax and semantics

The complete language as of Neura 0.2.0, in the order you need it. The specification is [docs/lang/](https://github.com/libneura/neura/tree/main/docs/lang); this page condenses it and adds what the compiler actually reports.

## Contents

- [Lexical rules](#lexical-rules)
- [Bindings](#bindings)
- [Types at a glance](#types-at-a-glance)
- [Functions](#functions)
- [Control flow and loops](#control-flow-and-loops)
- [Operators](#operators)
- [Equality: `==` versus `===`](#equality--versus-)
- [Several comparisons with one subject](#several-comparisons-with-one-subject)
- [Ranges](#ranges)
- [Collections](#collections)
- [Strings](#strings)
- [Tuples and destructuring](#tuples-and-destructuring)
- [Enums and `match`](#enums-and-match)
- [Classes](#classes)
- [Fields, accessors, construction, and anonymous records](#fields-accessors-construction-and-anonymous-records)
- [Static members and singletons](#static-members-and-singletons)
- [Inheritance and abstract classes](#inheritance-and-abstract-classes)
- [Interfaces](#interfaces)
- [Generics](#generics)
- [The umbrella `class` type, `nil`, `is`, and `as`](#the-umbrella-class-type-nil-is-and-as)
- [Conversions](#conversions)
- [Primitive references](#primitive-references)
- [Primitive companions](#primitive-companions)
- [Object lifecycle](#object-lifecycle)
- [Type overlays](#type-overlays)
- [Tags](#tags)
- [Documentation comments](#documentation-comments)

## Lexical rules

- Source is UTF-8. `//` starts a line comment; `///` starts a documentation comment. There are no block comments.
- Identifiers: ASCII letters, digits, and `_`, not starting with a digit.
- Reserved words include `let`, `const`, `func`, `return`, `if`, `else`, `while`, `do`, `for`, `in`, `break`, `continue`, `module`, `class`, `interface`, `implements`, `enum`, `singleton`, `match`, `new`, `destroy`, `import`, `export`, `static`, `super`, `as`, `is`, `nil`, `true`, `false`, `and`, `or`. `record`, `last`, `virtual`, `extension`, `defer`, `using`, `scope`, `spawn`, `select`, `iterator`, `loop`, `unless`, `with`, `mut`, `sealed`, `synchronized`, and `table` are reserved too: they name only a member (after `.`, a member's declared name, or a label naming a member), and any other name spelled so is `E0284` (`neura check --fix` renames it to the word plus `_`). `get`, `set`, and `value` are contextual inside accessor clauses.
- Integer literals are decimal digits only. No hexadecimal, octal, binary, digit separators, or suffixes. A leading `-` belongs to the literal, so `-128` is a valid `int8`.
- Float literals need a fraction or exponent: `1.5`, `1e3`, `2.5e-4`. There are no literals for infinity or NaN (`1.0 / 0.0` and `0.0 / 0.0` produce them).
- String literals use double quotes with escapes `\"`, `\\`, `\t`, `\r`, `\n`. Use `+` with `to_string()`, or `Console.format`, to build text.
- A byte literal `b'A'` is a `byte` (escapes `\n`, `\r`, `\t`, `\0`, `\\`, `\'`, `\"`, `\xHH`); write `b'A' as int32` for another integer type. The character literal `'A'` is retired (`E0290`); `neura check --fix` writes the byte literal.
- **Every declaration ends with `;`**, including one whose value is a block or `( )` body: `let f = func { ... };`, `let C = class ( ... );`, an overload group after its last alternative. A missing one is `E0201`; `neura check --fix` inserts it.
- **Statement blocks take no `;`**: `if`/`else`, `while`, `do`, `for`, `match` statements, `scope`, `select`, and a bare `{ }`. A `;` after one is `E0204`. Blocks use `{ }`. Class, module, interface, and enum bodies use `( )`.
- `#Name` before a declaration is a [tag](#tags).

## Bindings

<!-- example: check -->
```neura
let count: int32 = 0;          // reassignable, annotated
let total = 5;                 // type inferred: int32
const Limit: int32 = 3;        // a named constant: PascalCase, module or file level
count = count + 1;
count += Limit;

let _ = total * 2;             // evaluate and discard; `_` can repeat
let _ = 4;

const describe = func(value: int32) -> string {
    last doubled = value * 2;  // assigned once: last
    last sign: string;         // deferred: assigned exactly once on every path
    if (value < 0) {
        sign = "negative";
    } else {
        sign = "not negative";
    }
    return sign + " " + doubled.to_string();
};
```

| Introducer | Assigned | Use for |
| --- | --- | --- |
| `let` | at its declaration, then any number of times | values that change; every function, class, module, and enum declaration |
| `last` | exactly once: at its declaration, or later on every path before it is read | **every local or field that never changes after its first assignment** |
| `const` | once, at its declaration | named constants at module, file, or static level (`PascalCase`) |

- `last x = e;` cannot be assigned again (`E0401`). `last x: T;` needs its type (`E0444`) and exactly one assignment on every path before a read: reading it where a path skipped the assignment is `E0441`, a second assignment `E0440`, an assignment in a loop to a `last` declared outside it `E0442`, a lambda created before it is assigned `E0443`. Module, file, and static bindings cannot be deferred (`E0447`).
- `last` does not destructure (`E0536`): write `const (a, b) = pair;`.
- A local `let` or `const` needs an initializer (`E0404` `a local binding requires an initializer`); use a deferred `last` when a branch chooses the value. Module, class, and file members may omit one (fields start uninitialized; see [Classes](#classes)).
- Duplicate names in one scope are errors. A nested block or function body may shadow an outer name; whether shadowing stays allowed is an open decision, so avoid relying on it.
- `const` and `last` fix the binding. An object held in one can still be mutated.

## Types at a glance

| Type | Notes |
| --- | --- |
| `bool` | `true`, `false`. No conversion to or from integers. |
| `int8` `int16` `int32` `int64` | Two's complement. `int` is `int32`. |
| `uint8` `uint16` `uint32` `uint64` | Unsigned. `byte` is `uint8`. |
| `float16` `bfloat16` `float32` `float64` | IEEE 754 (bfloat16 is binary32's exponent with a 7-bit fraction). `float` is `float32`. |
| `string` | Immutable UTF-8 text. |
| `T[]`, `List<T>` | Fixed-length array, growable list. They nest: `List<int[]>` is a list of int arrays, `List<int>[]` an array of lists. |
| `(T1, T2)`, `(T,)` | Tuple; `[...]` is an array. |
| `func(A, B) -> R` | Function type. Parenthesize before a suffix: `(func(int) -> int)[]`. |
| `class` | Umbrella type for any class instance. |
| `&T` | Non-null alias to a primitive's storage ([Primitive references](#primitive-references)). |
| `void` | No value. |

Numbers in detail:

- Arithmetic operands have the same type. A literal takes the other operand's type, so `big + 1` works when `big` is `int64`; `big + small` with `small: int32` fails with `expected int64, got int32`.
- `+ - * / %` on integers produce the exact result or **trap** (overflow, division by zero, `MIN / -1`). Division truncates toward zero; `%` takes the dividend's sign: `-7 / 2` is `-3`, `-7 % 2` is `-1`.
- Floats never trap: overflow gives infinity, invalid operations give NaN. There is no `%` on floats. `x != x` is true exactly when `x` is NaN.
- `<<`, `>>` shift by any integer type; a count outside `0 .. width` traps. `>>` is arithmetic on signed types. `~ & | ^` are bitwise.
- `value as Type` converts explicitly. Integer to integer traps when out of range (including negative to unsigned). Float to integer truncates and traps on NaN, infinity, or out of range. Enum (fieldless) to integer gives the ordinal. No conversions to or from `bool`, and no integer-to-enum conversion.
- `as` binds tighter than `*` and looser than unary operators: `a * b as int64` converts only `b`. Parenthesize: `(a * b) as int64`.
- `value.to_bits()` and `float32.from_bits(bits)` reinterpret floats exactly.
- For wrapping, saturating, or checked arithmetic, call the companion module: `Std.Core.Int32.wrapping_add(a, b)`, `checked_mul` (returns `Optional`), `saturating_add`.

## Functions

<!-- example: check -->
```neura
const sum_to = func(limit: int32) -> int32 {
    let total: int32 = 0;
    let current: int32 = 1;
    while (current <= limit) {
        total = total + current;
        current = current + 1;
    }
    return total;
};

const twice = func(value: int) -> int => value * 2;   // expression body
const forty_two = func -> int => twice(21);           // no parameters: () optional
const reset = func {                                  // void: -> void optional
    // nothing to do
};
```

- Arguments are evaluated left to right. A non-`void` function must return on every path.
- Recursion works through a named binding (`let fact = func(...) { ... fact(n - 1) ... };`). A lambda bound inside a function cannot call itself (`unknown name`).

### Overloads

Join alternatives with `or func`. They share the name and visibility. The group is one declaration and ends with `;` after its final alternative.

<!-- example: check -->
```neura
import Std.Io.Console as console;

const write = func(text: string) {
    write(text, text.byte_length);
} or func(text: string, byte_count: int) {
    console.print_line(text.slice(0, byte_count));
};
```

Resolution filters by arity, then ranks each argument: exact type, then assignable (a more specific class wins), then binding a primitive reference, then a literal that fits, then a `Convertible` conversion (which only names the alternative in the E0584 error: write `as T`). The unique best candidate wins; otherwise the call is ambiguous. Alternatives must differ in resolved parameter types (`int` and `int32` are the same type), except the `convert` alternatives of a class's `Convertible` conformances. Overloads cannot be generic themselves. Constructors (`init`) overload the same way.

### Variadic parameters

<!-- example: check -->
```neura
const count = func(items: ...int) -> int => items.length;   // items: int[]
let three = count(10, 20, 30);
let none = count();
```

The final parameter `name: ...T` packs zero or more arguments into a new `T[]`. A bare `name: ...` packs mixed types into `Std.Core.Variadic.Argument[]` (this is how `Console.format` takes any values).

### Closures and function values

<!-- example: check -->
```neura
const make_adder = func(offset: int) -> func(int) -> int {
    return new func(value: int) -> int {
        return value + offset;
    };
};

let add_two = make_adder(2);
let result = add_two(40);

const apply = func(f: func(int) -> int, value: int) -> int => f(value);
let tripled = apply(func(x: int) -> int => x * 3, 5);
let handlers: (func(int) -> int)[] = [add_two, func(x: int) -> int => x - 1];
```

- A lambda captures the *values* of enclosing locals and parameters when it is created, and cannot reassign them. Captured objects and collections are shared, so their contents can change. Module and file globals are read when the body runs.
- A named non-generic function, and a method read as a value (`object.method`), can be used as a function value; the method keeps its receiver and virtual dispatch.
- Lambda parameters are always typed. There is no shorthand like `x => x + 1`.

## Control flow and loops

<!-- example: check -->
```neura
import Std.Io.Console as console;

const walk = func(limit: int32, names: List<string>) -> int32 {
    let total: int32 = 0;
    let current: int32 = 0;

    if (limit < 0) {
        return 0;
    } else if (limit == 0) {
        return 1;
    } else {
        total = 1;
    }

    do {                                   // runs at least once
        total += current++;
    } while (current <= limit);

    for (let i: int32 = 0; i < limit; i++) {
        if (i == 2) {
            continue;
        }
        total += i;
    }

    for (let name in names) {              // arrays, lists, any Iterable<T>
        console.print_line(name);
    }

    for (const index in 0 .. 3) {          // const element binding
        total += index;
    }

    while (true) {
        break;
    }

    loop {                                 // until break, return or a trap
        break;
    }
    return total;
};
```

- Conditions must be `bool`. Bodies always need braces (`if (x) return 1;` fails with `expected '{'`).
- `loop { ... }` repeats until `break`, `return` or a trap. `do` begins only `do { ... } while (c);`: a `do` block without its `while` is `E0281`, whose fix writes `loop`.
- Three-part `for`: the initializer may declare a binding visible in the loop only; `for (;;)` loops forever. The step cannot contain `break`, `continue`, or `return`.
- For-each evaluates the source once. It accepts an array, a list, or any `Std.Collections.Iterable<T>` (every standard collection). The element binding cannot destructure: write `for (let entry in map) { entry[0] ... }` for a map's `(K, V)` tuples.
- Appending to or removing from a list while a for-each visits it traps (reason 5), even through another alias. Assigning elements by index is fine.
- `return unless (guard) value;` returns `value` when `guard` is false; the guard is evaluated first, and a `void` function writes `return unless (guard);`. The old `return value unless guard;` is `E0280`, whose fix moves the guard first.
- `if (cond) a else b` is an expression wherever an expression stands but at the start of a statement; it evaluates only the chosen arm, and `else if` nests to the right. `return if (c) a else b;` returns its value. The conditional operator `cond ? a : b` and `return if (c) -> a; else -> b;` are retired (E0278, E0279).

## Operators

Precedence, tightest first:

| Level | Operators |
| --- | --- |
| 1 | member access `.`, indexing `[]`, calls `()` |
| 2 | postfix `++` `--` |
| 3 | prefix `++` `--` `!` `-` `~` |
| 4 | `as`, `is` |
| 5 | `*` `/` `%` |
| 6 | `+` `-` |
| 7 | `<<` `>>` |
| 8 | `&` |
| 9 | `^` |
| 10 | `\|` |
| 11 | `<` `<=` `>` `>=` |
| 12 | `==` `!=` `===` |
| 13 | `&&` |
| 14 | `\|\|` |
| 15 | `..` with optional `: step` |
| 16 | `if (c) a else b` |

- Assignments are statements, not expressions: `=`, `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `^=`, `|=`, `<<=`, `>>=`. A compound assignment evaluates the target's receiver and index once.
- `++x` yields the new value, `x++` the old one. They need a mutable numeric binding, field, or element.
- `&&` and `||` short-circuit. `+` and `+=` also concatenate strings (both sides must be `string`).

## Equality: `==` versus `===`

| Expression | Meaning |
| --- | --- |
| `a == b`, `a != b` | Values: numbers and booleans by value (floats by IEEE 754), strings by bytes, enums, tuples and payload enums part by part. **Class and interface references: calls `a.equals(b)`**, whose default is identity. An optional operand is tested for absence first; `x == nil` never calls `equals`. On a type parameter it compares as on the type argument. Not available on a list or an array (E0413): use `.equals()`. |
| `a === b`, `a !== b` | **Identity of class and interface references** (two absent `C?` are identical). On a value it is E0597: a value has no identity. |

<!-- example: check -->
```neura
let Point = class (
    export let x: int = 0;
    export let y: int = 0;

    export let init = func(px: int, py: int) {
        x = px;
        y = py;
    };

    export override let equals = func(other: class) -> bool {
        if (other is Point) {
            let point = other as Point;
            return x == point.x && y == point.y;
        }
        return false;
    };

    export override let hash_code = func -> uint32 => (x * 31 + y) as uint32;
);

let a = new Point(1, 2);
let b = new Point(1, 2);
let same_object = a === b;      // false: different instances
let same_value = a == b;        // true: Point.equals
let lists_equal = ([1, 2]).equals([1, 2]);
let text_equal = "ab" == "ab";
```

Override `equals(other: class) -> bool`, `hash_code() -> uint32`, and `to_string() -> string` together; `equals` must return false for `nil` and agree with `hash_code`. The standard library's hash maps and sets use these.

## Several comparisons with one subject

Write each comparison and join them with `||` or `&&`; read a subject with an effect once into a binding first:

<!-- example: check -->
```neura
const next = func() -> int => 2;
const classify = func(x: int, y: int) -> string {
    if (x == 0 || x == 1 || x == 2) {               // x equals any of them
        return "small";
    }
    if (x != 3 && x != 4) {                         // x differs from both
        return "not three or four";
    }
    if ((x == y + 1 || x == y - 1) && y > 0) {      // && binds tighter than ||
        return "neighbor";
    }
    const code = next();
    if (code == 7 || code == 8) {                   // next() is called once
        return "seven or eight";
    }
    return "other";
};
```

The comparison chain `x == 0 or 1 or 2` is retired (E0292); `neura check --fix` writes it out as above.

## Ranges

<!-- example: check -->
```neura
let numbers = {0 .. 5};                 // int[]: 0, 1, 2, 3, 4
let evens: List<int> = new(0 .. 8 : 2);      // list: 0, 2, 4, 6
let descending = 5 .. 0 : -2;           // 5, 3, 1
let wide: int64[] = 0 .. 3;             // the expected type picks the element type
const total = func -> int {
    let sum = 0;
    for (let i in 1 .. 4) {
        sum += i;
    }
    return sum;
};
```

`start .. stop` excludes `stop`. Without an expected type the result is an array whose element type comes from `start`. A zero step traps. Group a range with `{ }` or `( )` before indexing it or inside a conditional's middle arm.

## Collections

<!-- example: check -->
```neura
let names: string[] = ["Ada", "Lin"];          // array: fixed length
let queue: List<string> = new(["first", "second"]); // list: grows and shrinks
let empty: List<string> = new;                  // empty literal needs a type
let rows: string[][] = [["a", "b"], ["c"]];    // jagged

const edit = func {
    names[0] = "Grace";                 // replace an element
    queue.append("third");
    queue.remove_at(0);                 // returns nothing; shifts later elements left
    let size = queue.length;            // int
    let version = queue.version;        // uint64, bumps on append/remove_at
};
```

- Indexing is zero-based and always bounds-checked; a bad index ends the run (status 139).
- Arrays never change length. Lists support only `append`, `remove_at`, `length`, `version`, indexing, and for-each as built-ins. `remove_at` returns nothing: read the element first if you need it. Insertions, sorting, searching, and copies are in `Std.Collections.Lists`, `Std.Collections.Sorting`, and the collection classes (`ArrayList`, `Map`, ...); see [stdlib.md](stdlib.md).
- `Std.Collections.Lists.from_array<T>(array)` converts an array to a list; `Lists.filled<T>(count, value)` makes a list of a runtime length.
- Arrays and lists are reference values. Assigning one to another binding aliases it.

A finite `table<K, V>` is an immutable value with an entry for each `bool` or non-generic enum key. Write `const Labels = table (true => "on", false => "off");` and read `Labels[true]`. Enum keys name qualified variants without payloads. A final `_ => value` supplies missing entries. Values run once, in written order. Tables support lookup only.

## Strings

<!-- example: check -->
```neura
let text = "héllo, world";
let bytes = text.byte_length;          // 13: UTF-8 bytes
let first = text.byte_at(0);           // uint8
let hello = text.slice(0, 6);          // byte offsets on character boundaries
let rest = text.substring(8);          // companion function, see below
let parts = text.split(", ");          // List<string>
let shout = text.to_upper_case();
let has = text.contains("world");
let trimmed = "  x ".trim();
let number = 42.to_string();
let joined = "n=" + number;
let (ok, decoded) = string.from_utf8([104 as uint8, 105 as uint8]);
```

- `string` has a few built-in members (`byte_length`, `byte_at`, `slice`) and many more through the `Std.Core.String` companion (`substring`, `split`, `contains`, `starts_with`, `trim`, `replace`, `to_upper_case`, `lines`, `matches`, `formatted`, ...). See [Primitive companions](#primitive-companions).
- Strings are immutable. Build large text with `Std.Core.StringBuilder` (`builders.create().append("a").append_int(3).to_string()`).
- Equality and ordering are bytewise.

## Tuples and destructuring

<!-- example: check -->
```neura
const measure = func -> (int, float64) {
    return (42, 0.5);
};

let (count, weight) = measure();
const (label, _) = ("answer", count);   // `_` skips an element
let pair: (string, float64) = (label, weight);
let description = pair[0];              // index with an integer literal
let width, height = 640, 480;           // one value per name
let name: string, scale: float64 = "zoom", 2.0;   // a type follows its names
width, height = height, width;          // multiple assignment: a swap
```

Names without parentheses take one value each, or one tuple (`E0436` otherwise), evaluated left to right before any name is bound; names in parentheses take one tuple, and `let (a, b) = x, y;` is retired (`E0224`). A multiple assignment evaluates every place's receiver and index, then every value, then stores left to right; only `=` (`E0202`), and the same place twice is `E0598`. Tuple elements are immutable. A tuple is always written in parentheses, `(7,)` for one element; `[a, b]` is an array, and a bracket tuple type, destructuring or pattern is `E0276`, a bracket literal where a tuple is expected `E0288` (`neura check --fix` writes parentheses).

## Enums and `match`

<!-- example: check -->
```neura
export const Light = enum (Red, Yellow, Green);           // fieldless

const Optional = enum<T> (None, Some(T));                 // generic
let IntOptional = Optional<int>;                        // overlay of an instance

const Tree = enum (Empty, Leaf(int), Branch { left: Tree, right: Tree });  // payloads; a recursive one is boxed

const next = func(current: Light) -> Light {
    if (current == Light.Red) {                         // fieldless enums support ==
        return Light.Green;
    }
    return Light.Red;
};

let ordinal = Light.Yellow as int;                      // 1

const sum = func(tree: Tree) -> int {
    return match (tree) {                               // match expression
        Tree.Empty => 0,
        Tree.Leaf(value) => value,
        Tree.Branch { left, right } => sum(left) + sum(right),
    };
};

const describe = func(tree: Tree) -> string {
    match (tree) {                                      // match statement: block arms
        Tree.Leaf(value) => {
            return "leaf " + value.to_string();
        },
        Tree.Branch { left: l, right: _ } => {          // rename and ignore fields
            return "branch";
        },
        _ => {
            return "empty";
        },
    }
};

let tree = Tree.Branch { right: Tree.Leaf(2), left: Tree.Leaf(1) };
let maybe: IntOptional = IntOptional.Some(4);
let five = Optional<int>.Some(5);                       // generic constructor needs <int>
```

- Variants are always qualified by the enum: `Light.Red`, never bare `Red` (unless promoted from another module).
- `match` evaluates the subject once and runs one arm. Arms are comma-separated; a trailing comma is allowed. Every variant must be covered, or the last arm is `_`. Error: `non-exhaustive match, missing variant 'B'`.
- Positional payload patterns list every field (`Leaf(value)`, `_` to ignore); named payloads use `field`, `field: binding`, or `field: _`.
- No nested patterns (`Some(Leaf(x))` is a syntax error) and no guards (`pattern if cond`). Bind, then `match` or `if` again.
- Pattern bindings are constants scoped to their arm.
- Payload enums have no built-in `==` and no `as` conversion.
- An enum value is stored inline. A payload that holds its own enum, directly or through tuples and other enums, is boxed by the compiler (0.3.1), so `Tree` above needs no link class and keeps value semantics. An activation array cannot be kept in such a payload (`E0451`).

## Classes

<!-- example: check -->
```neura
let LogEntry = class (
    export last message: string;              // assigned once by every init
    export let level: string = "INFO";        // field with initializer
    let sequence: int = 0;                    // private, reassignable

    export let init = func(text: string) {    // constructor
        message = text;
    } or func(text: string, entry_level: string) {
        message = text;
        level = entry_level;
    };

    export let format = func -> string {
        return "[" + level + "] " + message;
    };

    export let renumber = func(value: int) -> LogEntry {
        instance.sequence = value;            // `instance` is the receiver
        return instance;
    };
);

let entry: LogEntry = new("started");         // target-typed new: the annotation names the class
let warning = new LogEntry("disk", "WARN");   // nothing names it: write the class
let line = warning.format();
```

- Every member in a class body ends with `;`, including a method whose block body ends at `}` (`};`). Fields and methods are private unless `export`ed.
- Inside methods, fields and methods are in scope unqualified; `instance` is the receiver when no other binding has that name.
- A class without `init` gets a zero-argument constructor (if its base can be built with none), and code can set exported fields after `new`.
- Reading a field before anything stored to it traps at run time (`read of an uninitialized field`).
- `new` with the wrong arguments: `expected 2 argument(s)`. Several standard library classes have private constructors (a `Seal` parameter): use their module's `create`/`of` functions.

## Fields, accessors, construction, and anonymous records

These are covered in full, with their rules and error codes, in [classes.md](classes.md). In short:

<!-- example: check -->
```neura
let Gauge = class (
    export last unit: string = "C";           // set once: read-only outside
    export let readings: int = 0;             // changed by the class, read by callers
        | get: readings;

    export let level: int = 0;                // checked on every write from outside
        | get: level;
        | set: {
            if (value < 0) {
                trap_with_message("level must not be negative");
            }
            level = value;                    // inside the class: the storage
        };

    export let record = func(reading: int) {
        readings++;
        level = reading;
    };
);

let gauge: Gauge = new;                       // target-typed new
const bump = func -> int {
    gauge.level = 5;                          // calls the setter: no call syntax
    gauge.record(7);
    return gauge.readings;                    // calls the getter
};

let low: Gauge, high: int = new, 10;      // a multiple declaration
let point: record (x: int, y: int) = record { x: 0, y: 0 };  // an anonymous record
```

- `obj.field` and `obj.field = v` call the accessors from outside the class; inside it a bare name is the storage. Get-only fields are read-only outside (`E0510`).
- `= new;` / `= new(args);` construct the type the annotation, assignment, result type, or parameter names; `let a = new;` is `E0420`.
- `record (x: int, y: int)` is an anonymous record type, the same type wherever the same fields are written in any order; `record { x: 0, y: 0 }` is a value of it, and `with(point) { x: 1 }` a copy with a field replaced. A `class ( ... )` body in a type position is retired (`E0298`).

## Static members and singletons

<!-- example: check -->
```neura
let Limits = class (
    export static const Max = 100;
    export static let calls: int = 0;                  // starts at 0

    export static const record = func -> int => ++calls;

    export static let Label = class (                  // nested type
        export let text = "limits";
    );
);

let first = Limits.record();
let label = new Limits.Label();
let cap = Limits.Max;

export const counter = singleton (                       // exactly one instance
    let index = 0;

    export const next = func -> int => index++;
);

let ticket = counter.next();
```

- Static fields belong to the declaring type and initialize on first active use (construction, static call, static field write, or reading a runtime-initialized static). A static field needs an initializer unless its type is optional (`T?`), which starts absent (E0595).
- Static functions cannot use instance members without an explicit instance, and a generic class's statics cannot use its type parameters.
- A `singleton` is constructed before `main`, cannot be subclassed, built with `new`, or destroyed, and may implement interfaces. Use it as both a value and a type name.

## Inheritance and abstract classes

<!-- example: check -->
```neura
let Renderable = class (
    export let render = func -> string;               // bodyless: abstract requirement

    export let framed = func -> string {
        return "[" + render() + "]";                  // dispatches to the override
    };
);

let Text = class:Renderable (                         // `class:Base`
    export let value: string = "";

    export override let render = func -> string {
        return value;
    };
);

let Alert = class:Text (
    export let init = func(text: string) {
        super.init();                                 // first statement
        value = text;
    };

    export override let render = func -> string {
        return "Alert: " + value;
    };
);

const display = func(item: Renderable) -> string => item.framed();
let shown = display(new Alert("Attention"));          // "[Alert: Attention]"
```

- One base class; any number of interfaces (`class:Base implements A, B ( ... )`).
- An override must match the inherited parameter and result types exactly and uses `override let` / `override const`.
- A class with an unimplemented bodyless method is abstract and cannot be instantiated; concrete subclasses implement every requirement.
- The base class must be non-generic. Generic methods cannot override or be overridden.

## Interfaces

<!-- example: check -->
```neura
let Comparable = interface<T> (
    let compare_to = func(other: T) -> int;
);

let Named = interface (
    static const Unknown = "unknown";                 // interface constants are static
    let name = func -> string;
    let greeting = func -> string => "Hello, " + name();   // default body
);

let Labeled = interface:Named (                       // interface inheritance
    let label = func -> string => "<" + name() + ">";
);

let Rank = class implements Comparable<Rank>, Labeled (
    export let value: int = 0;
    export let title: string = Named.Unknown;

    export let compare_to = func(other: Rank) -> int {
        return value - other.value;
    };

    export let name = func -> string => title;        // must be exported
);

const best = func<T: Comparable<T>>(a: T, b: T) -> T => if (a.compare_to(b) >= 0) a else b;

const pick = func -> string {
    let low: Rank = new;
    let high: Rank = new;
    high.value = 5;
    high.title = "five";
    let shown: Labeled = best<Rank>(low, high);
    return shown.label() + " " + shown.greeting();
};
```

- Interface members are written with plain `let` (no `export`), as signatures or with default bodies. The implementing class **must `export`** each member it supplies.
- A class method with a matching signature beats an interface default. Independent inherited defaults for the same method require the class to declare that method itself, without `override`.
- Interfaces work as types of bindings, parameters, results, collection elements, and bounds. Calls dispatch on the concrete class. `x is Interface` tests a reference.
- Leaving a requirement bodyless in the class makes the class abstract.
- For the module-level counterpart (a module that declares required functions and another module that implements them), see [modules.md](modules.md#module-interfaces-and-inheritance).

## Generics

<!-- example: check -->
```neura
const identity = func<T>(value: T) -> T {
    return value;
};
let name: string = identity<string>("Neura");          // type arguments are required

let Pair = class<A, B> (export let first: A, export let second: B);

let Box = class<T> (export let value: T) (
    export let pair = func<U>(other: U) -> Pair<T, U> {  // generic method
        let result: Pair<T, U> = new(value, other);      // target-typed new
        return result;
    };
);

let Shape = interface (
    let area = func -> float64;
);

const largest = func<T: Shape>(items: List<T>) -> float64 {   // bound
    let best = 0.0;
    for (let item in items) {
        if (item.area() > best) {
            best = item.area();
        }
    }
    return best;
};

let box: Box<int> = new(7);
```

- Type arguments are never inferred: `identity(7)` fails with `expected 1 type argument(s)`.
- Bounds: `<T: Shape>`, several parameters `<K, V>`, intersections `<T: [Comparable<T>, Iterable<int>]>`. A bound gives the body access to the bound's interface.
- An unbounded `T` supports only what every type supports (assignment, passing, `==` as on the type argument, `.equals()`, `to_string`, `hash_code`); `===` on it is E0597. `new T()` is invalid.
- Every instantiation is specialized at build time. `Box<Alert>` is not a subtype of `Box<Renderable>` (no variance).
- Primitive references cannot be type arguments.

## The umbrella `class` type, `nil`, `is`, and `as`

<!-- example: check -->
```neura
let LogEntry = class (
    export let message: string = "";
);

let entry: class = new LogEntry();       // any instance fits `class`
let missing: LogEntry? = nil;            // nil: the absent value of an optional, T?

const use = func {
    if (entry is LogEntry) {             // runtime type test
        let exact = entry as LogEntry;   // checked cast; traps if incompatible
        exact.message = "ready";
    }
    if (missing == nil) {
        missing = new LogEntry();
    }
};
```

- Every type is never absent; `T?` (the same type as `Std.Core.Optional<T>`) adds absence, and `nil` is its absent value. A `T` lifts to `T?` where one is expected.
- A member of a `C?` is read through `?.`, a test that narrows it (`if (x != nil)`, `if (x)`), or `as C`, which traps when it is absent (status 139).
- Every class has `equals(other: class) -> bool`, `hash_code() -> uint32`, and `to_string() -> string`; the defaults use identity and a name such as `Shapes.Circle#3`.

## Conversions

A class converts to another type by conforming to `Convertible<T>` and declaring `convert`; a class may list it for several types, and its `convert` alternatives then differ by result alone:

<!-- example: check -->
```neura
import { Convertible } from Std.Core.Convertible;

let Reading = class implements Convertible<int16>, Convertible<int64>, Convertible<string> (
    let value: int16 = 0;

    export let init = func(initial: int16) {
        instance.value = initial;
    };

    export let convert = func -> int16 => value
        or func -> int64 => value as int64
        or func -> string => value.to_string();
);

const accept = func(value: int64) -> int64 => value;
let reading = new Reading(7);
let wide = reading as int64;            // calls convert
let passed = accept(reading as int64);  // an argument is converted only with 'as'
let text = reading as string;
```

Nothing is converted implicitly: an argument, an assignment and a return need `as T` (an argument without it is E0584). `let.as T = func` is retired (E0223). `is` always tests the reference type, never a conversion.

## Primitive references

`&T` (for `bool`, integers, floats, `string`) is a non-null alias to mutable storage:

<!-- example: check -->
```neura
const increment = func(value: &int) {
    value += 1;                        // writes through to the caller's variable
};

let count: int = 10;
let alias: &int = &count;
increment(&count);                      // pass the variable itself
increment(&alias);
alias = 20;                            // count is now 20
```

Write `&` before the place in an argument, a `&T` initializer, a value returned from a `&T` function and the constructor's first assignment to a `&T` field, `alias = &seed;` (E0286 without it), and before a reference already held; a reference that a call returns takes none. A plain argument that a by-value overload takes needs none, and `&` selects the `&T` overload. The argument must be a mutable place (local, parameter, global, field) or another reference of the same type; literals, temporaries, collection elements, and `const` bindings are rejected. Reference declarations need initializers. A function may return `&T` to a local; the storage stays alive.

## Primitive companions

A primitive value gets the functions of its standard library companion module (`Std.Core.Int32` for `int32`, `Std.Core.String` for `string`, `Std.Core.Float64`, `Std.Core.Bool`, ...) as members when the function's first parameter has that type:

<!-- example: check -->
```neura
let score: int16 = -7;
let magnitude = score.abs();                 // Std.Core.Int16.abs(score)
let parsed = int32.parse("42");              // Result<int32>, type-qualified call
let biggest = int64.max(3, 9);
let suffix = "préfixe".substring(4);
let padded = 7.to_string().pad_start(3, "0");
```

No import is needed for this member syntax. Import the module when you need its constants or want qualified calls: `import Std.Core.Int32 as int32s;` then `int32s.Max`.

## Object lifecycle

<!-- example: check -->
```neura
let Resource = class (
    export let name: string;

    export let init = func(label: string) {
        name = label;
    };

    let deinit = func {                    // runs on `destroy`, most-derived first
        // release what this class owns
    };
);

const use = func {
    let handle = new Resource("cache");
    destroy handle;                        // ends the object's life for every alias
};
```

- Memory is garbage collected (cycles included). The collector never runs `deinit`; only `destroy object;` does. Use `destroy` (or a resource's `close()`) when cleanup has visible effects.
- Using a destroyed object traps (`invalid reference handle`). Singletons cannot be destroyed.

## Type overlays

A type definition gives an existing type another name. It is an alias, not a new type:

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

## Tags

A `.` tag on the lines above a declaration tells the compiler how to treat it; [tags.md](tags.md) has the catalogue.

<!-- example: check -->
```neura
/// Doc comment first, then the tags, then the declaration.
.[Since("0.2.0")]
const Temperature = class (
    export last celsius: float64;

    export const init = func(degrees: float64) {
        celsius = degrees;
    };

    .NoDiscard
    export const to_fahrenheit = func -> float64 => celsius * 9.0 / 5.0 + 32.0;
);
```

Use `.Pure`, `.NoAlloc`, `.NoTrap` and `.Total` for checked function properties. Use `.MaxSteps(steps: 100)` for a per-call limit. A provider inherits the conditions and laws of its module contract. See [tags.md](tags.md) for the complete list. Write `sealed` and `synchronized` as modifiers before `let`. Reserved tags such as `.Memoize` and `.Test` are `E0908`. Tags cannot precede statements or destructuring (`E0909`).

## Documentation comments

<!-- example: check -->
```neura
/// @brief Doubles an integer.
/// @param value The input to double.
/// @return The result of adding the input to itself.
const twice = func(value: int) -> int => value + value;
```

`///` lines directly above a declaration, or above its tags, form its documentation (Doxygen-style `@param`, `@return` are recognized). A blank line or `//` comment ends the block. `neura docs file.nra` exports the documentation as JSON; `neura docs --doxygen` is a Doxygen input filter.
