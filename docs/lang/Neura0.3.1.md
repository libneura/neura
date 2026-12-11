# Neura 0.3.1 Specification

Neura 0.3.1 extends the networking library and host providers introduced in 0.3.0. HTTP/3 transport, QPACK and MASQUE operations are deferred and return typed `Unsupported`. General QUIC, gRPC, `Std.Net.Realtime` and `Std.Net.Mesh` are available within the limits listed under [Standard library completion and its exceptions](#standard-library-completion-and-its-exceptions), and some cryptography providers remain subject to qualification.

The release aims to verify this memory-safety property end to end.

### "Every valid, safe Neura program must be unable to access memory outside a live, authorized allocation, regardless of its inputs or execution schedule."

The words of the property mean the following for 0.3.1.

- **Safe.** A run is safe when native code cannot run in it. That holds when either of these is true:
  - the image has no `NATV` or `CALB` section and imports no `neura.ffi.*` service, which is the case for every program that uses neither `Std.DynamicForeign` nor a C import; or
  - the run has the native capability denied (`--deny-native` or `--deny-all`). The native group is granted by default, so a run that must be safe and does not know its image should deny it. With the capability denied, every `neura.ffi.*` request is answered as denied and the library traps, so native code never runs.

  JIT machine code, which Tier 2 and Tier 3 generate from the image, is not native code in this sense. It is inside the trusted base, and `--deny-native` leaves it on. C imports and `Std.DynamicForeign` are outside the property. [Foreign interop](ForeignInterop.md)
- **Live, authorized allocation.** At the image level, an access is authorized when its handle names a live entry of the running heap whose kind and type are compatible with the access, reached through the checked lookup. The runtime enforces that for every image, including one built by hand. The stronger claim, that a program built by the compiler reaches only what its references allow, is **argued and not verified**. Reflection cannot reach a library-internal declaration: `Std.Reflect` sees the standard library as the program's source does, so it does not construct, read, write or call a declaration that source could not name ([Reflection universe](../design/Reflect030.md#the-descriptor-model)).

**A limit: NeuraIR inputs.** A `.nir` file, built directly or imported, is trusted like source for the standard library's own invariants: its checks leave routes by which a crafted file can still obtain a value of a library-internal type ([NeuraIR](../Project.md#neurair-and-optimization)). Build or import a `.nir` only from a source you would trust with source code.

The release also adds language features and one new standard library module, `Std.Core.Pointer`.

## Typed numeric literals

A numeric literal may contain `'` between digits, and it may end in a type suffix. The marks make a long value easier to read. The suffix fixes the literal's type, so the literal no longer takes the type of its context.

<!-- example: fragment: run this body after introducing the import aliases from Construction -->
```neura
let x = 120'000'000u64;
let y = 64'000s32;
let z = 100s16;
let w = 13.885f64;
```

`x` is `uint64`, `y` is `int32`, `z` is `int16`, and `w` is `float64`. A suffix names a width, not an alias: `s32` is `int32` (and therefore also `int`), and there is no suffix that means the names `int`, `byte`, or `float` by themselves.

| Suffix | Type |
| --- | --- |
| `s8`, `s16`, `s32`, `s64` | `int8`, `int16`, `int32`, `int64` |
| `u8`, `u16`, `u32`, `u64` | `uint8`, `uint16`, `uint32`, `uint64` |
| `f16`, `bf16`, `f32`, `f64` | `float16`, `bfloat16`, `float32`, `float64` |

An integer suffix applies to an integer literal. A float suffix applies to a floating-point literal, and also to a literal written with only integer digits, which is then a value of that float type (`1f32` is the `float32` value 1). An integer suffix on a literal that has a fraction or an exponent is a lexical error, as is an unknown suffix.

`'` is ignored when the compiler reads the value. A mark must sit between two digits of the same digit group: the integer part, the fraction, or the exponent. It must not start or end a group, repeat (`1''0`), or sit next to `.`, `e`, `E`, a sign, or the suffix. `120'000'000` is 120000000. The existing range and rounding rules still apply, so `300u8` and `-1u32` are compile-time errors, and a float suffix is rounded once into that format.

A literal with no suffix is unchanged: it takes the expected numeric type, or `int32` / `float64` when the context does not name one ([Numbers](Numbers.md)).

## If initializers

An `if` condition may open with one `let` declaration, a `;`, and then the condition. The declaration is evaluated once, before the condition. Its names are in scope in the condition, the `if` body, and the `else` body, and nowhere after the statement. The declaration may bind one name or destructure, and it follows the ordinary rules for `let`. The text after `;` is a condition under the same rules as a condition written on its own.

<!-- example: fragment: run this body after introducing the import aliases from Construction -->
```neura
import Std.Io.Console as console;

let bytes: uint8[] = [104, 105];

if (let (valid, text) = string.from_utf8(bytes); valid) {
    console.println(text);
}
```

`string.from_utf8` returns `(bool, string)`. The condition reads `valid` from that pair, and `text` is available only when the branch that uses it is inside this `if`. An `else if` may carry its own initializer. `while` does not take one.

## Nil conditions

A condition is a `bool`, or an optional class or interface reference, `C?` ([Optional types](Types.md#optional-types)). An optional reference is true when it is present and false when it is absent. `if (!val)` is the absence test: its body runs when `val` is `nil`, the same way `if (!pointer)` runs when `pointer` is `NULL` in C. `if (val)` runs only when `val` is present. A class type without `?` is never absent, so it is not a condition (E0403).

A nil condition narrows as `val != nil` does: inside the body of `if (val)`, `val` has the type `C`. The same holds in the `else` body of `if (!val)`, and in the code after such an `if` when its body always leaves through `return`, `break`, `continue`, or a trap. Optimized builds can omit the separate receiver nil test after proving the use again in the final program. Pass `--no-nil-check-elision` to keep that test for comparison.

<!-- example: check -->
```neura
let Entry = class (
    export last message = "ready";
);

const message_or_empty = func(val: Entry?) -> string {
    if (!val) {
        return "";
    }
    return val.message;  // val is an Entry here
};
```

Narrowing applies to a local or a parameter, and to a `last` or `const` field read through a path that no call can change ([Narrowing](Types.md#narrowing)). A `let` field, a reassignable module binding, a closure field, or a read that can invoke an accessor is not narrowed: test a local copy, for example `if (let value = self.field; value) { ... }`. Assigning to the narrowed binding ends the narrowing. When execution can reach a read from more than one branch, each path must establish that the binding is present.

Numbers, strings, enums, and optionals of other types are still not conditions; test them with `!= nil`. `and` and `or` still require `bool`. A reference becomes a `bool` through `!` or a comparison, and that `bool` can then be combined with `and` or `or`.

<!-- example: check -->
```neura
import Std.Io.Console as console;

let LogEntry = class (
    export last message: string;

    export let init = func(text: string) {
        message = text;
    };
);

let val: LogEntry? = nil;

if (!val) {
    console.println("nil");
}

if (val) {
    console.println("live");
}
```

`val` is `nil`, so `!val` is true, the first body prints `nil`, and the second body does not run. After `val` is assigned an instance, `if (val)` runs and `if (!val)` does not. A comparison such as `val == nil` remains an ordinary `bool`.

### Never-absent types

A class or interface type is never absent, and `T?` is its optional ([Optional types](Types.md#optional-types)). A `match` arm may be the `nil` pattern, and an arm that matches the present case narrows its subject. A derived JSON codec omits an absent `T?` field and reads a missing member or `null` as `nil`, and a `T??` field writes its present-but-absent value as `null` ([Deriving a JSON codec](Types.md#deriving-a-json-codec)). A C import maps a pointer to `MemorySegment?`, absent for the null pointer, and a pointer declared `_Nonnull` to `MemorySegment` ([C imports](ForeignInterop.md#c-imports)).

### Nil defaults on generic optionals

A parameter whose type mentions a type parameter may default to the literal `nil` when its type is optional, such as `Node<T>?` or `T?`. Other defaults on types that depend on a type parameter are `E0226`. See [Default values](CoreLanguage.md#default-values).

### Definite initialization

A constructor assigns every field that has no initializer and whose type is not optional, `let` fields and value types included, on every path ([E0446](../diagnostics/E0446.md)); a static field of such a type has an initializer ([E0595](../diagnostics/E0595.md)). Until the fields are assigned, `instance` is partly constructed and may only assign and read them ([E0593](../diagnostics/E0593.md)), and the constructor of a class that is not `.Final` lets no code a subclass can supply run on `instance` ([E0594](../diagnostics/E0594.md)). See [Definite initialization](ObjectLifecycle.md#definite-initialization).

**A limit: callees in a `.nir` artifact.** E0594 reads the bodies of the functions a constructor gives `instance` to. A function of an imported user `.nir` artifact has no body to read, so giving it `instance` from the constructor of a class that can be subclassed is refused even when it would be safe; pass `instance` after construction instead.

## Dot tags

A tag may be introduced with `.` instead of `#`. The two spellings mean the same thing in every position a tag is allowed ([Tags](Tags.md#syntax)): before a declaration, before an enum variant's name, and before a parameter's name.

```text
tags  := ( sigil tag | sigil '[' tag (',' tag)* [','] ']' )+
sigil := '#' | '.'
```

<!-- example: fragment: run this body after introducing the import aliases from Construction -->
```neura
.Pure
export let area = func(width: int32, height: int32) -> int32 => width * height;

.[Deprecated(as_of: "0.3.1", reason: "use area"), NoDiscard]
export let size = func(width: int32, height: int32) -> int32 => width * height;
```

`.Pure` is `#Pure`, and `.[A, B(...)]` is `#[A, B(...)]`. Everything after the sigil is unchanged: tag names, arguments, groups, stacking, documentation comments among tags, and every rule about which declaration a tag may sit on. The two spellings may be mixed in one file and in one stack of tags. A tag written either way is the same tag to the compiler, so the checks, the diagnostics, NeuraIR, `neura docs` output, and the emitted image do not depend on the spelling.

No expression or statement starts with `.`, so a `.` where a declaration, a variant, or a parameter may begin always opens a tag. A `.` after an operand is still member access, and a member access continued on the next line (`value` on one line, `.name()` on the next) is unchanged.

Whatever is an error with `#` is the same error with `.`: a dot tag before a statement that takes no tags is `E0909`, and an unknown or misspelled tag name is reported as it is for `#`. A `.` at the start of a declaration that is followed by neither a tag name nor `[` is a syntax error at the `.`.

Later in 0.3.1 the `#` sigil was retired: `#` before a tag is [E0272](../diagnostics/E0272.md), which `neura check --fix` rewrites to `.`, and `neura fmt --tag-style` was removed ([Tags](Tags.md#the-tag-sigil)). Diagnostics, `neura tags` and generated documentation print a tag as `.Name`.

## Modifiers

A declaration's modifiers are words before its `let`, `const` or `last`, in any order: `export`, `static`, `override`, `sealed`, `synchronized`, `extension`, `mut` and `proof` ([Modifiers](CoreLanguage.md#modifiers)). `neura fmt` writes them in that order. `virtual` and `override` stand before an accessor clause's `get` or `set`, `invariant` before `law`, and `reverse` before `rewrite`.

<!-- example: check -->
```neura
let Shape = interface (
    let area = func -> int;
);

sealed let Square = class implements Shape (
    export let area = func -> int => 4;
);
```

A word written twice, or a pair that does not combine, is [E0274](../diagnostics/E0274.md). The earlier dot forms, such as `let.override` and `get.virtual`, are [E0273](../diagnostics/E0273.md), and the tags `.Sealed` and `.Synchronized` are [E0294](../diagnostics/E0294.md); `neura check --fix` rewrites both into the words, which changes nothing else in the program. A member that only implements an interface's requirement takes no `override` ([E0591](../diagnostics/E0591.md)).

## Closed and open declarations

On a definition, `const` is closed and `let` open ([Closed and open declarations](CoreLanguage.md#closed-and-open-declarations)). A class declared `const` cannot be extended ([E0912](../diagnostics/E0912.md)), and a method declared `const` cannot be overridden or implemented ([E0913](../diagnostics/E0913.md)); `override const` overrides a method and closes it. The tag `.Final` is retired, as [E0234](../diagnostics/E0234.md); `neura check --fix` removes it and writes `const` as the class's or method's introducer. A definition that nothing can extend or override is written `const`: a function at file level, a static or extension function, the function members of a `const` class or module and of a singleton, an enum, a record and a singleton; `let` there is [E0582](../diagnostics/E0582.md), whose fix writes `const`. An interface, and an interface's requirement without a body, is written `let` ([E0583](../diagnostics/E0583.md)). `last` never introduces a function, a method or a type (E0582, no fix); a local function value may still be `last`.

<!-- example: check -->
```neura
let Shape = class (
    export let area = func -> int => 0;
);

const Square = class : Shape (
    export override const area = func -> int => 4;
);
```

## Class headers

A class may declare its fields and its one constructor in a header, the grammar of a record's: `class (export x: int, let label: string = "")` ([Class headers](Types.md#class-headers)). The body follows and is optional, and `implements` stands between them. A class with a base has no header. The constructor stores the components in order, and then the body's field initializers run, so they may read the components. The constructor shorthand `init = func(...) => set;` is retired, as [E0296](../diagnostics/E0296.md); `neura check --fix` writes the header, or the explicit `init` with one assignment per parameter where a header would change the class, and never changes who can construct it.

## Import statements

An import is a statement at the top of a file or directly in a module body ([Imports](Modules.md#imports)). It binds the last segment of its path, or the name after `as`; `import * from` and `import { ... } from` promote a module's exports, all of them or the listed ones; and `import extensions from` enables a module's extension functions.

<!-- example: check -->
```neura
import Std.Io.Console;
import Std.Core.Error as errors;
import * from Std.Core.Error;
import { Duration, of_seconds as seconds } from Std.Time.Duration;

let wait: Duration = seconds(2);
let kind: errors.ParseErrorKind = ParseErrorKind.Empty;
const greet = func {
    Console.print_line("hello");
};
```

Each statement makes the declaration that the expression form `import:Path` made, so a program builds the same image with either. The expression form, with `let.promote` and `let.extensions`, is retired: `import:` is [E0275](../diagnostics/E0275.md), whose fix writes the statements, and `let.promote` or `let.extensions` without an import is [E0273](../diagnostics/E0273.md). A listed name the module does not export is [E0711](../diagnostics/E0711.md), and a C header or an artifact without a selector imported without `as` is [E0712](../diagnostics/E0712.md). An import statement in a class, interface, record or singleton body is [E0704](../diagnostics/E0704.md); the expression form was accepted there. `promote` is no longer a keyword.

## `!` and `!is`

The Boolean negation is `!`, and a negated type test is `x !is T`, which narrows as `if (x !is name: T)` the way `is not` did ([Expressions](CoreLanguage.md#expressions)). `!is` is one operator: `!` touches `is`. The words are retired: `not x` is [E0277](../diagnostics/E0277.md) and `x is not T` is [E0291](../diagnostics/E0291.md); `neura check --fix` writes `!x` and `x !is T`, and a program builds the same image with either spelling. The `not` of a law's proposition is not affected.

## Comparisons written out

A comparison is written for each value, `x == 0 || x == 1`, and `x != 0 && x != 1` ([Comparison chains](CoreLanguage.md#comparison-chains)). The comparison chain `x == 0 or 1`, which compared one subject with several values joined by `or` or `and`, is retired: it is [E0292](../diagnostics/E0292.md), which lowering reports with its fix, and `neura check --fix` writes each comparison. It writes the subject again where reading it twice cannot be told from reading it once (a local, a parameter, a constant or a plain field read of one, compared with values that have no effect), and otherwise reads it once into `const chain_subject = ...;` before a statement that reads it first. A chain in a loop's condition, an `else if` or after another operand has no fix, and the help shows the constant to declare. A chain that went on with another comparison or mixed `and` and `or` was [E0210](../diagnostics/E0210.md); it is E0292 too, and E0210 is retired. The program built from the written-out comparisons is not the image the chain built, which kept its subject in a hidden local; it computes the same values with the same effects.

## References marked with `&`

A place bound as a reference is written with `&` before it ([Primitive references](Types.md#primitive-references)): an argument for a `&T` parameter, `increment(&count)`; the initializer of a `&T` binding or field, `const alias: &int = &count;`; a value returned from a function that returns `&T`, `return &total;` or `=> &total`; and the constructor's first assignment to a `&T` field, `alias = &seed;`, which binds it, while later assignments write through it without one. A reference already held is marked too, `increment(&alias)`, and a receiver never is. Without `&` such a place is [E0286](../diagnostics/E0286.md), which lowering reports with its fix, and `neura check --fix` writes the `&`. A plain argument that a by-value overload takes needs none, a reference already held included, and in an overload group `&` selects the `&T` alternative. This changes the meaning of a program written for 0.3.0 without a diagnostic: there, a reference already held, passed to an overload group with a by-value and a `&T` alternative, bound the `&T` one; it is now read by the by-value one, and `&alias` keeps the binding. `&` stands only at the start of an argument, an initializer, a returned value, an arrow body or the right side of an assignment; anywhere else it is [E0285](../diagnostics/E0285.md). A `&` before a value that is not bound as a reference is [E0293](../diagnostics/E0293.md), whose fix removes it, and one before something that is not a place, such as a call or a sum, is E0293 without a fix; E0293 is reported only when lowering reaches the end of the program, so an error that stops it stands alone. A program builds the same image with the marks as without them.

## Exclusivity

Two borrows of one call may not be one place or one inside the other ([Exclusivity](Types.md#exclusivity)), and such a call is [E0599](../diagnostics/E0599.md). A 0.3.0 program that passed one place twice to `&T` parameters, `add(n, n)` for `add(total: &int, amount: &int)`, compiled and aliased the two parameters; it now stops compiling, also when the call goes through a function value, a constructor, `super.init` or a variadic tail of `&T`. `neura check --fix` writes the `&` marks of [References marked with `&`](#references-marked-with-) everywhere else but leaves such a call as it is and reports E0599, because the marks would write the overlap. Where the callee only reads one of the two, pass it by value with a parameter that is not `&`; otherwise copy one place into a `let` binding, pass `&copy`, and assign it back after the call. Calls that pass two places through two bindings, `add(&a.count, &b.count)` even when `a` and `b` hold one object, and a borrow beside a class reference to the object that holds it, `bump(&c.count, c)`, compile and run as in 0.3.0.

A record's scalar `let` component, which 0.3.0 did not borrow (E0428), is borrowed now: `swap(&p.x, &p.y)` exchanges two components of `p` in place. A component of a `mut` method's own receiver passed with it, `point.translate(&point.x)`, is E0599: copy the component into a `let` binding first. A local `&int` binding takes a component too, `let r: &int = &p.x;`, though not one under an array or list element.

## Strings joined with `+`

Strings are joined with `+` and appended with `+=` ([String chains](CoreLanguage.md#string-chains)); `..` and `..=` make ranges only. The string chain `"Hello, " .. name` and the statement `line ..= "!";` are retired, as [E0287](../diagnostics/E0287.md), which lowering reports once per chain or statement; `neura check --fix` writes `"Hello, " + name` and `line += "!";`, and puts an operand written with `??` in parentheses. A chain with an operand that is not a string keeps its `E1100` and gets no fix, and one whose first operand is an integer is a range. A program builds the same image with either spelling.

## `if` expressions

A conditional value is written `if (c) a else b` ([Conditional values](CoreLanguage.md#conditional-values)), and a returned one `return if (c) a else b;`. An `if` expression stands wherever an expression does but at the start of a statement, an arm extends as far right as it can, and an arm that begins with `{` is [E0289](../diagnostics/E0289.md). The conditional operator is retired: `c ? a : b` is [E0278](../diagnostics/E0278.md), and `return if (c) -> a; else -> b;` is [E0279](../diagnostics/E0279.md); `neura check --fix` writes the new forms, and a program builds the same image with either spelling. A conditional used as a whole statement becomes an `if` statement.

## `return unless`

A return that happens only when a condition is false is written `return unless (g) v;` ([Return forms](CoreLanguage.md#return-forms)): the guard first, in parentheses, then the value, which a `void` function omits (`return unless (done);`, new in 0.3.1). The guard after the value, `return v unless g;`, is retired, as [E0280](../diagnostics/E0280.md); `neura check --fix` writes the new form, and a program builds the same image with either spelling. After `return`, `unless` begins a guard; directly before the `;` it is read as a name, so a binding called `unless` is reported where it is declared ([E0284](../diagnostics/E0284.md)).

## Tuples in parentheses

A tuple is written in parentheses ([Tuples](Types.md#tuples)): the type `(int32, string)`, the value `(1, "a")`, the destructuring `let (a, b) = pair;` and the pattern `(x, y)`. One element has a comma before `)`, `(int32,)` and `(7,)`, since `(e)` is a group; `()` is [E0204](../diagnostics/E0204.md), and `last (a, b) = ...` stays [E0536](../diagnostics/E0536.md). Square brackets are an array's. The bracket spelling of 0.3.0 is retired: a tuple type, destructuring or pattern in brackets is [E0276](../diagnostics/E0276.md), and a bracket literal that lowering makes a tuple is [E0288](../diagnostics/E0288.md), each with the fix that writes parentheses (none for the pattern `[]`, or for a literal that is also typed as an array), and a program builds the same image with either spelling. Compiler messages and what a program prints, `typeof`, reflection's type names and a tuple's `to_string`, spell a tuple as the source does: `(A, B)` and `(A,)`, a value `(1, a)` and `(7,)`.

## Multiple declarations and assignment

Several names are declared at once without parentheses ([Multiple declarations](CoreLanguage.md#multiple-declarations)): `let a, b = x, y;`, also with `const` and `last`, and a type follows its group of names, as parameters do, `let id: int64, name: string = get();`. The values are one per name or a single tuple, evaluated left to right before any name is bound, except at file level, where each global is initialized as its own declaration would be; `_` discards one, and `last a, b: int;` defers both. Several places are assigned at once ([Multiple assignment](CoreLanguage.md#multiple-assignment)): `a, b = b, a;` swaps. The places' receivers and indices are evaluated first, left to right, then the values, then the stores, in order. A trap before the stores leaves every place unchanged; a field place through an optional is E0592, as a single assignment's is, so no object is checked for nil when it runs; a trap at a store leaves the stores before it done. A list element is taken as its list and index, and its bounds are checked at its store. Only `=` assigns several places, and the same binding or field twice among them is [E0598](../diagnostics/E0598.md). Names in parentheses with one value each, `let (a, b) = x, y;`, are retired ([E0224](../diagnostics/E0224.md)); the fix writes `let a, b = x, y;`.

## Byte literals

A byte is written `b'A'` ([Byte literals](CoreLanguage.md#byte-literals)), a `byte` wherever it stands; it does not widen, so an `int32` is written `b'A' as int32`. The escapes are `\n`, `\r`, `\t`, `\0`, `\\`, `\'`, `\"` and `\xHH`; a `\u` escape is [E0261](../diagnostics/E0261.md).

## Characters

`char` is a built-in value type holding one Unicode scalar value ([Characters](Types.md#characters)), and `'A'`, `'é'` and `'\u{1F600}'` are its literals; the interim error for the character literal, E0290, is retired. `c as uint32` is the code point, and `u as char` traps with `invalid argument: not a Unicode scalar value` for a surrogate or a value above U+10FFFF. `==` and `<` compare code points, `hash_code()` is the code point, `to_string()` is the character in UTF-8, and a range `'a' .. 'z'` skips the surrogate block, its step counting scalar values. `Std.Core.Character` is the companion of `char`, so `c.is_letter()` reads as before; its class `Character` is retired ([E0587](../diagnostics/E0587.md)), and `neura check --fix` writes `char` for its name, `v as char` for `new Character(v)` and `(c as uint32)` for `c.code_point`. `scripts/migrate.py character-class` rewrote the repository. Without a diagnostic, `==` on two former `Character` objects compares code points instead of identity, a character in an `any` no longer matches a class arm, `typeof` names `char`, and a 0.3.0 character literal, an integer then, is a `char` where its use fixes no type; no automatic step rewrites such literals. A `char` is `Ordered<char>`, not `Comparable<char>`. NeuraIR 1.21 adds the type kind `char`, written only by a program that uses it; an `any` holding a `char` has the tag 15, and the image holds a `char` as one `uint32` word, so no tier knows the type.

## Literal conversions

A literal expression converted with `as` to an integer type or to `char` is checked when the program compiles ([Conversions](Numbers.md#conversions)): `300 as uint8`, `-1 as uint32`, `(200 + 100) as uint8`, `256.0 as uint8` and `55296 as char` are [E0424](../diagnostics/E0424.md), where 0.3.0 built them and trapped when they ran. A program that relied on that trap must take the value at run time, from a parameter or a named binding, to keep it. Literal arithmetic that traps, such as `1 / 0`, still traps when it runs. For `new Character(55296)`, `neura check --fix` declines its rewrite to `55296 as char` and says why.

## `using (const ...)`

A `using` statement binds its resource with `const`: `using (const name = value) { ... }` ([using](CoreLanguage.md#using)), and an annotation, `using (const name: Type = value)`, which the form had not accepted, gives the value an expected type. `let` or `last` there is E0220, with a fix that writes `const`. The form without the word is retired, as [E0282](../diagnostics/E0282.md); `neura check --fix` writes `const ` before the name, and a program builds the same image with either spelling.

## `with` copies

A copy of a record is written `with(source) { field: value, ... }` ([Copy construction](Types.md#copy-construction)), without `new`. The spelling with `new` is retired, as [E0283](../diagnostics/E0283.md); `neura check --fix` removes `new`, and a program builds the same image with either spelling.

## `loop`

A loop that repeats until a `break`, a `return` or a trap is written `loop { ... }` ([Loops](CoreLanguage.md#loops)), and a `while` after its block begins a statement of its own. `do` begins only the post-test loop `do { ... } while (c);`: a `do` block that no `while` follows is retired, as [E0281](../diagnostics/E0281.md); `neura check --fix` writes `loop` for the word, and a program builds the same image with either spelling. `loop` was reserved before it had a form.

## `List<T>` and the collection names

The built-in growable list is written `List<T>` ([Arrays and lists](Collections.md)): `List<string>`, `List<List<int>>`, `List<int>[]`, and `new List<int>([1, 2])`. `List` is a [built-in type name](Types.md#built-in-type-names), as `string` is, and no class, record, interface, tagged union, type alias, type parameter or import of a type may take a built-in type name ([E0589](../diagnostics/E0589.md)); 0.3.0 accepted a program's own `List`. The 0.3.0 suffix `T[list]` is retired, as [E0297](../diagnostics/E0297.md), so 0.3.1 rejects a program that still writes it; `neura check --fix` writes `List<T>`, and the program it gives builds the image that 0.3.0 built from the suffix spelling. Messages, `typeof`, reflection and the debugger print `List<T>`.

The library's hash collections take the short names: `HashMap` is now `Map` and `HashSet` is `Set`, and the interfaces that were `List`, `Map` and `Set` are `ListView`, `MapView` and `SetView` ([Map and Set](Collections.md#map-and-set)). The rename changes no behavior. A program that hashes keys a peer chooses uses `TreeMap` or `TreeSet`.
## Conversions with `Convertible<T>`

A class converts to `T` by conforming to `Convertible<T>` from the new module `Std.Core.Convertible` and declaring `convert` ([Conversions](Types.md#conversions)); `value as T` calls it, and a class may list `Convertible` for several types, whose `convert` alternatives differ by result alone. A derived class inherits its base's conversions, adds its own and overrides the base's with `override`. A conversion to the class itself, one of its bases or an interface it implements is [E0588](../diagnostics/E0588.md), since `as` reaches those without user code. A record does not conform yet: it has no methods until value records have bodies. The declaration `let.as T = func -> T => ...` and its `or as U` alternatives are retired, as [E0223](../diagnostics/E0223.md), which the parser reports once per class; `neura check --fix` lists the conformances in the class header, renames the conversions `convert` in one overload group and imports `Convertible`. An argument is no longer converted where it is passed: one that was is [E0584](../diagnostics/E0584.md), reported by lowering, and `neura check --fix` writes `as T` after it. E0512 is retired. A program converted by the fixes runs as it did; its image lists the conformances in the class's interface table, so it differs from 0.3.0's there. A `.nir` file that holds a 0.3.0 cast is refused: rebuild the library from source.

## Laws

0.3.1 ships Phase 1 of [laws and mathematical proofs](../design/Laws031.md): module-level `law (...)` declarations with `| proof:` and `proof let`, checked at compile time and erased before optimization and circuit conversion. Phases 2 to 4 of that design stay on the roadmap. The design page records the grammar, the proof rules, the NeuraIR revision, the diagnostics, and what 0.3.1 must demonstrate.

## Recursive enums

A payload enum may hold itself, directly or through tuples and other enums, with no link class: `let Tree = enum (Leaf(int), Node(Tree, Tree));` builds, runs and compares as a value ([Types](Types.md#recursive-enums)). Each payload whose type holds its own enum is boxed: the enum keeps one word for it, which refers to a heap object holding the payload's words. The compiler writes a box only while it builds the value, so copies share boxes without any observable aliasing, and `==`, `.equals()`, `hash_code` and `to_string` give the results of the same value stored inline.

- **Which payloads.** Exactly those whose type holds the payload's own enum by value, decided on the specialized program from the containment graph, independently of declaration and link order. A program without such an enum gets the same image as before.
- **Cost.** Building a variant allocates one box for each boxed payload, which `--max-heap-cells` and `--stats` count in every tier as any allocation. Building, matching and copying take the same steps at any depth; a recursive function over the value, including the generated `equals`, `hash_code` and `to_string`, adds a frame per level and stops at `--max-frames`.
- **Tasks.** A recursive enum is transferable when its other payloads are. Its boxes are the fifth kind of object that tasks share ([Concurrency 8.1](Concurrency.md#81-monitors)), as `#Immutable` instances are, because nothing writes them after the value is built; a parallel item copies them.
- **Still rejected.** An array in a boxed payload, a global one included ([E0451](../diagnostics/E0451.md)), more than 64 value words with a box counting as one ([E0449](../diagnostics/E0449.md)), type arguments that grow at each instantiation ([E0808](../diagnostics/E0808.md), now with a size bound that stops them at once), and `derive json` of a recursive enum ([E0590](../diagnostics/E0590.md)). [E0448](../diagnostics/E0448.md) is no longer reported.
- **Formats.** No NeuraIR, NVR or trace format changes: boxes are ordinary object layouts and the existing allocation and field operations.

## Match

One `match` takes every pattern: integer, character, string and Boolean literals, variants, tuples, records by name and by position, type patterns `name: Type`, `Type` and `_: Type`, `nil`, guards and nesting, and checks coverage and reachability over all of them ([Match](Types.md#match)). `match.is` is retired ([E0299](../diagnostics/E0299.md)); `neura check --fix` writes `match`, and every arm keeps its meaning. A name in a sub-pattern that names a type is [E0499](../diagnostics/E0499.md), and a `_` arm after arms that cover every value is [E0491](../diagnostics/E0491.md), which `--fix` removes when the arm is a plain fallback. Floating-point literal, range and or-patterns are not part of 0.3.1 ([E0231](../diagnostics/E0231.md)). No NeuraIR or NVR format changes.

## Equality

`==` and `!=` compare values, and `===` and `!==` compare the identity of class and interface references ([Equality](Types.md#equality)). On a class or interface reference, `==` calls `equals`, whose default is identity, and `===` compares the references; before 0.3.1 it was the other way round. On a value, `===` and `!==` are [E0597](../diagnostics/E0597.md), since a value has no identity. `==` now compares tuples and payload enums part by part, where it was [E0413](../diagnostics/E0413.md), a float at any depth by IEEE 754, and `==` on a type parameter compares as `==` on its argument does.

A program written for 0.3.0 is migrated in two steps, in this order:

1. `neura check --swap-equality <files>` swaps the operator of every comparison of class or interface references in the files given, optionals of them and owners such as a `UniquePointer<T>` included: `==` becomes `===`, `===` becomes `==`, and the same for `!=` and `!==`, so that each keeps the meaning it had. `x === nil` on a reference becomes `x == nil`, the same test. It reads the program as 0.3.0 did, so the program must check as 0.3.0 code; `-I <root>` names the source roots of a program whose modules are in other directories, and `--dry-run` lists the swaps without writing them.
2. `neura check --fix --fix-only=E0597 <files>` rewrites `===` and `!==` on values: to `==` and `!=` where they compare the same way, and otherwise to `a.equals(b)` (`!a.equals(b)`), as for a float, a type parameter or a list. An optional of a float or a type parameter has no fix, and the diagnostic says what to write.

The swap is not idempotent: the text is valid before and after, so no diagnostic finds these comparisons, and a second swap would undo the first. Each file it rewrites therefore gets the line `// neura: equality 0.3.1` as its first line, after a UTF-8 byte order mark if the file has one, ending as the file's first line ends (LF when the file has no line break); every other byte of the file is kept, so each line keeps its own ending. The line is only the guard against a second run: the command reads a file whose first line is exactly that line, spaces and tabs after it allowed, as 0.3.1 code and leaves it as it is (`marked <file>`), and reads every other file of the program as 0.3.0 code, the standard library aside. A line among a file's leading comments that looks like the marker and is not, indented, below the first line, or with other text such as `0.3.10`, stops the run with its line and the reason (`refused <file> line <n> ...`), and nothing is written. A file cannot begin with a `#!` line ([E0272](../diagnostics/E0272.md)), so nothing comes before the marker but the byte order mark. A project migrated in part finishes in one more run, whichever of its files import which, and the line may be deleted once every file of the project is migrated. A file of the program that is not given, holds no marker and has comparisons whose meaning the swap would change is listed (`not given <file>: <n> comparisons change meaning ...`), with status 1, in a dry run as in a real one; the files given are still swapped as listed. Every file is written, or none: each new text goes to a temporary file beside its file first, and only when all are written are the files replaced, each keeping its permissions; a file that is read-only, or in a directory where no file can be made, stops the run before any file changes.

A file written for 0.3.1, or swapped by hand, without the line cannot be told from 0.3.0 code: the command would read it as 0.3.0 and swap it back. Give the command only files written for 0.3.0, and add the line to a file migrated by hand first. Where 0.3.0 rejects such a file, the program does not check and nothing is written; an error that the reading of 0.3.0 causes, `==` on a type parameter ([E0413](../diagnostics/E0413.md)) or `===` on an owner, which 0.3.0 read as a call of `equals` ([E0466](../diagnostics/E0466.md)), says that a file migrated by hand needs the line.

On a type parameter with a class or interface bound, `==` and `!=` compared references in 0.3.0 and now call `equals`: the swap lists such a site for a hand (`hand`, status 1), and identity is `===` on the operands held as the bound type (`const left: Key = a;`), which, by an interface bound, a class argument can be. `===` and `!==` there called `equals` in 0.3.0 and are E0597 now: by a class bound every argument is a reference, whose `==` calls `equals`, so the swap writes `==` and `!=`; by an interface bound alone they are left to step 2, which writes `a.equals(b)`, the call 0.3.0 made for every argument. An owner compared with `==` in a file that is already 0.3.1 code is [E0466](../diagnostics/E0466.md), since `equals` would take a copy of it, and the error's fix writes `===`.

## Nesting limits

A deeply nested or long-chained program is refused with a diagnostic; before, the compiler could crash with a host stack overflow at about 500 nested lambdas or a 1,000-term `1 + 1 + ...` chain, and how deep it got depended on the platform's default stack. Acceptance now depends only on the program's text ([Limits](CoreLanguage.md#limits)):

- **Syntax nesting, 4,096 levels** ([E0809](../diagnostics/E0809.md)), counted by the parser as the height of the syntax tree, so a long left-to-right chain such as `a + b + c + ...` counts one level per operator.
- **Lowering nesting, 6,144 levels** ([E0810](../diagnostics/E0810.md)): lowering's own nesting, in which declarations used before they are resolved nest inside the declarations that use them, and the nesting of the code it produces, in which the arms of a `match` count one level each.
- **One stack everywhere.** Every command that parses or lowers source (`neura check`, `build`, `emit-ir`, `prove`, `test`, `fmt`, `docs`, `lsp`, `rename` and `debug`) runs on a thread whose stack is 2 GiB on every platform, reserved and committed only as deep as a program reaches; when the system refuses the reservation, such a command fails and says what to raise, and the SDK commands that never compile run as before. Each limit uses at most a quarter of it in the deepest pass, in a release build and in a sanitized one.
- **Optimization.** The `inline-calls` pass leaves a function as written when inlining could take its code past the lowering limit; only `--stats` step counts show the difference.

## Standard library completion and its exceptions

Neura 0.3.1 completes the first networking slice in `Std.Net.Core`, `Dns`, `Socket` and `Tls`. The release notes list the deferred cryptography providers below.

| Exception | Rule in 0.3.1 |
| --- | --- |
| PKCS #11 hardware security modules, TPM, cloud key management services, and live collection of enclave evidence | A backend is supported once it passes end-to-end qualification on its device or service. Until then its provider returns a typed `Unsupported`, with no silent software fallback. Coverage that comes from an emulator is labeled as emulator coverage. |
| FN-DSA | Deferred until the final FIPS 206 and matching conformance vectors are available. Key generation, signing and verification all return a typed `Unsupported` result while the implementation is deferred. |

The software keystore and offline verification of attestation evidence are supported and are not exceptions.

`Std.Net.Http` supports server body I/O, native HTTP/1.1 and HTTP/2 client exchanges, HTTP/2 frames and HPACK. See [HTTP build options and capabilities](../runtime/NVM.md#http-client-services). HTTP/3, QPACK and MASQUE transport operations return typed `Unsupported` in 0.3.1. General QUIC runs within [the limits of the pinned stack](#limited-by-the-pinned-quic-stack). In `Std.Net.Realtime`, WebSockets and server-sent events work, and what needs an HTTP/3 stream (a WebSocket over HTTP/3, WebTransport session I/O) is a stub. `Std.Net.Mesh` is described in [Stdlib 11.4](Stdlib.md#114-stdnet). The internal DEFLATE, zlib and gzip implementation is in place ([Stdlib 13.1](Stdlib.md#131-stdencoding)). WebSocket permessage-deflate (RFC 7692), gRPC `gzip` and `deflate` compression, and compact JWE `"zip":"DEF"` use it. `H2Client` and `H2.serve_connection` run HTTP/2 connections in Neura, with an internal stateful HPACK and the Huffman code that QPACK shares; `Std.Net.Rpc.Grpc` runs gRPC over them (`Grpc.connect`, and `GrpcServer.serve` in a module of its own), with live client, server and bidirectional streams (`GrpcChannel.open_call`, `H2.serve_streams`), whole-call deadlines from `grpc-timeout`, and a limit on the connections served at once (`ServeSettings.max_concurrent`); fourteen of grpc-go 1.84's interop cases pass in both directions, run locally ([Stdlib 11.4](Stdlib.md#114-stdnet)). A gRPC deadline bounds every wait of a call on the monotonic clock, an h2c or TLS write included, though not computation between waits. `H2.hpack_*` still use nghttp2. Health `Watch` answers UNIMPLEMENTED in 0.3.1 (planned for 0.3.2); `Check` works. A server serves the streams of one connection in turn (head-of-line blocking per connection: a second request waits for the first request's handler, and a handler waiting for its own request body holds the others; a client that needs calls side by side opens one connection per concurrent call, and the fix is planned for 0.3.2); concurrent streams across tasks wait for the TLS read/write halves.

Direct TLS uses OpenSSL 4.1.0. On Windows, the CI job "Build and test (Windows x86-64, TLS and HTTP/2)" runs the Winsock TLS, DTLS, HTTP/1.1 and HTTP/2, RPC and QUIC tests and the locked-memory provider test (`host-windows-secret-memory`, including a refusal under a real working-set quota). What stays unverified there is guest-generation polling on a restored virtual machine: the test only checks that two reads of `neura.process.generation` agree, because a CI runner's counter cannot move, so no test shows the generation changing after a restore. The job runs on every pull request, but the Tier 1 status check does not yet require it, and DTLS interoperability with OpenSSL's command-line tool is reduced there (see [Windows native build](#windows-native-build)). Generic secret locking protects the retained encoded representation with Linux page locking and dump exclusion or Windows `VirtualLock` with Windows Error Reporting memory exclusion. The original value and its aliases use ordinary program storage.

### DTLS 1.3 limitations

`Handshake.dtls13` uses the OpenSSL 4.1.0 DTLS listener with address cookies, peer certificate validation and an absolute deadline. The adapter moves datagrams through the caller's bound UDP socket. The upstream release lists these limitations:

- [#32878](https://github.com/openssl/openssl/issues/32878). An incoming KeyUpdate can clear other unacknowledged post-handshake records from the retransmission queue. Neura disables session tickets on this transport and exposes no session resumption API.
- [#33277](https://github.com/openssl/openssl/issues/33277). A permanent listener receive error can appear as a request for more input. Neura handles UDP socket errors in the datagram adapter, preserves failures on the OpenSSL error stack and bounds engine waits by the operation deadline.
- [#33278](https://github.com/openssl/openssl/issues/33278). A retryable listener write can be reported as a syscall error. Neura drains a full datagram BIO and retries when OpenSSL and the BIO both request a write retry and the error stack is empty.
- [#33242](https://github.com/openssl/openssl/issues/33242). A server can abort a handshake after receiving an early acknowledgment of its first flight. The application receives a handshake error.

[OpenSSL 4.1 release notes](https://openssl-library.org/post/2026-10-23-openssl-41-final-release/)

### Limited by the pinned QUIC stack

`Std.Net.Quic` runs on OpenSSL 4.1's QUIC implementation, the owner's choice for 0.3.1. That stack has no public interface for the features below, so each returns a typed `Unsupported`, with no silent fallback. A second QUIC implementation that could provide them is a candidate for a later release.

- RFC 9221 datagrams: `QuicConnection.send` and `receive`, and a configuration with `max_datagram_frame_size` above 0.
- Application-directed connection migration (`QuicConnection.migrate`). A peer's NAT rebinding is not survived either: in a probe of the stack, the server kept sending to the client's old address.
- A transport congestion controller other than the stack's NewReno.
- 0-RTT early data.
- Initial stream limits other than the stack's default of 100.

Session resumption works without 0-RTT. A session ticket is a credential: a resumption sends no certificate, so anyone who can supply the ticket's bytes can resume against a server holding the matching key, and the resumed connection's server identity is the one from the ticket's original handshake. Store tickets with the same protection as private keys and load them only from storage the program trusts.

The library's 0-RTT replay filter (`Std.Net.Quic.ReplayFilter`) is state that a program drives itself; the transport does not use it. It refuses early data for one replay window after it is created, or after a restart unless it is restored from a snapshot the stopped server took ([Stdlib 11.4](Stdlib.md#114-stdnet)).

DNS over QUIC (`Std.Net.Dns.DoqTransport`), a stub in 0.3.0, runs on the same stack: each query is one connection and one stream of the general QUIC provider, so it overlaps other tasks and is cancelled by its scope; each of its waits has its own limit (see [Stdlib 11.4](Stdlib.md#114-stdnet)).

One behaviour of the stack is documented, not refused: when a peer stops processing its connection, a pending `QuicStream.finish` (or another waiting call) can end with the peer-close error (`quic.connection_closed`, application error 0) rather than `TimedOut`. The lane's servicing control showed it; the cause inside OpenSSL was not investigated.


## Windows native build

From 0.3.1 on, Windows is a supported platform in its own right, not only through WSL 2. Every release publishes a native Windows archive. Every later release must keep it building, tested, and published, with the same gates as the Linux and macOS archives.

### Install

On Windows 10 and 11, one command in PowerShell installs Neura. It has the same copy-and-paste form as `install.sh`:

```powershell
irm https://github.com/libneura/neura/releases/latest/download/install.ps1 | iex
```

`install.ps1` follows the same rules as `install.sh`:

- It downloads the archive for the machine's architecture from the release.
- It checks the archive's SHA-256 against the release metadata before unpacking it, and stops on a mismatch.
- It writes only under the install root, `%LOCALAPPDATA%\Neura` by default, and needs no administrator rights.
- It accepts the same choices as `install.sh`: a version or channel, the SDK or the runtime-only product, and the install root.

The one difference from `install.sh`: to keep install a single command, it adds the `bin` directory to the user's `PATH`, in the user environment only, never the machine environment. `-NoPathUpdate` skips that step. The script can be downloaded and read before it is run, as `install.sh` can. It must run under Windows PowerShell 5.1 and PowerShell 7.

After install, `neura update`, `neura uninstall`, the SDK/runtime split, and `neura doctor` behave as on Linux. An existing WSL install is unaffected.

### Targets and parity

- `x86_64-windows-msvc` is required, and it is the only spelling in Neura's release and update metadata. The Clang spelling `x86_64-pc-windows-msvc` stays accepted where it already is, at the foreign-function boundary. `aarch64-windows-msvc` is published when it passes the same gates. Otherwise it is listed as not yet supported.
- Every language feature, standard library package, and tool that exists on Linux exists on Windows. Where Windows needs a different host mechanism, the behaviour seen from Neura code is the same:
  - entropy: `BCryptGenRandom`;
  - locked memory: `VirtualLock`;
  - I/O readiness: IOCP or `WSAPoll`, instead of epoll and io_uring;
  - request workers: `CreateProcess` instead of the fork-based zygote;
  - file paths and line endings.

  A host feature that Windows cannot provide is a documented, typed `Unsupported` result. It is never a crash or a silent difference.

  Windows limits of 0.3.1:
  - **PostgreSQL:** the PostgreSQL provider of `Std.Data.Sql` is not built on Windows. Configuring with `NEURA_ENABLE_POSTGRES` there stops with an error, and at run time the provider reports that it is unavailable. SQLite works on Windows as elsewhere.
  - **TLS and HTTP/2:** the server listeners' TLS adapter and HTTP/2 build on Windows from the pinned OpenSSL 4.1 and nghttp2 (`cmake/windows/server-components.cmake`). The CI job "Build and test (Windows x86-64, TLS and HTTP/2)" runs their tests on every pull request. One check is reduced there: DTLS interoperability with OpenSSL's command-line tool is checked only as far as the handshake and the answer.
- Native tier-3 code generation either supports the Windows x64 calling convention or declines to tier 2 on Windows. Both paths must give identical results under the runtime-identity and tier-boundary gates.
- Apps:
  - `neura build --target web|server|desktop` and `neura run` work on Windows;
  - `neura package` produces a Windows desktop package (`.zip`, and `.msix` once trusted signing and a clean Windows install both pass), replacing the 0.3.0 E1033 refusal;
  - the browser runtime is tested in Edge and Chrome on Windows.
- The editor extension and the debugger work against the native Windows install.

### Verification

- The final 0.3.1 release requires verified Authenticode signatures on the Windows executables, DLLs, and installers ([code signing](../CodeSigning.md)). Implementation and release candidates may proceed unsigned while the signing application is under review.
- CI builds and runs the full test suite on a Windows runner for every pull request and release.
- `qualify.ps1`, or `qualify.sh` running under PowerShell, checks the Windows archive: contents, size budget, install, update from the previous release, and uninstall.
- The lifecycle tests run against `install.ps1`: a fresh install, an update, a rollback, an uninstall, a path with spaces and non-ASCII characters, and a missing or corrupted download.
- Manual qualification runs on a real Windows 10 or 11 machine before each final release: install with the one-line command, a desktop app, a server app, and the VS Code extension.

## `Std.Core.Pointer`

## 1. Overview

`Std.Core.Pointer` introduces typed, memory-safe pointer abstractions for applications that require explicit control over references, ownership, object lifetimes, collection views, and concurrent access.

Unlike traditional pointer systems, Neura pointers never expose unrestricted memory addresses. They operate exclusively through managed references, compiler-validated ownership operations, and runtime-checked access.

The library must guarantee that safe Neura code cannot produce:

- Dangling references or use-after-free.
- Out-of-bounds memory reads or writes.
- Double-free or invalid deallocation.
- Unsafe pointer arithmetic.
- Invalid pointer type reinterpretation.
- Use-after-move of exclusively owned values.
- Mutable reference escapes that violate ownership or synchronization.
- Data races through the library's cross-task APIs.

**Safety is mandatory.** No pointer API may offer an unchecked or unsafe variant, even as an opt-in feature.

A memory error must either be rejected at compilation or handled through a defined safe runtime failure. It must never produce undefined memory behavior.

### 1.1 Scope

This proposal introduces nine abstractions:

| Type | Purpose |
|---|---|
| `Pointer<T>` | Strong reference to managed mutable storage |
| `ConstPointer<T>` | Read-only reference to managed storage |
| `ListPointer<T>` | Bounds-checked collection views |
| `UniquePointer<T>` | Exclusive ownership and controlled mutation |
| `SharedPointer<T>` | Shared ownership of managed objects |
| `WeakPointer<T>` | Non-owning reference with safe upgrade |
| `SoftPointer<T>` | Garbage-collector-aware cache reference |
| `AtomicPointer<T>` | Atomic references to safely shareable objects |
| `LockedPointer<T>` | Synchronized access to mutable state |

These abstractions complement Neura's existing garbage collection, class references, primitive references, and concurrency mechanisms.

They do not replace the runtime's memory manager.

### 1.2 Implementation boundary

The declarations and usage examples in this document describe the proposed API using Neura syntax.

Version 0.3.1 implements `Pointer<T>`, `ConstPointer<T>`, `ListPointer<T>`, `SharedPointer<T>`, `WeakPointer<T>`, `AtomicPointer<T>`, and `LockedPointer<T>`. It declares the other two types with the target types each accepts and its task-transfer rules, below. They have no public constructor yet, and the milestone that adds each one's constructor and operations is listed there. Ownership transfer, restricted borrowing, weak and soft reachability, and atomic reference updates require additional compiler or runtime support.

They must not be implemented as ordinary wrappers if doing so would weaken their stated guarantees.

---

# 2. Pointer Types

## 2.1 `Pointer<T>`

### Purpose

`Pointer<T>` is a managed reference to mutable storage containing a value of type `T`.

It allows multiple references to the same storage without exposing raw memory or requiring manual allocation and deallocation.

### Construction

<!-- example: check -->
```neura
import Std.Core.Cell as cell;
import * from Std.Core.Pointer;

let storage = cell.of<int64>(10);
let p: Pointer<int64> = new(storage);
```

A `Pointer<T>` references a managed storage cell.

**0.3.1 decision.** Each pointer created from a live `Cell<T>` acquires its own private handle to the cell's storage. Clones and read-only views share the handle of the pointer they come from. The cell and pointer see the same values until the cell is destroyed. `destroy cell` invalidates every cell alias and runs its normal cleanup. The pointer and its clones retain the storage until their last holder becomes unreachable. A cell that never acquires a pointer uses its original representation and allocation costs.

### API

| Method | Return type | Behavior |
|---|---|---|
| `read()` | `T` | Reads the stored value |
| `write(value: T)` | `void` | Replaces the stored value |
| `as_const()` | `ConstPointer<T>` | Creates a read-only view, subject to type restrictions |
| `clone()` | `Pointer<T>` | Creates another reference to the same storage |

### Example

<!-- example: fragment: run this body after introducing the import aliases from Construction -->
```neura
let storage = cell.of<int64>(5);

let p: Pointer<int64> = new(storage);
let alias = p.clone();

let original = p.read();  // 5

alias.write(20);

let current = p.read();   // 20
```

### Safety guarantees

- The referenced storage remains alive while reachable through a live pointer.
- No operation exposes the storage's memory address.
- `clone()` cannot create a dangling reference.
- `write()` accepts only values of the declared type.
- A non-nil `Pointer<T>` always refers to valid managed storage.
- Pointers follow the [task transfer rules](#type-erasure-and-native-code), including moves through a join result.

A `Pointer<T>` binding may itself be `nil` under Neura's existing class-reference rules. Dereferencing a nil pointer produces a defined runtime trap, never an unchecked memory access.

For reference-valued `T`, `read()` follows Neura's ordinary value semantics: it may return a managed object reference rather than a deep copy.

---

## 2.2 `ConstPointer<T>`

### Purpose

`ConstPointer<T>` provides read-only access to managed storage.

It prevents modifications through the pointer while retaining a safe, strongly reachable target.

### API

| Method | Return type | Behavior |
|---|---|---|
| `read()` | `T` | Reads the stored immutable value |
| `clone()` | `ConstPointer<T>` | Creates another read-only view |

No `write()`, `handle()`, mutable indexing, or mutable-borrow method is available.

### Example

<!-- example: check -->
```neura
import Std.Core.Cell as cell;
import * from Std.Core.Pointer;

const sum = func(data: ConstPointer<int64>) -> int64 {
    return data.read();
};

let storage = cell.of<int64>(42);
let p: Pointer<int64> = new(storage);

let readonly = p.as_const();

let result = sum(readonly);  // 42

// readonly.write(100); // Compile-time error
```

### Deep immutability requirement

Preventing `write()` is not sufficient to make a pointer read-only.

For example, returning a mutable class instance would allow callers to change its fields even without calling `write()`.

Therefore, `ConstPointer<T>.read()` is available only when the compiler can prove that `T` is deeply immutable.

Initially, this includes:

- Primitive numeric types.
- Booleans.
- Strings.
- Immutable enums and tuples.
- Classes satisfying Neura's `#Immutable` requirements.

Mutable collections and ordinary mutable classes require a compiler-enforced read-only borrow mechanism before they can be exposed through `ConstPointer`.

The library must not introduce an ordinary mutable object reference as a substitute for a read-only borrow.

### Safety guarantees

- No mutation through the read-only capability.
- No mutable reference escape through `read()`.
- The storage remains alive while referenced.
- No casting from a read-only pointer into a mutable pointer.
- No removal of the declared immutability restrictions through generics or type conversion.

---

## 2.3 `ListPointer<T>`

### Purpose

`ListPointer<T>` is a memory-safe view over a contiguous region of a managed collection.

It supports indexing, mutation, and subviews without copying the underlying elements.

Unlike an unchecked array pointer, it never permits access outside the valid collection region.

### Construction

<!-- example: check -->
```neura
import * from Std.Core.Pointer;

const new_view = func -> ListPointer<int64> {
    let data: int64[] = [10, 20, 30, 40, 50];
    return new(data, 0, data.length);
};
```

The constructor receives:

- The managed collection.
- A start index, inclusive.
- An end index, exclusive.

### API

| Method | Return type | Behavior |
|---|---|---|
| `len()` | `int` | Returns the number of elements in the view |
| `value_at(index: int)` | `T` | Reads an element after bounds validation |
| `set(index: int, value: T)` | `void` | Writes an element after bounds validation |
| `sub(start: int, end: int)` | `ListPointer<T>` | Creates a checked subview |
| `is_empty()` | `bool` | Reports whether the view has zero elements |

### Example

<!-- example: fragment: run this body after introducing the import aliases from Construction -->
```neura
let data: int64[] = [1, 2, 3, 4, 5];

let view: ListPointer<int64> = new(data, 0, 5);

let middle = view.sub(1, 4);

let count = middle.len();       // 3
let first = middle.value_at(0); // 2

middle.set(1, 30);

let changed = data[2] == 30;   // true
```

### Subview semantics

A subview uses indices relative to its parent view.

For a parent containing five elements, `sub(1, 4)` exposes three elements.

A subview references the original collection rather than duplicating it.

Nested subviews must preserve the same bounds guarantees.

### Collection resizing

**0.3.1 decision.** `ListPointer<T>` accepts both fixed arrays and growable lists. Constructing a view of an array is a retaining use. The compiler uses the managed heap for the original array allocation, so writes remain visible through every alias. If the compiler cannot trace the backing array to an allocation in scope, it rejects the argument. Create the array where the view is constructed, or pass a managed list.

A list view and its subviews hold the structural version recorded at construction. Any change in length invalidates them, including when a later change restores the original length. Element writes that preserve length leave views valid. Access through a stale view traps as a bounds error with the detail `stale ListPointer view`. A reversed range, a negative index, or an endpoint beyond the collection or view bounds produces a bounds trap.

### Safety guarantees

- Every index is bounds-checked.
- All subview ranges are validated.
- Index and length arithmetic is checked for overflow.
- Views keep their backing storage reachable.
- No unchecked `next()`, `prev()`, or address-based `offset()` operations exist.
- A view cannot access memory outside its backing collection.

---

### Type erasure and native code

**0.3.1 decision.** The three released pointer types support ordinary upcasts to `class`, `any`, and implemented interfaces. `typeof` and type descriptors identify the pointer class. Reflection exposes no backing fields or native handle.

Static use of a managed pointer at the `Std.DynamicForeign` boundary is an error. The rule is checked at each instantiation of a generic: a type argument that is or holds a managed pointer (a `Pointer<int>` for a `T: class`, a `T?` or a `Box<T>`) makes a native argument of that type E0403 at the instantiating call. For an erased argument, native argument packing checks the object's runtime class and uses its existing argument-layout failure for a managed pointer before a foreign call.

`Pointer<T>`, `ConstPointer<T>`, and `ListPointer<T>` values are never shared between live tasks. Each class is `#NotThreadSafe`. Giving one to a spawned task, sending one on a channel or in a `select` send arm, or passing one to a parallel item produces E0602. Reading one through a `const` global from a spawned call or a parallel worker produces E0601. A join result moves them from the finished task to the joining task. Isolated parallel work uses its own heap and cannot use a live view of the original storage.

**0.3.1 decision (revised).** A `ConstPointer<T>` stays in its task even when `T` is deeply immutable. The storage it reads remains writable through any `Pointer<T>` to the same cell. If another task held the view, what it read would depend on the schedule, which is a data race under the [memory model](Concurrency.md#54-memory-model). To give another task what a view reads, give it the value: `view.read()` is transferable when `T` is. Sharing an immutable object by reference between tasks is planned for `SharedPointer<T>` over an `#Immutable` `T`.

**Declared types (0.3.1).** The other six types are declared with these rules, which the compiler checks on each instantiation and at every task boundary:

| Type | Target type | Between tasks | Constructor and operations |
| --- | --- | --- | --- |
| `UniquePointer<T>` | A class or interface (E0418 otherwise) | Stays in its task (`#NotThreadSafe`) | Implemented (section 2.4): moves, placement, and borrows with their escape and read-only checks; a borrow of an owner in a field is checked at run time |
| `SharedPointer<T>`, `WeakPointer<T>` | A class, interface, array, or list (E0418 otherwise) | Shared when `T` is deeply immutable and transferable; otherwise stays in its task (E0602) | Implemented (sections 2.5 and 2.6) |
| `SoftPointer<T>` | A class, interface, array, or list (E0418 otherwise) | Shared when `T` is deeply immutable and transferable; otherwise stays in its task (E0602) | Implemented (section 2.7) |
| `AtomicPointer<T>` | An `#Immutable` class (E0418 for any other type, E0580 for a mutable class) | Shared | Implemented (section 2.8) |
| `LockedPointer<T>` | Any type | Shared | Implemented (section 2.9) |

None of them is a parallel item (E0602) or a `const` global that a parallel worker reads (E0601): a parallel item runs in a heap of its own and would receive a copy. Each is a managed pointer at the native boundary, in casts, and for `destroy`, like the three implemented types.

---

## 2.4 `UniquePointer<T>`

### Purpose

`UniquePointer<T>` provides exclusive ownership of a managed value.

Its primary purpose is to express exclusive access and ownership transfer rather than to manually control allocation or freeing.

Exactly one logical owner may exist at a time.

### Proposed API

| Method | Return type | Behavior |
|---|---|---|
| `new(target)` | `UniquePointer<T>` | Takes exclusive ownership of a value that nothing else refers to (E0465, 0.3.1) |
| `move()` | `UniquePointer<T>` | Transfers ownership to a new handle |
| `with_read(callback)` | Callback result | Temporarily grants read-only access |
| `with_mut(callback)` | Callback result | Temporarily grants exclusive mutable access |

Borrowing is compiler-enforced. A mutable borrow cannot be duplicated, retained, or accessed after its lifetime.

### Example

<!-- example: fragment: the same statements run in tests/pointer/spec-unique.nra, inside a main -->
```neura
let Point = class (
    export let x: int64 = 0;
    export let y: int64 = 0;

    export let init = func(px: int64, py: int64) {
        x = px;
        y = py;
    };
);

import * from Std.Core.Pointer;

let owner: UniquePointer<Point> = new(new Point(1, 2));

owner.with_mut(func(point: Point) {
    point.x = 10;
});

let transferred = owner.move();

// owner is now moved and cannot be used.

let x = transferred.with_read<int64>(
    func(point: Point) -> int64 => point.x
);
```

The callback syntax above is illustrative. The compiler must treat the received object as a scoped borrow, not an unrestricted class reference that can escape.

### Ownership rules

1. Construction transfers an unaliased value into exclusive ownership.
2. An owner cannot be copied.
3. `move()` transfers ownership and invalidates the previous owner.
4. Only one mutable borrow may exist at a time.
5. Mutable and read-only borrows cannot overlap in conflicting ways.
6. A borrowed reference cannot escape through a return value, closure, collection, global, or object field.
7. A unique owner cannot be accessed while an incompatible borrow is active.
8. Dropping the final owner releases its ownership claim; underlying storage remains subject to safe runtime memory management.

### Compiler requirements

`UniquePointer<T>` requires compiler-level ownership analysis.

The compiler must track ownership transfer across function calls, control-flow branches, returns, and closures.

The library must not simulate exclusive ownership solely through runtime reference counts.

**0.3.1 decision: moves are checked at compile time, with a runtime backstop.** A pass over the specialized program, before optimization, follows every local and parameter of a `UniquePointer` type:

- A use as a value moves the owner: an argument, a return, an initializer, an assignment, a field store, a capture by a closure, and the receiver of `move()`. `with_read`, `with_mut`, `to_string`, `==`, `!=` and a nil test do not move it. Using a moved owner, or one that moved on some path into the use, such as a branch or an earlier iteration of a loop, is E0460. An assignment gives the binding a new owner, and overwriting an owner drops it (rule 8).
- An owner in a field, a global or a closure's capture is a place the compiler cannot follow, so using it as a value is E0461. Its methods may be called: `holder.owner.move()` takes it out. The owner object checks those uses when they run. An operation on an owner that has moved traps with `invalid state: moved UniquePointer`. A `move()` or a `with_mut` while a borrow of the same owner runs, or a `with_read` while a `with_mut` runs, traps with `invalid state: UniquePointer already borrowed`. A trap ends the run, so the flags need no repair. Only the root object is exclusive: what the target's fields refer to may be shared (as for `SharedPointer`, section 2.5).
- `new(target)` takes a value that nothing else refers to (E0465): a new object whose constructor does not keep its receiver, or a local whose only definition is one and whose only use is this argument.
- An owner is never somewhere it could be copied without the compiler seeing (E0466): a type argument, including `Cell`, a collection, a task's result and a generic function's; an element of an array, a list or a tuple; an enum payload; a conversion to `class`, an interface or `any`, also as an overloaded function's argument or an extension call's receiver; the subject of a type test; or the target type of a cast, a type test or a type pattern. `UniquePointer<T>?` is an owner that may be absent: it moves, is borrowed and is checked as an owner, and `nil` stands for "no owner"; an optional of it, `UniquePointer<T>??`, is E0466. A generator cannot keep an owner across a `yield` or take one as a parameter (E0477). `Std.Reflect` does not list or set a field that holds an owner, and has no constructor or method that takes or returns one: reading such a field by name fails as for a field that does not exist. These restrictions are lifted when generic containers can move out what they hold, in a later release.
- A `UniquePointer` stays in its task (`#NotThreadSafe`, E0602). Since a task's result is a type argument of `Task<T>`, a task cannot return one in 0.3.1.
- A closure that captures an owner moves it, except a callback written at a call of `with_read` or `with_mut`: that callback borrows the other owners it names for the call, which keep their owner afterwards. Inside it, `move()` on such an owner, or any use of the owner whose `with_read` or `with_mut` is running, is E0463.
- `defer owner.with_read(...)` and `defer owner.with_mut(...)` borrow the owner until the deferred call runs, at the end of its block: moving or assigning the owner before then is E0463.
- `Std.Reflect` does not show a `UniquePointer`'s `move`, `with_read` or `with_mut`.
- A `with_read` or `with_mut` callback is a lambda or the name of a function, written at the call (E0464), where it is checked. A function value passed in or kept in a binding is rejected, and so is `with_read` or `with_mut` taken as a function value. `defer` keeps the callback written in it.
- The target is lent to the callback as its parameter and cannot escape it (rule 6, E0462). It, or a part of it that can refer to objects, is not returned, stored in a field, a global, an element, a list or a binding outside the callback, or sent on a channel. It is not passed to a function whose retention summary keeps it, or to a function value. It is not captured by a function value whose body keeps it, or by a task, even one joined inside the callback. A function value that returns it is given to no function but a `with_read`, which returns what its callback returns. A number, a string or a deeply immutable value read from it may leave. This is the escape check of a `using` resource, over the callback's body; a named function is checked by its summary. It is also not sent by a `select`'s send arm, or kept by a class's own `to_string`, `equals` or `hash_code` that a value's member runs, or by a `get` or `set` clause of a part of it, including a set clause's `instance`, the part a store replaces. A reference to a field or an element of the target holds the target. The check is default-deny: the target reaching an operation it does not list as safe is an error. It is conservative: appending the target to a list that never leaves the callback is rejected too, and so is a callback two levels inside the lent one that names the target.
- A `with_read` callback does not write its target or an object reached from it (rule 5, E0467). The check reads the write facts of the callback's summary, which follow aliases and calls. A call of a function value counts as writing everything its arguments and captures reach, and so does taking a reference to a field or an element of the target; a nested `with_read` or `with_mut` with a callback written at the call counts as that callback. A function value made in the callback that captures the target may not write anything it captured, which rejects some callbacks that change only another captured object.
- A `UniquePointer` cannot own an instance of a class with a `get` or `set` clause, or of a class or interface such a class is assignable to (E0466): the clause runs with the instance on every read or store and can keep it.
- A conflicting borrow of an owner in a field (rules 4, 5 and 7), which the compiler cannot follow, is checked when it runs.

### Safety guarantees

- No use-after-move.
- No ownership duplication.
- No dangling borrows.
- No mutation through conflicting borrows.
- No manual memory release.
- No ability to bypass ownership with a normal class-reference escape.

---

## 2.5 `SharedPointer<T>`

### Purpose

`SharedPointer<T>` allows multiple strong references to a managed object.

It is intended for data structures, graph representations, shared application objects, and other cases where multiple logical owners are appropriate.

### Proposed API

| Method | Return type | Behavior |
|---|---|---|
| `clone()` | `SharedPointer<T>` | Creates another strong owner |
| `read()` | `T` | Reads the referenced value under Neura's normal type rules |
| `with_read(callback)` | Callback result | Provides scoped read access |
| `with_mut(callback)` | Callback result | Provides task-local, checked mutable access |
| `downgrade()` | `WeakPointer<T>` | Creates a weak reference |
| `release()` | `void` | Ends this owner claim (0.3.1) |
| `close()` | `Result<Unit>` | Ends this owner claim if it is held, for `using` (0.3.1) |

### Example

<!-- example: fragment: the same statements run in tests/pointer/spec-shared.nra, inside a main -->
```neura
import * from Std.Core.Pointer;

let Node = class (
    export let value: int64 = 0;
    export let parent: WeakPointer<Node>? = nil;

    export let init = func(initial: int64) {
        value = initial;
    };
);

let root: SharedPointer<Node> = new(new Node(1));

let alias = root.clone();

let first = root.read().value; // 1
let second = alias.read().value; // 1

let weak = root.downgrade();
```

### Ownership semantics

A strong reference keeps its target reachable.

Cloning does not duplicate the underlying object.

The object remains reachable until no strong references or other runtime roots keep it alive.

Weak references do not contribute to strong reachability.

A public `ref_count()` is intentionally excluded from the initial API. Neura's garbage collection and ordinary class aliases make raw ownership counts unsuitable as correctness guarantees.

**0.3.1 decision: owner claims end explicitly.** When a collection runs is not part of Neura's deterministic contract, so whether a target is still reachable cannot decide what a program observes. Ownership is therefore counted in explicit claims:

- `new(target)` creates the first owner claim. `clone()` on a SharedPointer, and a successful `upgrade()` on a WeakPointer, each add one.
- `release()` ends one claim. A plain alias of a SharedPointer (`let b = a;`) is the same claim, not a new one, so releasing either releases both.
- A second `release()` of the same claim traps with `invalid state: SharedPointer released twice`. Any other use of a released claim traps with `invalid state: released SharedPointer`.
- `close()` ends the claim if it is still held and returns `Ok`; closing again does nothing, as `Std.Io.Closeable` requires. So `using (const copy = shared.clone()) { ... }` ends the claim when the block is left, in a function whose result is a `Result` (E0473).
- When the last claim ends and no `SoftPointer` keeps the target (section 2.7), the target *expires*: every WeakPointer to it returns `None`, and the pointer drops its reference so that collection can reclaim the target once nothing else holds it.
- A claim that is never released keeps the target available for as long as anything can reach its group. Release claims that a weak reference should outlive.

**0.3.1 decision: the target belongs to the pointer.** `new(target)` takes a value that nothing else refers to (E0465): a new object whose constructor does not keep its receiver, an array, list or range literal, or a local whose only definition is one of these and whose only use is this argument. An `#Immutable` object is accepted when it is new, whatever its constructor does, since it never changes. Only the target itself is checked, not what its fields refer to. The pointer keeps its own handle to a class target, so `destroy` of the object read from it traps with `invalid reference handle: pointer-owned storage is released by collection`. An array target lives on the managed heap, as a `ListPointer`'s array does.

**0.3.1 decision: scoped access.** `with_read<U>(callback: func(T) -> U)` returns the callback's result. `with_mut(callback: func(T) -> void)` takes a callback without a result, because a generic function cannot be overloaded and `void` is not a type argument. While a `with_mut` runs, a `with_mut` or `with_read` of the same target traps with `invalid state: SharedPointer is borrowed by with_mut`. There is no other borrow check: `read()` already returns the target under the ordinary reference rules. Across tasks, `with_mut` does not wait: while one task's `with_mut` runs, another task's `with_mut` or `with_read` of the same target traps the same way. A target that tasks share is deeply immutable anyway, so there is nothing for `with_mut` to change, and `LockedPointer<T>` (section 2.9) is the way to mutate shared state.

### Mutability and concurrency

`SharedPointer<T>` does not automatically make mutable `T` thread-safe.

Mutable targets remain subject to Neura's task-isolation rules.

Sharing a mutable target between tasks through `SharedPointer<T>` alone is prohibited.

When cross-task sharing is required, use an immutable target, `AtomicPointer<T>`, or `LockedPointer<T>`, depending on the operation.

**0.3.1 decision.** A SharedPointer or WeakPointer whose target type is deeply immutable and transferable may be given to another task, as the same claim (clone it first to give the task a claim of its own). The claims of one target are counted in state that every task reaches. Its methods change that state only in straight-line field operations before their first call, so no task switch falls between a read and the write that depends on it (`tests/pointer/polls.py`). Operations on one target's claims are therefore totally ordered ([Concurrency](Concurrency.md#54-memory-model)).

### Safety guarantees

- Strong references preserve object reachability.
- No manual freeing of shared objects.
- No dangling references when ownership changes.
- Strong and weak references interact safely with garbage collection.
- No unsynchronized mutable cross-task access.
- Cyclic structures remain safe under Neura's tracing garbage collector.

---

## 2.6 `WeakPointer<T>`

### Purpose

`WeakPointer<T>` references an object without keeping it alive.

It is useful for parent references, observers, caches, and object graphs in which one relationship should not extend an object's lifetime.

### Proposed API

| Method | Return type | Behavior |
|---|---|---|
| `upgrade()` | `Optional<SharedPointer<T>>` | Attempts to obtain a live strong reference |
| `is_alive()` | `bool` | Reports whether the target can currently be reached |

### Example

<!-- example: fragment: the same statements run in tests/pointer/spec-shared.nra, inside a main -->
```neura
import * from Std.Core.Pointer;
import Std.Core.Optional as optional;

let resource: SharedPointer<Point> = new(new Point(3, 4));

let weak = resource.downgrade();

let result = weak.upgrade();

match (result) {
    optional.Optional.Some(strong) => {
        let x = strong.read().x;
    },
    optional.Optional.None => {
        // The object is no longer available.
    },
}
```

### Upgrade semantics

An upgrade must be atomic with respect to garbage collection.

If the operation succeeds, the returned strong reference keeps the object alive.

If the object has already become unavailable, the operation returns `None`.

The result never contains an invalid or partially destroyed object.

`is_alive()` is advisory. The target may become unavailable immediately after a successful check, so callers must use `upgrade()` to access it.

**0.3.1 decision.** A target becomes unavailable when it expires (section 2.5): its last owner claim has ended and no `SoftPointer` keeps it (section 2.7). It never becomes unavailable because a collection ran. Until then, a WeakPointer keeps the target allocated, so a weak reference whose owners are never released keeps upgrading. While only SoftPointers keep a target, `upgrade()` succeeds as `fetch()` does, and returns `None` once the runtime has dropped the target at the heap limit. This is Java's order too: a weak reference to an object that is still softly reachable is not cleared. In a single task that uses no SoftPointer, `is_alive()` stays true until the program itself ends the last claim.

### Safety guarantees

- Weak references cannot produce dangling dereferences.
- No direct dereference is available.
- A successful upgrade creates a valid strong reference.
- Failed upgrades return `None`.
- Garbage collection cannot invalidate a successfully upgraded strong owner.

---

## 2.7 `SoftPointer<T>`

### Purpose

`SoftPointer<T>` provides a garbage-collector-aware reference suitable for caches.

Unlike a strong pointer, a soft reference allows the runtime to discard its target when the target is otherwise unreachable and memory management determines that retaining it is undesirable.

### Proposed API

| Method | Return type | Behavior |
|---|---|---|
| `new(strong)` | `SoftPointer<T>` | A soft claim of the target of the SharedPointer `strong`, which stays an owner claim (0.3.1) |
| `fetch()` | `Optional<SharedPointer<T>>` | Attempts to obtain a strong owner |
| `is_available()` | `bool` | Advisory availability check |
| `clear()` | `void` | Releases the soft reference's retention claim |

### Example

<!-- example: fragment: the same statements run in tests/pointer/spec-shared.nra, inside a main -->
```neura
import * from Std.Core.Pointer;
import Std.Core.Optional as optional;

let data: int64[] = [10, 20, 30];

let strong: SharedPointer<int64[]> = new(data);
let cache: SoftPointer<int64[]> = new(strong);

let result = cache.fetch();

match (result) {
    optional.Optional.Some(hit) => {
        let first = hit.read()[0];
    },
    optional.Optional.None => {
        // Reconstruct or reload the cached data.
    },
}
```

### Garbage-collector integration

`SoftPointer<T>` must be integrated into Neura's garbage collector.

Soft references may not be implemented through untracked object addresses or independently managed memory.

The collector determines whether to retain or clear softly reachable objects.

Strong references always take precedence over soft-reference clearing.

**0.3.1 decision: soft claims and eviction at the heap limit.** Like owners (section 2.5), soft references are counted in claims, and the collector never decides by itself what a program observes:

- Each `SoftPointer` is one soft claim of its target. While an owner claim is held, the target is owned as usual. After the last owner claim ends, a target with a soft claim stays available: `fetch()` returns a new owner claim, and so does `upgrade()` on a WeakPointer of it.
- `clear()` ends this pointer's claim; `fetch()` on it then returns `None` and `is_available()` returns `false`. Clearing again does nothing. When no owner claim and no soft claim remains, the target expires. A SoftPointer that becomes unreachable without `clear()` keeps its claim, as an unreleased owner claim does, until the runtime drops the target.
- The runtime drops a target at one point only: when an allocation would exceed the heap limit (`--max-heap-cells`) after a collection. Then, before the heap-limit trap, it drops every target that only soft claims hold, collects again, and traps only if the allocation still does not fit. Those targets expire: `fetch()` and `upgrade()` return `None` from then on. A target with an owner claim is never dropped. Nothing else, and no timing of collections, drops a target, so a program that does not reach the heap limit never loses one.
- The heap limit is exact in every tier, so eviction happens at the same point in every tier. A program that uses `SoftPointer` and approaches the heap limit may see different `fetch()` results in optimized and unoptimized builds; each build is exact in every tier. The same holds for `is_available()`, and for `upgrade()` and `is_alive()` on a WeakPointer of a target that only soft claims keep. An optimized build can allocate less, for example by reusing the result of a pure call ([IrOptimization.md](../IrOptimization.md#pure-calls)), and so evict at another point or not at all.
- Tasks may share a SoftPointer whose target type is deeply immutable and transferable. Its methods change the shared claim counts in straight-line field operations, as SharedPointer's do (`tests/pointer/polls.py`), so the operations on one target are totally ordered.

### Safety guarantees

- No dangling references following cache eviction.
- A successful `fetch()` returns a live strong owner.
- Clearing a cache cannot invalidate unrelated strong references.
- No manual allocation or freeing.
- Cache eviction affects performance and availability, never memory correctness.

### Limitations

Soft references do not guarantee cache retention.

Programs must treat every `fetch()` as potentially returning `None`.

Memory-pressure heuristics are runtime policy, not part of the language's deterministic execution guarantees. In 0.3.1 the only heuristic is eviction at the heap limit, which is deterministic in each build.

---

## 2.8 `AtomicPointer<T>`

### Purpose

`AtomicPointer<T>` provides atomic access to shared object references.

It supports coordinated replacement of immutable objects without exposing raw addresses or unsynchronized mutable state.

Its primary use cases include configuration updates, immutable snapshots, and concurrent state publication.

### Type restrictions

For the initial implementation, `T` must satisfy Neura's deep-immutability and transferability requirements.

Mutable classes and mutable collections cannot be stored in a cross-task `AtomicPointer<T>`.

These restrictions require compiler enforcement, including checks of generic type arguments.

### Proposed API

| Method | Return type | Behavior |
|---|---|---|
| `load()` | `SharedPointer<T>` | Atomically obtains a strong reference |
| `store(value)` | `void` | Atomically replaces the reference |
| `swap(value)` | `SharedPointer<T>` | Atomically replaces and returns the previous reference |
| `compare_exchange(expected, desired)` | `bool` | Replaces the reference if its identity matches |

### Example

<!-- example: fragment: the same statements run in tests/pointer/spec-atomic-locked.nra, inside a main -->
```neura
import * from Std.Core.Pointer;

#Immutable
let Config = class (
    export last debug: bool;

    export let init = func(enabled: bool) {
        debug = enabled;
    };
);

let cfg_a: SharedPointer<Config> = new(new Config(false));
let cfg_b: SharedPointer<Config> = new(new Config(true));

let atomic: AtomicPointer<Config> = new(cfg_a);

let original = atomic.load();

let previous = atomic.swap(cfg_b);

let restored = atomic.compare_exchange(cfg_b, cfg_a);

let current = atomic.load();

let debug = current.read().debug;
```

### Atomicity requirements

All reference operations must be atomic with respect to:

- Other threads or Neura tasks.
- Garbage-collector tracing.
- Object reachability.
- Reference replacement.
- Strong-reference acquisition.

`load()` must never return a reference to an object that has already become invalid.

`compare_exchange()` compares managed object identity, not raw memory addresses.

### Memory ordering

The initial implementation should provide sequentially consistent operations.

More relaxed memory-ordering options are outside the initial proposal.

An optimization must not introduce observable data races or invalid reference states.

**0.3.1 decision.** An `AtomicPointer` is made from a `SharedPointer`, `new(initial)`, and its slot holds one owner claim of its current target (section 2.5). `load()` and the result of `swap()` are owner claims, which the caller releases like any other. `store()` and a successful `compare_exchange()` end the slot's claim of the previous target, which may expire it. `compare_exchange()` compares targets, not claims: two claims of the same target are the same reference. Passing a released claim traps with `invalid state: released SharedPointer`. Each operation changes the slot and the owner counts in straight-line field operations after its last call, so no task switch falls between a read and the write that depends on it (`tests/pointer/polls.py`), and the operations on one AtomicPointer are totally ordered ([Concurrency](Concurrency.md#54-memory-model)).

### Safety guarantees

- No torn reference reads or writes.
- No garbage-collector race during reference acquisition.
- No dangling references following atomic replacement.
- No arbitrary address-based compare-and-swap.
- No mutation of shared objects without synchronization.
- No bypass of Neura's task-transfer restrictions.

---

## 2.9 `LockedPointer<T>`

### Purpose

`LockedPointer<T>` provides synchronized access to mutable state.

It is intended for values that must be shared safely across tasks but cannot be represented as immutable snapshots.

The implementation should reuse Neura's existing `Std.Concurrent.Guarded<T>` synchronization machinery.

### Proposed API

| Method | Return type | Behavior |
|---|---|---|
| `read()` | `T` | Reads a copy or immutable value, where safe |
| `update(callback)` | `void` | Replaces state using a synchronized transformation |
| `with(callback)` | Callback result | Executes a scoped operation under synchronization |
| `locked<T>(initializer)` | `LockedPointer<T>` | Builds a value of any type inside the lock from `initializer`, for a `T` that `new(value)` cannot take (E0602); the initializer's captures must be transferable and it must be task-safe (E0601) |

### Example

<!-- example: fragment: the same statements run in tests/pointer/spec-atomic-locked.nra, inside a main -->
```neura
import * from Std.Core.Pointer;

let counter: LockedPointer<int64> = new(0);

counter.update(
    func(value: int64) -> int64 => value + 1
);

counter.update(
    func(value: int64) -> int64 => value + 1
);

let result = counter.read(); // 2
```

### Synchronization rules

1. At most one mutable operation may hold the lock at a time.
2. Locks remain held for the entire protected operation.
3. All lock acquisition and release is managed by the runtime.
4. A callback cannot retain an unsynchronized mutable reference to the protected state.
5. Returned values cannot expose the protected object's mutable storage.
6. Nested access must follow a defined policy and cannot silently corrupt lock state.
7. Runtime failures must leave the lock infrastructure in a valid state.

For mutable reference-valued `T`, `read()` cannot simply return the protected object. It must be restricted to safe value types or return an independently owned immutable snapshot.

### Scoped operations

`with(callback)` allows access to protected state for the duration of the callback.

The compiler and runtime must prevent protected mutable state from escaping through callback return values, captures, or stored aliases.

This is particularly important when `T` is a mutable class.

**0.3.1 decision.** `LockedPointer<T>` keeps its value in a `Std.Concurrent.Guarded`, so its operations behave as `Guarded.with` does ([Concurrency](Concurrency.md#8-shared-state)):

- `new(value)` takes only a transferable `T` (E0602), because the caller could keep an alias to any other value. `locked<T>(initializer)` builds a value of any type inside the lock; its captures must be transferable and it must be task-safe (E0601).
- `read()` returns the value and needs a deeply immutable `T` (E0580). `update(callback: func(T) -> T)` replaces the value. `with<U>(callback: func(T) -> U)` returns the callback's result, which must be transferable (E0602).
- A callback's captures must be transferable and it must be task-safe, so it cannot store the value anywhere that outlives the lock, and its result cannot refer to the value unless that value is transferable.
- An operation of another task waits until the current one returns, first come, first served. An operation of the same LockedPointer inside a callback traps with `invalid state: guard already held`. A cycle of waits across tasks is a deadlock. A trap ends the run, so the lock is never left in an invalid state.

### Safety guarantees

- No unsynchronized access to protected mutable state.
- No mutable reference escapes.
- No invalid lock or guard lifetime.
- No unsafe manual unlocking.
- No data races through the public API.

---

# 3. Shared Design Requirements

## 3.1 Memory management

All pointer targets remain under Neura's managed runtime.

The library must not expose any form of:

```text
malloc
free
realloc
reinterpret_cast
address_of
transmute
unchecked_deref
```

No pointer may be converted into an arbitrary integer address or reconstructed from one.

Memory allocation failures must result in a defined failure rather than memory corruption.

## 3.2 Nullability

Nil pointers follow Neura's existing reference semantics.

A nil pointer is not equivalent to an arbitrary or uninitialized memory address.

Calling an instance method on a nil pointer results in a defined runtime trap.

For operations where a target may no longer be available, use `Optional<T>` rather than returning a potentially invalid pointer.

This applies particularly to `WeakPointer.upgrade()` and `SoftPointer.fetch()`.

## 3.3 Lifetime and ownership

- Strong pointers keep managed objects reachable.
- Weak pointers do not keep their targets alive.
- Soft pointers permit runtime-controlled retention.
- Unique pointers use compiler-tracked ownership transfer.
- Scoped borrows cannot outlive the operation that created them.
- Collection views preserve the lifetime of their backing storage.
- Atomic reference replacement cannot invalidate an existing strong owner.

No pointer operation may rely on an untracked external allocation's lifetime.

## 3.4 Concurrency

The library follows Neura's task-isolation model and its [rules for sharing and join results](#type-erasure-and-native-code).

Sharing between live tasks requires a representation with enforceable synchronization and transferability rules.

`AtomicPointer<T>` and `LockedPointer<T>` must integrate with those rules rather than circumvent them.

## 3.5 Read-only access

Read-only access must be enforced at the type-system level.

A read-only pointer cannot return an unrestricted mutable alias to its protected referent.

Where the existing language cannot express the required borrow restrictions, compiler support is mandatory before the API can be released.

## 3.6 Runtime failures

Operations that fail because of invalid indices, nil references, or unavailable objects must have defined behavior.

A safe runtime trap is acceptable.

Reading arbitrary memory, corrupting an allocation, or continuing with a dangling reference is never acceptable.

---

# 4. Complete Usage Example

The following program uses every pointer type. `neura check` accepts it, and it builds and runs to exit status 0 with no output. The statements of sections 2.4 to 2.9 also run as written, inside a `main`, in `tests/pointer/spec-unique.nra`, `spec-shared.nra` and `spec-atomic-locked.nra`.

<!-- example: check -->
```neura
import * from Std.Core.Pointer;
import Std.Core.Cell as cell;
import Std.Core.Optional as optional;
import Std.Program as program;

// ---------- Models ----------

let Point = class (
    export let x: int64 = 0;
    export let y: int64 = 0;

    export let init = func(px: int64, py: int64) {
        x = px;
        y = py;
    };
);

let Node = class (
    export let value: int64 = 0;
    export let parent: WeakPointer<Node>? = nil;
    export let children: List<SharedPointer<Node>> = new;

    export let init = func(initial: int64) {
        value = initial;
    };
);

.Immutable
let Config = class (
    export last debug: bool;

    export let init = func(enabled: bool) {
        debug = enabled;
    };
);

// ---------- Functions ----------

const double = func(value: int64) -> int64 => value * 2;

const sum = func(data: ConstPointer<int64>) -> int64 {
    return data.read();
};

// ---------- Program ----------

let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {

        // ========================================
        // Pointer and ConstPointer
        // ========================================

        {
            let storage = cell.of<int64>(0);
            let p: Pointer<int64> = new(storage);

            let snapshot = p.read();

            p.write(10);

            let copy_unchanged = snapshot == 0; // true
            let storage_changed = storage.value == 10; // true

            let readonly = p.as_const();
            let value = sum(readonly); // 10

            // readonly.write(20); // Compile error

            let alias = p.clone();
            alias.write(100);

            let shared_value = p.read() == 100; // true
        }

        // ========================================
        // ListPointer
        // ========================================

        {
            let arr: int64[] = [1, 2, 3, 4, 5];

            let lp: ListPointer<int64> = new(arr, 0, arr.length);

            let middle = lp.sub(1, 4);

            let size = middle.len(); // 3
            let first = middle.value_at(0); // 2

            middle.set(1, 30);

            let updated = arr[2] == 30; // true

            // middle.value_at(3); // Bounds trap
        }

        // ========================================
        // UniquePointer
        // ========================================

        {
            let owner: UniquePointer<Point> = new(new Point(1, 2));

            owner.with_mut(func(point: Point) {
                point.x = 5;
            });

            let transferred = owner.move();

            // owner cannot be used after its move.

            let x = transferred.with_read(
                func(point: Point) -> int64 => point.x
            );

            // x == 5
        }

        // ========================================
        // SharedPointer and WeakPointer
        // ========================================

        {
            let root: SharedPointer<Node> = new(new Node(1));
            let child: SharedPointer<Node> = new(new Node(2));

            child.with_mut(func(node: Node) {
                node.parent = root.downgrade();
            });

            root.with_mut(func(node: Node) {
                node.children.append(child.clone());
            });

            let alias = root.clone();

            let parent_ref = child.with_read(
                func(node: Node) -> WeakPointer<Node>? => node.parent
            );

            let upgraded = (parent_ref as WeakPointer<Node>).upgrade();

            match (upgraded) {
                optional.Optional.Some(parent) => {
                    let value = parent.with_read(
                        func(node: Node) -> int64 => node.value
                    );
                },
                optional.Optional.None => {
                    // Parent no longer exists.
                },
            }
        }

        // ========================================
        // SoftPointer
        // ========================================

        {
            let data: int64[] = [10, 20, 30];

            let strong: SharedPointer<int64[]> = new(data);
            let cache: SoftPointer<int64[]> = new(strong);

            let cached = cache.fetch();

            match (cached) {
                optional.Optional.Some(hit) => {
                    let first = hit.read()[0];
                },
                optional.Optional.None => {
                    // Rebuild cached data.
                },
            }
        }

        // ========================================
        // AtomicPointer
        // ========================================

        {
            let cfg_a: SharedPointer<Config> =
                new(new Config(false));

            let cfg_b: SharedPointer<Config> =
                new(new Config(true));

            let atomic: AtomicPointer<Config> = new(cfg_a);

            let previous = atomic.swap(cfg_b);

            let restored = atomic.compare_exchange(cfg_b, cfg_a);

            let current = atomic.load();

            let debug = current.read().debug;
        }

        // ========================================
        // LockedPointer
        // ========================================

        {
            let counter: LockedPointer<int64> = new(0);

            counter.update(
                func(value: int64) -> int64 => value + 1
            );

            counter.update(
                func(value: int64) -> int64 => value + 1
            );

            let count = counter.read(); // 2
        }

        // ========================================
        // First-class functions remain built-in
        // ========================================

        {
            let operation: func(int64) -> int64 = double;
            let result = operation(21); // 42
        }

        return program.ExitCode.Ok;
    };
);
```

---

# 5. Explicitly Excluded Capabilities

The following capabilities are intentionally excluded from `Std.Core.Pointer`:

| Capability | Reason |
|---|---|
| `RawPointer` | Unrestricted memory addressing and casting |
| `ArrayPointer` | Unchecked collection traversal |
| `NonNilPointer` | Unnecessary separate abstraction for managed storage |
| `VolatilePointer` | Volatile access is not sufficient synchronization |
| `ThreadLocalPointer` | Task-local state belongs in the concurrency library |
| `FuncPointer` | Ordinary Neura function values already provide typed callable references |
| `MemberPointer` | Can bypass accessor and field visibility guarantees |
| `PhantomPointer` | GC-triggered native cleanup complicates lifecycle guarantees |
| Explicit `free()` | Allows manual invalidation and deallocation hazards |
| Integer-to-pointer casts | Allow fabrication of arbitrary addresses |
| Pointer arithmetic | Allows unrestricted navigation outside managed object boundaries |
| Unsafe escape hatches | Undermine the library's safety contract |

Native interoperability should remain isolated behind separately specified, trusted boundaries.

It must not be introduced into this library through alternate names or helper methods.

---

# 6. Implementation and Verification Requirements

## 6.1 Compiler requirements

The compiler must enforce:

- Valid generic type arguments.
- Deep immutability where required.
- Ownership transfer for `UniquePointer<T>`.
- Use-after-move rejection.
- Scoped borrow restrictions.
- Prevention of mutable reference escapes.
- Cross-task transferability constraints.
- Restrictions on casting or converting pointer types.
- Prohibition of invalid construction paths.

Any compiler optimization must preserve these guarantees.

## 6.2 Runtime requirements

The runtime must provide:

- Stable managed references.
- Strong and weak garbage-collector integration.
- Atomic weak-reference upgrades.
- Safe soft-reference clearing.
- Atomic reference replacement.
- Checked collection access.
- Checked pointer and view metadata.
- Safe synchronization primitives.
- Defined behavior for allocation failure and invalid access.

The library must not rely on unchecked addresses or implementation-specific memory layouts visible to ordinary Neura programs.

## 6.3 Required tests

Before release, the implementation must include positive and negative tests for:

1. Strong-reference reachability.
2. Weak-reference expiration and upgrade.
3. Soft-reference clearing during garbage collection (in 0.3.1, at the heap limit, which collects first).
4. Bounds validation, including negative and overflowing indices.
5. Nested collection views.
6. Collection resizing and view invalidation.
7. Unique ownership transfers.
8. Use-after-move compile-time rejection.
9. Borrow escape compile-time rejection.
10. Conflicting mutable borrow rejection.
11. Const-correctness for nested mutable objects.
12. Concurrent atomic loads, swaps, and compare-and-exchange.
13. Garbage collection during atomic reference operations.
14. Locked state mutation under contention.
15. Attempts to leak protected mutable state.
16. Nil reference handling.
17. Generic type restrictions.
18. Compiler optimization equivalence.

Tests must verify both successful operations and attempts to violate safety requirements.

Passing ordinary functional tests alone is not sufficient for release.

### 6.3.1 Coverage map

Each row names the tests that carry the item in this repository. `qualify.py` is `tests/pointer/qualify.py` (the `pointer-qualification` test), run in every tier and in both an optimized and an unoptimized build unless a row says otherwise; `schedules` is `tests/concurrency/schedules/pointer-tests.nra`, 50 schedules in both builds; `ui` is `tests/ui/ownership/`.

| # | Item | Tests |
|---|---|---|
| 1 | Strong reachability | `test_retained_*`, `test_shared_and_weak_pointers`, `test_declared_kinds_*` |
| 2 | Weak expiry and upgrade | `test_shared_and_weak_pointers`, `test_soft_reads_around_an_evicting_allocation`, `spec-shared.nra` |
| 3 | Soft clearing, at the heap limit | the `test_soft_*` tests of `qualify.py`, including `test_soft_reads_around_an_evicting_object_allocation`; the backend tests `soft-pointer.nra` and `heap-limit.nra` |
| 4 | Bounds and extreme indices | `test_bounds_and_nil`; `test_list_pointer_indices_at_the_extremes`: an index of a view is an `int32`, so its extremes are -1, the `int32` minimum and maximum and exactly the length, each trapping with the same reason in every tier and both builds, through `value_at` and `set`, over an array, a subview and a list; an `int64` index is rejected at compile time (E0403) |
| 5, 6 | Nested views, resizing and stale views | `test_retained_fixed_array_and_live_list`, `test_empty_views_and_stale_access` |
| 7, 8 | Unique ownership transfers, use after move | `test_unique_pointer_moves_its_owner`, `spec-unique.nra`; `ui` programs `moved-*` (E0460) |
| 9 | Borrow escape rejection | the `borrow-*` programs of `ui` (E0462). A list the target holds may shrink (`borrow-list-shrinks`, accepted), but what `ArrayList.remove_at` takes out of it may not be kept (`borrow-removed-by-the-library`, E0462 at the call). The escape walk's `RemoveAt` case is an allow entry under default-deny: without it `borrow-list-shrinks` is rejected. The built-in list's `remove_at` has no result, so no program can keep what it removes |
| 10, 11 | Conflicting borrows, const-correctness | `callback-*` and `defer-*` programs of `ui` (E0463); `read-changes-*` (E0467); `test_static_rejections` |
| 12 | Concurrent atomic operations | `schedules`: `test_compare_exchange_has_one_winner` (four tasks compare-exchange from one expected target and exactly one wins) and `test_swap_hands_each_target_to_one_caller`; `test_atomic_loads_are_live`; `qualify.py` cross-task tests. Each of the first two fails when a call is placed between the check and the write |
| 13 | Collection during atomic operations | `test_atomic_pointer_sequences_survive_collections` |
| 14, 15 | Locked mutation under contention, leaking protected state | `schedules`: `test_locked_updates_are_exact`, `test_locked_mutable_state_is_exclusive`; `test_locked_pointer_state_stays_under_the_lock` (E0602, E0580); `borrow-returned-to-a-locked-pointer` |
| 16 | Nil handling | `test_bounds_and_nil`; `test_a_method_of_a_nil_pointer_traps`: a method of a nil `UniquePointer`, `SharedPointer`, `WeakPointer`, `SoftPointer`, `AtomicPointer` or `LockedPointer`, one that reads a field and `to_string`, which reads none, traps with `nil class reference` in every tier. Every instance-method call first reads the receiver's tag, and the runtime faults on a nil handle there; only a receiver the compiler proves non-nil skips that separate test, and `--no-nil-check-elision` and the optimizer do not change a nil receiver's trap |
| 17 | Generic type restrictions | `test_declared_kinds_accept_their_targets`, `type-argument` and `generic-argument` programs of `ui` |
| 18 | Optimization equivalence | builds in both modes: `test_shared_and_weak_pointers`, `test_shared_pointers_cross_tasks_with_immutable_targets`, `test_atomic_and_locked_pointers`, `test_atomic_and_locked_pointers_cross_tasks`, `test_soft_reads_around_an_evicting_object_allocation` and the tests that already looped over both builds. Only `test_shared_and_weak_pointers` was shown to catch an optimizer fault (a pass that removes an unused call of a function that may trap); the other three compare the builds without a shown sensitivity. The optimizer does not decide about retains and allocations from their effect summaries: letting the inliner take a function that allocates, or giving `Allocate` and the retain operations no effects, leaves every optimized pointer image byte-identical and fails no suite, since a function that allocates may also trap and the inliner refuses that first. What the optimizer must preserve is covered by `tests/ir-optimization/programs/fields.nra`, which compares both builds around a field store |

---

# 7. Release Priorities

| Phase | Pointer types | Prerequisites |
|---|---|---|
| 1 | `Pointer<T>`, `ConstPointer<T>`, `ListPointer<T>` | Managed storage, immutability checks, collection bounds |
| 2 | `SharedPointer<T>`, `WeakPointer<T>` | GC integration and atomic weak upgrade |
| 3 | `UniquePointer<T>` | Compiler-enforced ownership and scoped borrowing |
| 4 | `LockedPointer<T>`, `AtomicPointer<T>` | Synchronization and transferability enforcement |
| 5 | `SoftPointer<T>` | Collector retention and clearing policy |

The phases represent implementation order, not permission to ship incomplete safety guarantees.

An abstraction must remain unavailable until its requirements are satisfied.

---

# 8. Final Design Principle

`Std.Core.Pointer` should make explicit reference management possible without exposing the unsafe operations traditionally associated with pointers.

Programmers should be able to choose between:

- Ordinary managed references.
- Read-only managed references.
- Bounds-checked collection views.
- Exclusive ownership.
- Shared ownership.
- Weak ownership.
- Garbage-collector-aware caching.
- Atomic shared references.
- Synchronized mutable state.

These choices affect performance, ownership, synchronization, and lifetime semantics, but **none may weaken Neura's memory-safety guarantees**.

A pointer's validity must never depend on the programmer correctly managing a raw memory address.

The language, compiler, and runtime are responsible for enforcing the contract.
