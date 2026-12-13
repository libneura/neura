<!-- Generated from docs/lang/CoreLanguage.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Core language

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

This page defines the core of the language: bindings, functions, control flow, tasks, and expressions. See [Feature status](Status) for what this release supports and the open semantic decisions.

## Source and bindings

Source files are UTF-8; `//` introduces a comment through the end of the line. Identifiers use letters, digits and underscores and cannot start with a digit. Keywords and the [reserved words](#reserved-words) are not names. A binding is introduced by `let`, `const`, or `last`, with an optional type annotation, and ends with `;`. String and byte literals have the [escapes](#escapes) below; the exact Unicode identifier rules remain open.

| Introducer | Assigned | Where |
| --- | --- | --- |
| `let` | at its declaration, then any number of times | everywhere |
| `const` | once, at its declaration or in a provider that fulfils a [module requirement](#module-requirements) | everywhere, including module, file and static constants |
| `last` | exactly once: at its declaration, or later on every path before it is read | everywhere with a value; without one, only a local or an instance field |

None of them prevents mutation through a reference: a `const` or `last` binding to an object can still change the object's fields. A binding must be assigned before it is read.

<!-- example: check -->
```neura
let count: int32 = 0;
const Limit: int32 = 3;
count = count + 1;

const describe = func(value: int32) -> string {
    last sign: string;
    if (value < 0) {
        sign = "negative";
    } else {
        sign = "not negative";
    }
    last text = sign + " " + value.to_string();
    return text;
};
```

`last x = e;` and `last x: T = e;` behave like a local `const`: assigning `x` again is error `E0401`. `last x: T;` declares `x` without a value; its type is required (`E0444`). `last` is a [reserved word](#reserved-words). It introduces a declaration where a statement or member can start and an identifier follows it, as in `last x`, `export last x`, and `static last x`; it names only a member, so `items.last()` is a call and `let last = 3;` is [E0284](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0284.md). `last` does not destructure: `last (a, b) = e;` and `last [a]: (T,) = e;` are error `E0536`, because an index into a binding named `last` cannot contain `,` or be followed by `:`; destructure with `const (a, b) = e;` instead. `last [i] = e;` stays an assignment to an element of `last`.

An annotation names the type, so the value need not repeat it. `new` without a class constructs the annotated type ([target-typed `new`](ObjectLifecycle#target-typed-new)), a [multiple declaration](#multiple-declarations) gives each name its own type and value, and a destructuring declaration can annotate its names with a tuple type ([typed destructuring](Types#typed-destructuring)), and `record (x: int, y: int)` is a record type written where it is used ([anonymous records](Types#anonymous-records)).

<!-- example: check -->
```neura
let Counter = class (
    export let count: int = 0;
);

let first: Counter = new;
let low: Counter, high: int = new, 10;
let point: record (x: int, y: int) = record { x: 0, y: 0 };
```

A declaration may be preceded by [tags](Tags), such as `.Deprecated(use_instead: "next")` or `.[Inline(always: true), Since("0.2.0")]`, on the lines above it. A tag tells the compiler how to treat the declaration: to warn at its uses, to restrict who may extend or use it, to require that its result be used, or to inline it. Tags apply to `let`, `const`, and `last` declarations alike, including a field written with [accessor clauses](Types#accessors) (the tags go above the field, the clauses below it) and the fields of an [anonymous record](Types#anonymous-records), which take documentation tags only. `neura tags` lists them.

Bindings are visible from their declaration to the end of their enclosing block; nested blocks introduce scopes. Duplicate names in the same scope are errors. A nested block, and a function body, may declare a name that an enclosing scope or a parameter already has; the new binding hides the outer one for the rest of its block. Whether shadowing stays allowed is an open language decision ([Status](Status#open-language-decisions)). Exported module and class members form their public interface; unexported members are accessible within their declaring module or class. Visibility and inheritance rules beyond these are not specified.

### Reserved words

Besides the keywords, these words are reserved: `record`, `last`, `virtual`, `extension`, `defer`, `using`, `scope`, `spawn`, `select`, `iterator`, `loop`, `unless`, `with`, `mut`, `sealed`, `synchronized`, [`table`](Module-Interfaces#tables) and [`comptime`](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md). Each begins its own forms where this specification gives them, and some have no form yet. A reserved word may name a member that is a value (a field, a method or function, a property, or a constant or global of a module or class), and nothing else:

- directly after `.` or `?.`, as in `items.last()` and `source.iterator()`;
- as the declared name of such a member of a class, record, interface or module;
- as a label that names a member or a payload field: a record component in `Span(first: 1, scope: 9)`, a field in `with(span) { scope: 9 }`, a variant's named payload in `Pair.Both { first: 1, last: 2 }` and in the pattern `Pair.Both { first: a, last: end }`.

Anything else a program names with one (a local, a parameter, a file-level declaration, an enum variant, a generic parameter, an import alias or a pattern's binding) is [E0284](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0284.md). So is a declaration that introduces a type or a namespace (a class, record, interface, enum, type alias or module), even as a member of a module. A use of a member so named by its bare name, without a receiver, is E0284 too, `nameof(last)` included; `instance.last`, `Counter.last` for a static member and `Lists.select` for a member of a module reach it. The shorthand pattern `{ last }` binds a local named `last`, so it is E0284 too; write `{ last: end }`. A named argument of a function, `f(last: 1)`, is reported once, at the parameter. The fix that `neura check --fix` applies renames a local, a parameter, a global or a function and its uses, argument labels included, to the word with `_` appended; a type, a variant, a generic parameter, an import alias and a shorthand binding need a name chosen by hand. For a bare member use the fix writes the receiver in front (`instance.`, the class's name for a static member, the module's name for a member of a module) where that name reaches the member there.

<!-- example: check -->
```neura
const Span = record (first: int, scope: int);

const widen = func(span: Span) -> Span => Span(first: span.first, scope: span.scope + 1);
```

### Modifiers

A modifier is a word written before what it modifies. A declaration's modifiers stand before its `let`, `const` or `last`, as in `export static const Limit = 3;` and `export override let area = func -> int => 4;`. Eight words are declaration modifiers:

| Modifier | Applies to | Meaning |
| --- | --- | --- |
| `export` | a member of a module, class, record or interface | The member is part of the public interface. |
| `static` | a member of a class | The member belongs to the class, not to an instance. |
| `override` | a member of a class or module | The member replaces an inherited implementation ([Polymorphism](Polymorphism#subtypes-and-dynamic-dispatch)). A member that fulfils a requirement of an interface or module takes no `override` ([E0591](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0591.md)). |
| `sealed` | a class, interface or module | Extended or implemented only inside the module that declares it, or inside its file at top level ([Tags](Tags#final-and-sealed)). |
| `synchronized` | a class or an instance method | The method, or every exported method of the class, runs under its instance's guard ([Tags](Tags#synchronized)). |
| `extension` | a function in a file or module | An extension function, callable as a member of its first parameter's type ([Modules](Modules#extension-sets)). |
| `mut` | nothing yet | Reserved; it modifies no declaration in this release. |
| `proof` | a `let` that names a law | A proof of a law declared without one, or of an inherited law ([laws](https://github.com/libneura/neura/blob/main/docs/design/Laws031.md)). |

The parser accepts the modifiers in any order. `neura fmt` writes them in the canonical order, `export static override sealed synchronized extension mut proof`, and keeps each a word. A modifier written twice is [E0274](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0274.md), and so is a pair that does not combine:

| Modifier | Does not combine with |
| --- | --- |
| `static` | `override`, `extension`, `synchronized` |
| `override` | `static`, `extension`, `sealed`, `last` |
| `extension` | `static`, `override`, `last` |
| `proof` | every modifier but `export`, and `const` or `last` |

`sealed` and `synchronized` stand for the tags `Sealed` and `Synchronized`: the compiler records them as those tags, after the tags written above the declaration, and the tag rules that name them apply, such as `sealed` with a `const` class ([E0907](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0907.md)). The tags `.Sealed` and `.Synchronized` are retired ([E0294](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0294.md)).

A few words are modifiers in one position only, and nowhere else: `virtual` and `override` before the `get` or `set` of an accessor clause (`| virtual get:`, `| override set:`), `invariant` before `law` (`invariant law (...)`), and `reverse` before `rewrite` in a proof (`reverse rewrite`). The earlier spellings that wrote a modifier after a dot, such as `let.override`, `get.virtual` and `law.invariant`, are retired ([E0273](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0273.md)); writing the word both before and after the dot is E0274. `neura check --fix` rewrites each retired form, putting the word among the modifiers already written in the canonical order.

<!-- example: check -->
```neura
let Shape = class (
    export let area = func -> int => 0;
);

sealed let Square = class : Shape (
    export override let area = func -> int => 4;
);

synchronized let Counter = class (
    let count: int = 0;
    export let add = func -> int {
        count = count + 1;
        return count;
    };
);
```

### Closed and open declarations

On a definition, the introducer also says whether it can be replaced. `const` is closed: a class declared `const` cannot be extended ([E0912](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0912.md)), and a method declared `const` cannot be overridden, nor implemented again where an interface gives it a body ([E0913](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0913.md)). `let` is open: a class or interface can be extended or implemented, and a method can be overridden. `last` is never a definition's introducer: `last` on a function, a method or a type is [E0582](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0582.md), with no fix. A local function value (`last f = func ...` in a block) is a value, and `last` may introduce it.

| Declaration | `const` | `let` |
| --- | --- | --- |
| class | cannot be extended | can be extended |
| module | complete and cannot be extended | may leave requirements open and can be extended |
| method of a class or module | cannot be overridden | can be overridden |
| `override` method | overrides and closes (`override const`) | overrides and stays open (`override let`) |

Some definitions can only be closed, because nothing extends or overrides them, and are written `const`: a function at file level, a static function, an extension function, the function members of a `const` class (its constructor and destructor included) and of a `const` module, an enum, a record, a singleton and the function members of a singleton. `let` there is [E0582](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0582.md), whose fix writes `const`. An interface is open and is written `let`, and so is an interface's requirement without a body, which each class that implements the interface gives one; `const` on either is [E0583](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0583.md). A `let` function of a `let` class or module stays open, and nothing reports it. `let Alias = Type;` binds a name to a type that exists and is no definition, so neither error applies to it.

<!-- example: check -->
```neura
let Shape = class (
    export let area = func -> int => 0;
    export const name = func -> string => "shape";
);

const Square = class:Shape (
    export last side: int = 2;
    export override const area = func -> int => side * side;
);
```

`Square` cannot be extended, `Shape.name` cannot be overridden, and `Square.area` overrides `Shape.area` and closes it. A `const` class still dispatches through an interface it implements: `const` closes subclassing, not interface dispatch. A member whose type is written as a function type, `let f: func(int) -> int`, is a field that holds a function value, not a method: `let` makes it assignable. The tag `.Final`, which closed a class or method before, is retired ([E0234](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0234.md)).

### Module requirements

An [open module](Module-Interfaces#open-and-closed-modules) can require a function, a value (`export const Limit: int;`), a compile-time value (`export comptime Size: int;`) or an associated type (`export const Item: type;`). A provider supplies each one with a plain export. An associated type binds an alias. The [`.Opaque` tag](Module-Interfaces#member-roles) gives the alias a distinct type outside its module.

<!-- example: check -->
```neura
let Switch = module (
    export const Names: table<bool, string>;
    export const name = func(on: bool) -> string => Names[on];
);

const English = module:Switch (
    export const Names = table (false => "off", true => "on");
);

const active = func<S: Switch>() -> string => S.name(true);
last label = active<English>();
```

Here the [table](Collections#finite-tables) stores a name for each key. The inherited function reads the provider's table, so `label` is `"on"`. A [module parameter](Module-Interfaces#module-parameters) selects the provider at compilation. A [module handle](Module-Interfaces#module-handles) of type `module<Switch>` can select a provider at run time.

An exported [law](Module-Interfaces#laws-as-the-modules-contract) is part of the contract every provider must meet. A [`.MaxSteps` budget](Tags#resource-management) on a function bounds the steps each call may take, including calls made by its implementation.

### Deferred assignment

A local `last x: T;` is assigned by a plain assignment `x = value;`. The compiler checks each such binding with a definite-assignment analysis over the function body, before lowering. At each point the binding is unassigned, assigned, or assigned on some paths but not others. Branches merge as follows: after an `if` with an `else`, a `match`, or a `select`, a binding is assigned when every arm that can reach the end of the statement assigned it. An arm that ends in `return`, `break`, `continue`, or `trap_with_message(...)` does not reach the end. An `if` without an `else` merges with the path on which its condition is false. A Boolean literal condition selects one arm, so `while (true)` without a `break` does not end. A loop leaves the state as it was before the loop.

- **Read.** Reading `x`, including in `x += 1`, `x++`, or `x.field`, requires `x` to be assigned on every path to the read (`E0441`). The error points at the declaration and names a branch that skips the assignment, such as an `if` condition that can be false or a `match` arm.
- **Assign.** Assigning `x` where it is, or may be, already assigned is an error (`E0440`), and so is `x += value` or `x++` after the assignment.
- **Loops.** An assignment inside a loop body, condition, or step to a `last` binding declared outside that loop is an error (`E0442`), because the loop could run it twice. This holds even when a `break` follows the assignment. A binding declared inside the loop body is a new binding on each iteration and can be assigned there.
- **Closures.** A lambda copies the locals it captures when it is created, so a lambda that uses `x` must be created where `x` is assigned on every path (`E0443`). A lambda cannot assign a captured binding (`E0402`).
- **Scope.** The rules apply from the declaration to the end of its block. A name declared in an inner block, a parameter of a nested lambda, a `match` arm binding, or a for-each element hides `x`.

The analysis follows the syntax, not values: it treats every condition other than a Boolean literal as possibly true and possibly false, and a `&&` or `||` right operand as possibly skipped. A binding that is declared and never read need not be assigned. NeuraIR records a deferred local as a declaration without a value ([NeuraIR 1.10](NirFormat#deferred-initialization)); the runtime traps a read before the first store in a frame, which the analysis rules out.

A `last` instance field follows the same rules within each `init`; [Object lifecycle](ObjectLifecycle#last-fields) states them. A module, file, or static binding cannot be deferred (`E0447`). A [multiple assignment](#multiple-assignment) assigns each of its deferred places by these rules, in the order of its stores.

### Multiple declarations

One `let`, `const`, or `last` declaration can declare several names: `let a, b = x, y;`. It is a statement of a block or a file, or the initializer of an `if` or a `for` loop: `for (let i, j = 0, n - 1; i < j; i, j = i + 1, j - 1) { }`. A multiple declaration is a statement, not a member list: a class or module member, a class header's component, and a declaration with modifiers or tags declare one name each, so each member is declared on its own (`E0202`, and `E0909` for tags).

```text
multiple-declaration := ("let" | "const" | "last") group ("," group)* ["=" value ("," value)*] ";"
group                := name ("," name)* [":" type]
```

- **Types.** The names are grouped as [grouped parameters](#grouped-parameters) are: a type written after a name belongs to that name and to the names before it back to the previous type. `let x, y: int = 1, 2;` gives both names `int`, and `let id: int64, name: string = get();` gives each its own type. Names after the last type have none, and take the type of their value: `let a: int, b = 1, "x";` gives `b` the type `string`. This is the one difference from grouped parameters, where a name after the last type is `E0214`.
- **Values.** There is one value for each name, in order, or a single tuple of as many elements, which is taken apart as `let (a, b) = pair;` takes it ([Tuples](Types#tuples)). A value is checked against its name's type, which it takes as its expected type, so `new` without a class constructs the named type. A single tuple is checked element by element: each element against its name's type, so an element may be of a subclass of it, as one value may. Any other count is `E0436`; a single value that is not such a tuple is `E0426`.
- **Order.** In a block, the values are evaluated from left to right, and then the names are bound, so no name is in scope in the values. At file level, the names are globals, which every initializer of the file can read; each global is initialized as the single declarations `let a = x; let b = y;` would be, in the order of the names, so a constant value is set before any initializer runs. A single tuple is evaluated where the declaration stands, before its first name is initialized.
- **`_`** declares no name: its value is evaluated and dropped.
- **Deferred.** `last a, b: T;` declares each name without a value, to be assigned exactly once later, by the rules of [deferred assignment](#deferred-assignment); every name needs a type (`E0444`). `let` and `const` need values (`E0404`). A primitive reference (`&T`) is declared in a declaration of its own (`E0428`).
- **Values, not definitions.** A multiple declaration declares values. A value that the name's single declaration would make a definition is [E0204](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0204.md), whatever the declaring word: a type form anywhere, and at file level a function literal for a name without a written type, which `const f = func ...;` would make a function. Each definition is declared on its own. A call that returns functions (`const f, g = make_pair();`), a written function type, and a function literal in a block give values.

<!-- example: check -->
```neura
let Point = class (
    export let x: int = 0;
);

let width, height = 640, 480;
const origin, corner: Point = new, new;
let label: string, scale: float64 = "zoom", 2.0;

const split = func(total: int) -> (int, int) {
    return (total / 2, total % 2);
};

const describe = func() -> int {
    let half, rest = split(width);
    last low, high: int;
    low, high = half - rest, half + rest;
    return low + high;
};
```

The listed destructuring of 0.3.0, `let (a, b) = x, y;`, is retired: it is [E0224](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0224.md), whose fix writes `let a, b = x, y;`. Names in parentheses take a single tuple.

### Multiple assignment

`a, b = x, y;` assigns several places in one statement: two or more places, `=`, and one value for each place or a single tuple of as many elements. A place is anything a plain assignment can assign: a binding, a field, an element of an array or a list, a field with a setter, or a deferred `last` binding; `_` takes a value and drops it. Only `=` assigns several places (`E0202` for `a, b += 1, 2;`). It is a statement, and may be the initializer or the step of a `for` loop: `for (let i = 0; i < j; i, j = i + 1, j - 1) { }`.

The statement runs in three phases:

1. **Places**, from left to right: the receivers and indices of each place are evaluated and kept. An element place keeps its collection and its index, never the address of an element. The object that holds a field place is of a class type, which never holds nil ([Optional types](Types#optional-types)), so it is not checked: a place reached through an optional, `opt.x` with `opt: C?`, is `E0592` until a test narrows `opt`, as in a single assignment, and `opt?.x` is not a place (`E0233`).
2. **Values**, from left to right.
3. **Stores**, from left to right: each place is stored, or its setter called, with its value. An element's index is checked against its collection's length at its store, not before.

A trap in the first or second phase leaves every place as it was. A trap at the store of place *k* leaves the stores of places 1 to *k* − 1 done and the others not. Each store forgets what a test proved of its place, as a single assignment's does: after `a, b = nil, 1;` a read through `a`, an optional tested before, is `E0592` again.

Since every value is computed before any store, `a, b = b, a;` swaps two bindings and `xs[i], xs[j] = xs[j], xs[i];` two elements, also when `i == j`. A function a value calls sees the places as they were: in `xs[0], xs[1] = 10, shrink(xs);`, where `shrink` removes the list's first element, both indices are those of the list after `shrink` ran, and a store past its new end traps.

The same binding, or the same chain of fields from one binding, written twice among the places is `E0598`: `a, a = 1, 2;` and `p.x, p.x = 1, 2;`. Elements are not compared, since their indices are known only when the statement runs.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let a, b = 1, 2;
        a, b = b, a;
        let xs: List<int> = new([1, 2, 3]);
        xs[0], xs[2] = xs[2], xs[0];
        console.print_line($"{a} {b} {xs[0]} {xs[2]}");
        return program.ExitCode.Ok;
    };
);
```

```text
2 1 3 1
```

### Documentation comments

Start each line of a documentation comment with `///` and place it immediately above the definition it describes, or above its [tags](Tags); a comment between the tags and the definition documents it too. Consecutive documentation lines form one block. An empty `///` line adds a paragraph break. A blank source line or an ordinary `//` comment ends the block. An inline comment after code has ordinary comment behavior.

<!-- example: check -->
```neura
/// @brief Doubles an integer.
/// @param value The input to double.
/// @return The result of adding the input to itself.
const twice = func(value: int) -> int => value + value;
```

Documentation attaches to bindings, functions, modules, classes, interfaces, enums and their variants, and class casts. Place a separate block immediately above the `or` of an overload alternative to document that signature. Destructured bindings share the comment above the declaration. These comments have no effect on type checking or execution.

`neura docs <file.nra>... [-o <index.json>]` exports a versioned JSON index for editor integrations. It parses the named sources, so imports can remain unresolved. Each file contains the documented symbols with their scope, signature, declaration range, selection range, and documentation. Ranges carry a one-based line and Unicode scalar column plus a zero-based UTF-8 byte offset and byte length. The index preserves raw comment text after stripping the `///` prefix and one following space. It also records line-start Doxygen commands beginning with `@` or `\`, including parameter subjects and directions. [Doxygen documentation blocks](https://www.doxygen.nl/manual/docblocks.html)

To generate documentation with Doxygen itself, use `neura docs --doxygen <file.nra>` as its input filter. The filter emits declaration stubs at their original source lines and retains attached comments. The JSON index also includes function-local definitions and Neura-formatted signatures.

```text
FILE_PATTERNS     = *.nra
EXTENSION_MAPPING = nra=C++
INPUT_FILTER      = "neura docs --doxygen"
EXTRACT_ALL       = YES
```

The filter represents modules as namespaces and uses named placeholders for Neura types such as arrays and lists. Use the original source or the JSON index for Neura-specific syntax and local definitions. [Doxygen input filters](https://www.doxygen.nl/manual/config.html#cfg_input_filter)

## Functions and control flow

Function parameters use `name: Type`. Arguments are evaluated left to right, in the order they are written. A function with no parameters may omit `()`, and a `void` function may omit `-> void`. A block body uses `return` to exit the function. A non-`void` function must return a value on every reachable path. A `void` function may fall through.

A [primitive reference parameter](Types#primitive-references) such as `value: &int` receives an alias to the caller's storage. Its argument uses the ordinary expression spelling, such as `increment(count)`.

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

const twice = func(value: int) -> int => value * 2;
const forty_two = func -> int => twice(21);
const reset = func {
    // A zero-parameter void function.
};
```

`=> expression` gives a function an expression body. The expression supplies the result of a non-`void` function. A `void` function evaluates the expression for its effects.

Every declaration ends with `;`, whatever its value: an expression, a function with an expression or block body, a class, or a module. Statement blocks, such as the bodies of `if`, `while`, `for`, `match`, and `scope`, and a bare `{ }` block, do not take a `;`.

### Function overloads

Join alternatives with `or func` in one file, module, or class declaration. Each alternative has its own parameters, result, and body. They share the binding name and visibility.

<!-- example: check -->
```neura
import Std.Io.Console as console;

const write = func(text: string) {
    write(text, text.byte_length);
} or func(text: string, byte_count: int) {
    console.print_line(text.slice(0, byte_count));
};
```

An overload group is one declaration, so it ends with `;` after its final alternative.

The compiler first keeps the alternatives a call applies to: those whose parameters its positional arguments, [labels](#named-arguments), and [defaults](#default-values) fill exactly once, which without labels or defaults means an equal count. With several candidates, it ranks each argument's match at the parameter it fills, in this order. A parameter filled by its default takes no part, and no rule prefers the alternative with fewer defaults.

1. An exact type match. Numeric literals prefer their default width when the value fits. An existing primitive reference is an exact match for its reference type.
2. An assignable type, such as a class upcast, or `D?` for a parameter `B?` with `D` a subclass of `B`. A more specific parameter type wins between assignable alternatives.
3. Binding a primitive reference to an ordinary mutable place with the same primitive type.
4. A contextual literal match. Numeric and nested collection literals must fit the candidate's types. For `nil`, which fits only an optional parameter, a more specific type wins.
5. A [lift](Types#optional-types) of a `T` into a parameter `T?`, a literal included. Two alternatives that both lift one argument are ambiguous, so `f(x: int) or func(x: int?)` called with `5` takes the first, and `g(x: Base?) or func(x: Derived?)` called with a `Derived` is ambiguous.
6. A [conversion](Types#conversions) to the parameter type. It ranks the candidate, so that the error names the alternative the argument meant, but an argument is never converted where it is passed: the call is [E0584](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0584.md) until the argument is written `value as T`.

One candidate beats another if it ranks at least as high on every argument and higher on at least one. The compiler selects the unique candidate that no other candidate beats. A tie or conflicting preferences produce an ambiguity error. Declaration order plays no part, and neither does the expected result type, except among the alternatives of a class's `convert`, which differ by result alone ([Conversions](Types#conversions)). The receiver and arguments are evaluated in the usual order.

Distinct alternatives must have distinct resolved parameter types or counts. For example, `func(value: int)` and `func(other: int32)` in one group are duplicates because `int` aliases `int32`. Alternatives require bodies and fixed arity and take no function type parameters. They may use the type parameters of an enclosing class. Call a group directly or use a lambda to select an alternative for a function value. [Constructor overloads](ObjectLifecycle#construction) use the same selection rules.

### Grouped parameters

A parameter list is a sequence of groups. A group is one or more names separated by commas, then `:` and one type that every name of the group takes. `func(x, y: float64, label: string)` is `func(x: float64, y: float64, label: string)`. A name without a type belongs to the next group that has one, and a group never reaches back across an earlier one: in `func(a: int, b, c: string)`, `a` is `int` and `b` and `c` are `string`.

<!-- example: check -->
```neura
const distance = func(x, y: float64, label: string) -> string {
    return label + (x + y).to_string();
};

const clamp = func(
    // The bounds share one type.
    low, high: int,
    .Note("the value to limit") value: int
) -> int {
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
};

// A group takes a type of any shape.
const same = func(a, b: record (count: int)) -> bool => a == b;
const apply = func(f, g: func(int, int) -> int, pair: (int, string)[]) -> int => f(1, 2) + g(3, 4);
```

| Rule | Detail |
| --- | --- |
| The type is parsed once. | Every parameter of a group has that one type. |
| Each parameter keeps its own name and tags. | A [tag](Tags) before a name applies to that name only. Diagnostics name the parameter, and the group's type keeps its own span. |
| Grouping applies to every parameter list. | Functions, methods, constructors, function values and lambdas, and each alternative of an [overload group](#function-overloads). |
| A variadic parameter is a group of one name, and it is last. | `func(a, b: int, items: ...string)` is valid. `func(a, items: ...string)` is `E0207`, because `a` would take the variadic type. |
| A list may not end in names without a type. | The error `E0214` is at the first untyped name, also in a list that mixes typed groups with trailing untyped names. Only a lambda may leave every parameter untyped, where a function type is expected ([below](#function-values-and-closures)). |
| Duplicates are found after expansion. | A repeated name is `E0303`, and overload alternatives with equal signatures are `E0433`: `func(a, b: int)` and `func(a: int32, b: int32)` are equal because `int` aliases `int32`. |
| Locals, fields, and enum payloads are not grouped. | `let a, b: int;` and `Point(x, y: int)` stay errors. |

Tooling follows the expansion: signature help, hovers, and the documentation index count and name each parameter. `neura fmt` keeps the grouping and comments as written; it neither groups nor ungroups a list. A grouped list lowers to the NeuraIR of the written-out list. The two build the same image, apart from a source map, which records where each is written.

### Named arguments

An argument written `name: value` is a named argument: it gives its value to the parameter of that name. Positional arguments come first and fill parameters from the left; every argument after the first named one is named. Every parameter receives exactly one value, from a positional argument, a named argument, or its [default](#default-values).

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

const schedule = func(job: string, retries: int = 3, urgent: bool = false) -> string {
    return job + " " + retries.to_string() + " " + urgent.to_string();
};

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(schedule("backup"));
        console.print_line(schedule("backup", urgent: true));
        console.print_line(schedule(urgent: true, job: "restore", retries: 0));
        return program.ExitCode.Ok;
    };
);
```

```text
backup 3 false
backup 3 true
restore 0 true
```

| Rule | Detail |
| --- | --- |
| An argument is named when it starts with an identifier directly followed by `:`. | No expression starts that way, so no other call changes meaning. After the label the value is a whole expression, including a conditional or a range with a step. A label is not a use of a binding: `f(count: count)` names the parameter `count` and passes the local `count`. |
| Labels are resolved at compile time against the declaration the call names. | A function, a method, a constructor (`new T(...)`, `super.init(...)`), or the call of a `spawn`. The parameter names of an exported declaration are part of its interface: renaming one breaks callers that name it. An unknown label is `E0482`, a parameter given two values `E0483`, a positional argument after a named one `E0225`, and a parameter without a value `E0407`. |
| Some calls are positional only (`E0484`). | A call through a function value, whose type carries neither names nor defaults; a call of an intrinsic member such as `append` or `slice`; an enum constructor, whose named payload is written `Variant { name: value }`; a call of a function with a variadic parameter; and a call that would pass a [primitive reference](Types#primitive-references) argument out of parameter order. A named function read as a value loses its labels and defaults. |
| An override keeps its base's parameter names. | The parameter names of an override equal those of the method it overrides, position by position, and the names of an implementation equal those of the interface method (`E0560`). A call therefore means the same whatever the static type of its receiver. |

A named call is evaluated in the order it is written, not in parameter order. The receiver of a method call is evaluated first. Then each written argument is evaluated, left to right, and admitted to its parameter: a primitive reference is bound, before the next argument is evaluated. Then each omitted parameter receives its default, in declaration order, and the call is made. For a spawned call the parent admits the arguments before starting the task. A trap in an argument ends the run there, so no later argument is evaluated. A call whose written order is the parameter order compiles to the positional call, and builds the same image apart from its source map.

### Default values

A parameter may give a default, `name: Type = constant`, which a caller that leaves the parameter out passes. A parameter with a default may be followed by one without: a caller reaches the later one by name, or supplies both by position.

<!-- example: check -->
```neura
const Light = enum (Red, Yellow, Green);

const paint = func(color: Light = Light.Red, width: int = 1, label: string = "") -> int => width;
const later = func(first: int = 1, second: int) -> int => first + second;

let narrow = paint();
let wide = paint(width: 3);
let both = later(second: 2) + later(5, 6);
```

| Rule | Detail |
| --- | --- |
| A default is a literal constant of the parameter's type. | A Boolean, integer, float or string literal, a numeric literal with unary `-`, `nil` for an optional type (its `None`; a class or interface type is never absent, so `nil` is no default of one, `E0425`), or a variant without payload written with its enum (`Light.Red`, `Optional<int>.None`). On an optional parameter `T?` a constant of `T` is lifted as an argument is ([Optional types](Types#optional-types)): `text: string? = "x"` and `light: Light? = Light.Red` pass a present value; on `T??` only `nil` and constants of `T??` itself are defaults. It contains no call, no `new`, no name of a binding, and no other parameter (`E0485`). It is checked once, at the declaration, with the rules of a literal initializer. |
| A default belongs to one parameter of a named function, method or constructor. | A group of several names takes none: `func(x, y: int = 1)` is `E0226`; write `x: int, y: int = 1`. Neither does a variadic parameter, any parameter of a function that has one, a primitive reference parameter, a parameter of a lambda or of a function type, an enum payload field, or a parameter of a host, kernel, scheduler or callback binding. A type that mentions a type parameter takes only the literal `nil` as its default, and only when the type is optional, `Cell<T>?` or `T?`. |
| The caller inserts the default. | A caller built against an earlier default keeps it until it is rebuilt. A `.nir` module records each default on its parameter, so a program built against the module inserts it too ([NeuraIR format](NirFormat#revision-110-symbol-attributes-and-deferred-initialization)). |
| An override keeps its base's defaults. | A literal `nil` default of an optional parameter is inherited when omitted in an override or an interface implementation whose parameter has the same optional type. Other defaults must be written with the same value, and adding or changing a default remains an error (`E0561`). A call through either static type passes the shared default. |
| Overload alternatives are not told apart by defaults. | An alternative applies when every parameter the call leaves without a value has a default. Two alternatives that a call cannot rank are ambiguous (`E0409`), also when one of them needs fewer defaults. |

### Variadic parameters

A named function can mark its final parameter `items: ...T` to accept zero or more arguments assignable to `T`. Each call evaluates its fixed arguments and then its variadic arguments in source order. The function receives a new `T[]`. Reading a named variadic function as a function value exposes its packed signature, so an indirect call supplies the final array explicitly.

<!-- example: check -->
```neura
const count = func(items: ...int) -> int => items.length;
let three = count(10, 20, 30);
```

A bare `items: ...` packs mixed types into an array of `Std.Core.Variadic.Argument`. The variants retain strings, booleans, each floating-point width, and object references. Integers are widened to signed or unsigned 64-bit values. Other values with a built-in `to_string()` use that text representation. Pass an explicit representation for types without a value member. An existing `Argument` is passed through as-is. The standard library module also exposes the type for callers that want to match the variants or construct a pack directly.

`if (condition) { ... } else { ... }` selects a branch; `while (condition) { ... }` repeats while its Boolean condition is true. `break` exits the innermost loop and `continue` starts its next iteration. A condition is a `bool`, or an optional class or interface reference ([nil conditions](#nil-conditions)); no other type is a condition. See [core.nra](https://github.com/libneura/neura/blob/main/examples/guide/core.nra).

### If initializers

An `if` condition may open with one `let` or `const` declaration and a `;` before the condition. The declaration is evaluated once, before the condition. Its names are in scope in the condition, the `if` body, and every `else` branch, and nowhere after the statement.

<!-- example: check -->
```neura
const lookup = func(key: int32) -> (bool, int32) {
    return (key > 0, key * 2);
};

const describe = func(key: int32) -> int32 {
    if (let (found, value) = lookup(key); found) {
        return value;
    } else {
        return -1;
    }
};
```

The declaration is a `let` or a `const` that binds one name, binds [several names](#multiple-declarations), or destructures, under the ordinary rules for that word: a `const` name is a constant scoped to the `if`, as in a `for` initializer. `last` ([E0202](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0202.md)), a second declaration, and any other statement are rejected there. An `else if` may carry its own initializer, and it also sees the names of the initializers before it. `while` and `return if` take no initializer.

### Nil conditions

An optional class or interface reference, `C?`, used as a condition is true when it is present and false when it is absent. `if (value)` is `if (value != nil)`, and `if (!value)` is `if (value == nil)`, with the same [narrowing](Types#narrowing). The same test applies in `while`, in the condition of an `if` expression, and to an operand of `!`, whose result is a `bool`.

<!-- example: check -->
```neura
let Node = class (
    export let next: Node? = nil;
);

const length = func(first: Node?) -> int32 {
    let count = 0;
    let node: Node? = first;
    while (node) {
        count += 1;
        node = node.next;
    }
    return count;
};
```

Only optional class and interface references are conditions this way ([E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md)). A class type without `?` is never absent, so it is not a condition. An integer, a string, an array, and an optional of any other type, `int?` or a record's, is not either; test it with `!= nil`.

A test narrows as [Narrowing](Types#narrowing) states: an optional local or parameter, and a `last` or `const` field read through a path no call can change, has its payload type where the test proves it present. Optimized builds can omit a separate nil check for a field or method receiver when the executable code establishes the proof.

### Nil-access and nil-argument warnings

A class or interface type is never absent, and a reference that may be absent is a `C?` ([Optional types](Types#optional-types)). A member read through a `C?` is [E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md), and `nil` or a `C?` where a type without `?` is expected is [E0425](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0425.md) or [E0403](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0403.md), so the warnings [`nil-access`](https://github.com/libneura/neura/blob/main/docs/diagnostics/W0006.md) and [`nil-argument`](https://github.com/libneura/neura/blob/main/docs/diagnostics/W0007.md), and the nil analysis that reported them, are retired. Their names are still accepted by `-W`, `-Wno-`, `.Allow` and `.Deny`.

### Function values and closures

A lambda is a function expression with parameters and a body. Its type lists the parameter types in order, followed by the result. An invocation evaluates the callable expression first and its arguments from left to right.

<!-- example: check -->
```neura
const make_adder = func(offset: int) -> func(int) -> int {
    return new func(value: int) -> int {
        return value + offset;
    };
};

let add_two = make_adder(2);
let result = add_two(40);
```

A lambda may leave all of its parameters untyped, `func(a, b) => a + b`, where a function type is expected: as the argument of a parameter of function type, as the result of a function whose result is a function type, as the value of a binding, field or element with a function type. The expected type gives the parameter types, and the result type unless the lambda writes one, which must then be the expected one. A lambda that takes a different number of parameters, or writes another result type, is `E0481`; one without an expected function type, a list that mixes typed and untyped parameters, and an untyped list in a named declaration are `E0214`. Passed to a [generic function](Polymorphism#type-argument-inference), an untyped lambda takes its parameter types once the earlier arguments solve them, and its expression body then gives its result type. Passed to an [overload group](#function-overloads), it fits each alternative whose parameter is a function type with as many parameters; its body is not used to choose, so two such alternatives are ambiguous. Once typed, it is an ordinary lambda, and builds the image of the lambda with its types written.

<!-- example: check -->
```neura
const transform = func<T, U>(items: List<T>, convert: func(T) -> U) -> List<U> {
    let result: List<U> = new;
    for (let item: T in items) {
        result.append(convert(item));
    }
    return result;
};

let words: List<string> = new(["a", "bc"]);
let lengths = transform(words, func(word) => word.byte_length);   // List<int32>
let add: func(int, int) -> int = func(a, b) => a + b;
```

Functions with the same parameter and result types have the same function type. A function value can be assigned, passed as an argument, returned, and stored in a field or collection. Parenthesize the function type before a collection suffix to write an array of functions, such as `(func(int) -> int)[]`. A named non-generic function used as a value is callable through the same interface. Reading a class or interface method as a value binds its receiver and keeps normal virtual dispatch.

A lambda captures the values of enclosing parameters and local bindings it uses when it is created. A captured binding cannot be reassigned within the lambda. Capturing an object or collection keeps a reference to the same instance, so updates to its contents are visible. A lambda in a class method can use its enclosing receiver, and a nested lambda can capture values available to its enclosing lambda. Module and file globals are read when the body runs.

A noncapturing function value uses a static descriptor. A capturing lambda or bound method that stays in its creating block uses that block's region. Returning it, storing it in a collection or heap field, or passing it to a parameter that retains it requires `new func` or `new bound(receiver.method)`. The receiver of `new bound` is evaluated once when the environment is created. An owned environment cannot capture a frame array or a borrow of a frame binding. [E0453](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0453.md) reports a capturing callable that escapes without explicit construction. A capturing [generator](#generators) follows the same rule with `new iterator(...) -> T { ... }`, and [E0479](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0479.md) reports one that escapes without it.

Signatures, captures, and local types in a closure can mention the type parameters of the enclosing function, class, or method. The compiler specializes the function type and capture layout with that declaration. A generic function is called with its type arguments written or [inferred](Polymorphism#type-argument-inference). Use a named function declaration when a function needs to call itself by name. A closure resolves implicit module members in the enclosing declaration's module.

### defer

`defer call;` registers one call to run when the enclosing block is left ([design](https://github.com/libneura/neura/blob/main/docs/design/Lifetime030.md), implemented, proposed). The callee, the receiver and the arguments are evaluated once, in written order, at the statement, and saved; later assignments to the bindings they were read from change nothing, while an object or array that was saved is the same instance when the call runs. The call runs once when its block is left by falling off its end, `return`, `break`, `continue`, or a propagating `?`. Calls deferred in one block run last in, first out, and a `defer` that is not reached registers nothing. A `defer` belongs to the innermost block that contains it, so a loop body runs its deferred calls at the end of each iteration and a branch of `if` at the end of the branch. A `return` evaluates its value first, holds it while the deferred calls run, and then returns it.

The operand is one call of a function, a method, a static function, or a function value. A block, a `new` expression, `spawn`, an optional-chained call, and any other expression are [E0219](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0219.md), and the call's result type must be `void` ([E0471](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0471.md)), because nothing can read a deferred call's result. `defer` is written in a function body, a lambda, a constructor or a destructor; at file level it is [E0472](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0472.md). A trap in a deferred call ends the run, and the deferred calls registered before it do not run: nothing runs after a trap or `Process.exit`.

`defer` is a [reserved word](#reserved-words): it begins this statement at the start of a statement before a name, `{`, `new` or `spawn`, and it names only a member.

<!-- example: check -->
```neura
import Std.Io.Console as console;

let Audit = class (
    export let end_section = func(name: string) -> void {
        console.print_line("end " + name);
    };
);

const import_items = func(audit: Audit, count: int) -> int {
    defer audit.end_section("import");
    for (let index = 0; index < count; index++) {
        defer console.print_line("item " + index.to_string() + " done");
        if (index == 2) {
            return index;
        }
    }
    return count;
};
```

### using

`using (const name = value) { body }` binds a resource for its block and closes it on every exit from the block ([design](https://github.com/libneura/neura/blob/main/docs/design/Lifetime030.md), implemented, proposed). The value is evaluated once and bound to the fixed `name`, visible in the block only. An annotation, `using (const name: Type = value)`, gives the value an expected type and is the binding's type. The binding's type implements `Std.Io.Closeable.Closeable` ([E0474](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0474.md)), so it is never absent: a resource that may be absent, of type `C?`, is tested for nil first, and `using` binds the present value, as in `if (found != nil) { using (const r = found) { ... } }`. An acquisition that returns early through `?` or traps registers nothing. The bound reference is saved, and `close` is called exactly once on that object when the block is left, however it is left. Nested `using` blocks close in reverse order of acquisition, and a block's deferred calls and closes run last registered first, before the block's `scope`, if it is one, joins its tasks.

A failed close is never ignored, so `using` is written in a function or lambda that returns `Result<T>` ([E0473](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0473.md)). Its `T` holds no storage that belongs to the frame, such as an array: a returned value passes through the close, which may replace it. This holds for `Result<int[]>` as written and for a generic `Result<T>` that a call such as `read<int[]>(...)` makes one; return a list instead. On a `return`, the returned value is combined with the close by the rule of `Std.Io.Closeable.release`: a successful close leaves it unchanged; a failed close after `Ok` returns the close error; a failed close after `Err` returns a `Context` error whose cause is the original error and whose message is `closing the resource also failed: ` and the close error's message. Two nested blocks apply the rule innermost first. On falling off the end, `break` or `continue`, a failed close returns its error from the function, after the cleanups of the enclosing blocks; execution does not go on as if it had succeeded. The resource stays closed when `close` fails.

The resource may not leave its block ([E0475](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0475.md)): it is not returned, stored outside the block, sent on a channel, captured by a function value that a callee retains, or passed to a parameter whose [retention summary](IrOptimization#effect-summaries) is "retained elsewhere" or unknown. A value that retains it, such as a reader built over it, is scoped with it. A `spawn` that captures it belongs in a `scope` inside the `using` block, which joins the task before the close. The form binds one resource with `const`, never `let` or `last`, and its block takes no `;` ([E0220](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0220.md)). The form without `const`, `using (name = value)`, is retired: it is [E0282](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0282.md), and `neura check --fix` writes `const ` before the name. `using` is a [reserved word](#reserved-words): it begins this statement at the start of a statement before `(` and `const`, before `(`, a name and `=`, or before a balanced `(...)` and `{`, and it names only a member.

<!-- example: check -->
```neura
import Std.Fs.File as files;
import Std.Fs.Path as paths;
import * from Std.Core.Result;

const first_bytes = func(path: paths.Path) -> Result<int> {
    using (const source = files.open(path, files.OpenMode.Read)?) {
        let data = source.read(16)?;
        return Result<int>.Ok(data.length);
    }
};
```

### Generators

`iterator(parameters) -> T { body }` is a generator: a function value of type `func(parameters) -> Sequence<T>`, with `Sequence` the class of `Std.Collections.Sequence` ([design](https://github.com/libneura/neura/blob/main/docs/design/Lifetime030.md), implemented, proposed). It is written wherever `func` is: as a binding's initializer, as a member of a class or module, where it may read `instance`, or as an argument; a named one may have type parameters. The element type is required ([E0221](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0221.md)), and the parameters follow the grouped-parameter rules. Calling a generator evaluates its arguments, allocates its state and returns a sequence; it runs none of the body. In the body, `yield value;` gives the next element, checked against `T`; `return;` and the end of the body finish the generator, and `return value;` is [E0478](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0478.md). `yield` is a statement only directly in a generator's body ([E0222](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0222.md)); there a binding named `yield` is [E0311](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0311.md).

The sequence is lazy. The first `has_next()` with nothing buffered runs the body to its next `yield` or its end; further calls while a value is buffered run nothing. `next()` returns the buffered value, after running the body as `has_next()` does when nothing is buffered, and never runs past the `yield` it consumes. After the body ends, `has_next()` is false and `next()` traps with `no such element`. Advancing a generator from inside its own body traps with `invalid state: generator already running`, and separate calls give independent generators. The sequence is used once, as every `Sequence` is, and abandoning it, for example with `break` in the loop that consumes it, runs nothing more.

A generator suspends at each `yield`, so the bindings in scope there live in its state. A `yield` is not inside a `scope` block and does not follow a `defer` in a block that encloses it ([E0476](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0476.md)), and no array, primitive reference, or tuple or enum that holds one is in scope at a `yield`, nor is a parameter of such a type ([E0477](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0477.md)); a list is the owned alternative, and an array in a block that ends before the next `yield` is accepted. A generator's body holds no `using`, since it returns no `Result` ([E0473](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0473.md)); a lambda inside it may.

A generator that reads outer bindings keeps them in its state, which lives as long as its sequences. Like a capturing function value, one that leaves the call that creates it, by being returned, stored, or retained, is written `new iterator(...) -> T { ... }`, which owns its captures ([E0479](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0479.md)). A generator that captures nothing needs no `new`.

`iterator` begins a generator only when it is followed by an optional `<...>`, a balanced `(...)`, and `->` or `{`, so `collection.iterator()`, `let iterator = ...` and a call `iterator(x)` keep their meaning.

<!-- example: check -->
```neura
import Std.Collections.Sequence as sequence;

const squares = iterator(count: int) -> int {
    for (let index = 0; index < count; index++) {
        yield index * index;
    }
};

const small = func() -> int {
    let total = 0;
    for (let square: int in squares(10).filter(func(value: int) -> bool => value < 30)) {
        total = total + square;
    }
    return total;
};

const counting_from = func(base: int) -> func() -> sequence.Sequence<int> {
    return new iterator() -> int {
        yield base;
        yield base + 1;
    };
};
```

## Loops

Neura supports pre-test, post-test, infinite, three-part, and for-each loops. The `for`-each form accepts an array, list, or an implementation of `Iterable<T>`.

<!-- example: check -->
```neura
import Std.Io.Console as console;

const sum_to = func(limit: int32, names: List<string>) -> int32 {
    let total: int32 = 0;
    let current: int32 = 0;

    do {
        total += current++;
    } while (current <= limit);

    for (let i: int32 = 0; i < limit; i++) {
        total += i;
    }

    for (let name in names) {
        console.print_line(name);
    }
    return total;
};
```

**Post-test and endless loops.** `do { body } while (condition);` runs the body at least once. The Boolean condition is evaluated after the body falls through or executes `continue`. The body's local bindings are scoped to the body. A `break` or `return` skips the condition. `loop { body }` repeats its body until a `break`, a `return`, or a trap. `do` begins only the post-test loop: a `do` block that no `while` follows is retired, as [E0281](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0281.md), and `neura check --fix` writes `loop` for the word.

**Three-part `for`.** `for (initializer; condition; step) { body }` runs the initializer once, then tests the condition before each iteration and runs the step after each iteration. The initializer is a binding, an assignment, an expression, or empty; a binding declared there is visible in the condition, the step, and the body, and not after the loop. The condition must be `bool`; when it is omitted, as in `for (;;)`, it is `true`. The step is an assignment, an expression, or empty, and cannot contain `break`, `continue`, or `return`. `continue` runs the step and then tests the condition; `break` leaves without running the step.

**For-each.** `for (let name in collection) { body }` visits the elements of an array or list in index order. `const` instead of `let` makes the element binding constant. An optional annotation, `let name: Type`, must accept the element type. The element binding is scoped to the body, and the body cannot declare another binding with its name.

- The collection expression is evaluated once, before the first iteration.
- Each iteration reads the element at the next index, binds it, and then runs the body. `continue` advances to the next element; `break` and `return` leave the loop without advancing.
- Assigning to an element by index during the loop is allowed. A later iteration sees the new value.
- For a list, the loop captures the list's *structural version* when it starts. Every successful `append` or `remove_at` on the list, through any alias, changes the version. Before each advance, including the one that would end the loop, the loop compares the current version with the captured one. If they differ, the run traps at the `for` statement with trap reason 5 ("collection modified during iteration"). A removal followed by an append therefore traps even though the length is unchanged. Arrays cannot change length, so a for-each over an array needs no check.
- A range literal in a for loop does not allocate. When the collection expression is itself a range literal, `start .. stop` or `start ..= stop`, with or without `: step`, braced or parenthesized, the loop counts through the range's elements instead of building it. The bounds and the step are evaluated once, in written order; the element type and the elements are those of the built range; and a zero step or an over-long range fails before the first iteration with the failure of the built range ([Ranges](Collections#ranges)). Only the stack or heap limit that the built collection would need no longer applies. The element binding is fresh in each iteration, as for an array, and reassigning it does not change the next element. Because nothing is built, a generator may `yield` inside such a loop. A range stored in a variable, passed, or returned is built as before.

These loop forms lower to NeuraIR's loop and branch operations. See [Backend](Backend#loops).

For an `Iterable<T>`, the loop evaluates its source once and calls `iterator()` once. It calls the iterator's `has_next()` before each advance, and calls `next()` to get each element. A `continue` returns to `has_next()`. A `break` or `return` leaves without another call. A library iterator enforces its collection's modification rules in these methods.

## Tasks, scopes, and select

A call can run as a *task*: an independently suspendable call that shares no mutable state with the task that started it. Three forms start tasks, wait for them, and choose between waits. [Concurrency](Concurrency) specifies them together with the runtime, the library, and the status of each part.

`scope`, `spawn`, and `select` are [reserved words](#reserved-words). The parser reads them as these forms in the positions below; they name only a member, so a module member named `select` is reached as `Module.select`, and `let scope = 3;` is [E0284](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0284.md).

```text
scope-statement  = "scope" [ "(" identifier ")" ] block
spawn-expression = "spawn" call
select-statement = "select" "{" [ arm { "," arm } [ "," ] ] "}"
arm              = ( [ ( "let" | "const" ) identifier "=" ] call | "_" ) "=>" block
```

| Word | Is a form when | Otherwise |
| --- | --- | --- |
| `scope` | It begins a statement and the next token is `{`, or the next tokens are `(`, one identifier, `)`, and `{`. | A name. `scope(name);` is a call, because `;` follows, and `scope = 3;` is an assignment. |
| `spawn` | It begins an expression and the next token is an identifier. | A name. `spawn(x)` is a call of a function named `spawn`; so is `spawn (f)(x)`. |
| `select` | It begins a statement and the next token is `{`. | A name. |

A `scope` statement is allowed only in a function body: a function, a method, or a lambda. In a top-level statement or an initializer it is an error, because globals are still being initialized.

### Scope

`scope { ... }` runs an ordinary block with one added rule. Every exit from it, whether by reaching the end, `return`, `break`, or `continue`, first waits until every task spawned in the block, and every task those tasks spawned, has finished. A `return` evaluates its expression before it waits. Waiting does not cancel a task. Scopes nest, and a task belongs to the nearest enclosing scope of its `spawn`. No task outlives its scope, so none outlives `main`. A runtime failure in any task ends the run at once without waiting ([Errors](Errors)).

`scope (name) { ... }` also binds `name`, a constant of type `Std.Concurrent.Scope`, in the block. Its `cancel()` requests cancellation of the scope's tasks, `is_cancelled()` reports it, and `cancel_after`, `cancel_at`, and `deadline()` set and read a deadline. Cancellation is cooperative: it wakes a task that is parked on a channel operation, a timer, or a cancellable host request with a `Cancelled` result, and a running task learns of it by asking `Std.Concurrent.Cancellation.requested()`. Nothing interrupts a running task, and `join` is never cancelled.

### Spawn

`spawn call` starts a task and gives the parent a `Std.Concurrent.Task<T>`, where `T` is the call's result type. A call of a `void` function gives `Task<Unit>`, with `Unit` and its single value `Unit.Value` from `Std.Core`. The operand must begin with a name and be a call of a function, a method, or a function value: `fetch(id)`, `client.fetch(id)`, `Jobs.twice(21)`, or `handler(request)`. A lambda is bound to a name first. The `spawn` must be inside a `scope` of the same function body; a `spawn` in a lambda written inside the scope is not.

The parent evaluates the callee, a method's receiver, and then the arguments from left to right, as it would for the call itself, including overload resolution, casts, and variadic packing. It then creates the task, appends it to the queue of runnable tasks, and continues. `spawn` does not switch tasks: the child first runs when the parent next waits, or when its turn of language operations ends ([Concurrency](Concurrency#102-the-reference-scheduler)). A `spawn` used as a statement produces no handle.

`task.join()` waits until the task has finished and returns its result; joining again returns the same value. `task.is_finished()` does not wait. A scope can exit without joining, and the result is then discarded. A task reports an expected failure as an ordinary returned value, such as a `Result`, and `join` hands it to the caller.

<!-- example: check -->
```neura
import Std.Io.Console as console;

const say = func(text: string) -> int {
    console.print_line(text);
    return text.byte_length;
};

const report = func -> int {
    scope {
        let left = spawn say("left task");
        let right = spawn say("right task");
        console.print_line("parent continues");
        return left.join() + right.join();
    }
};
```

At the default quantum, `report()` prints `parent continues`, then `left task` and `right task`, and returns 19: the parent reaches its first wait at `left.join()`, and only then do the two tasks run, in the order they were spawned.

### Select

`select { ... }` waits on several operations and performs exactly one. An arm is `[let name =] operation => { block }`, or `_ => { block }`, the default arm, which may appear once. The operation is a call of `receive`, `send` (with the value as its argument), `join`, or `wait` on a channel end, a task, or a timer from `Std.Concurrent`. A `const` binding is constant, the name `_` discards the result, and the binding receives what the same call would return on its own. A select needs at least one arm that waits and is allowed in any function body.

- The receiver and arguments of every arm are evaluated once, in source order, before anything is attempted. The value of an arm that does not commit is evaluated and dropped.
- Exactly one arm commits, and only its block runs. No other arm has any effect.
- **Rotating preference.** Each task counts the selects it has committed. A select with `n` listed arms scans from arm `count mod n` cyclically, and the first arm that is ready commits. A send arm is ready when the send would complete.
- When no arm is ready, the default arm runs if there is one. Otherwise the task waits on every arm, and the first operation that completes for it commits.
- When the task's scope is cancelled and nothing is ready and there is no default arm, a channel or timer arm commits `Cancelled`. A `join` arm is not cancelled.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;
import Std.Concurrent.Channel as channels;

const drain = func(inbox: channels.Receiver<int>, spare: channels.Receiver<int>) {
    for (let round: int = 0; round < 3; round++) {
        select {
            let first = inbox.receive() => {
                match (first) {
                    channels.Received.Value(number) => { console.print_line("inbox " + number.to_string()); },
                    _ => { console.print_line("inbox ended"); },
                }
            },
            let second = spare.receive() => {
                match (second) {
                    channels.Received.Value(number) => { console.print_line("spare " + number.to_string()); },
                    _ => { console.print_line("spare ended"); },
                }
            },
            _ => {
                console.print_line("nothing ready");
            },
        }
    }
};

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let (inbox_sender, inbox, inbox_closer) = channels.open<int>(1);
        let (spare_sender, spare, spare_closer) = channels.open<int>(1);
        inbox_sender.send(1);
        spare_sender.send(2);
        drain(inbox, spare);
        return program.ExitCode.Ok;
    };
);
```

```text
inbox 1
spare 2
nothing ready
```

With one value waiting on each channel, `drain` prints `inbox 1`, `spare 2`, and `nothing ready`: the preference moves to the second arm after the first select commits.

### Scope-bound values

A `Task<T>` or `Scope`, and an array, list, or tuple of them, is *scope-bound* and cannot be reachable after its scope exits. It can be held in a local declared inside the scope, including a local list, and passed as an argument to a call. It cannot be returned, stored in a field, global, or enum payload, captured by a lambda, passed to `spawn`, sent on a channel, used as a type argument, or assigned to a binding declared outside the scope. [Types](Types#scope-bound-and-transferable-types) lists the rules, the types that can cross between tasks, and the calls a task may make.

<!-- example: check -->
```neura
import Std.Concurrent.Cancellation as cancellation;

const count_until_stopped = func -> int {
    let laps = 0;
    while (!cancellation.requested()) {
        laps = laps + 1;
    }
    return laps;
};

const stop_early = func -> bool {
    scope (group) {
        let counter = spawn count_until_stopped();
        group.cancel();
        return counter.join() >= 0;
    }
};
```

`count_until_stopped` loops until `Cancellation.requested()` is true. The scope's handle `group` is a scope-bound value used inside the block, and `stop_early` returns once the task has seen the request and finished. Because the task has not yet run when `group.cancel()` is called, it starts with the request already visible and returns 0.

The compiler rejects, at the span of the offending expression, a `spawn` outside a `scope` of its function body, an operand that is not a call or does not begin with a name, a scope-bound value that leaves its scope, and a `scope` outside a function body. See [concurrency example](https://github.com/libneura/neura/blob/main/examples/concurrency/service.nra) for a complete program.

## Expressions

Arithmetic operands must have the same type. Remainder applies to integers. Boolean operators short-circuit and evaluate left to right. Parentheses group expressions. The operator levels from tightest to loosest are

1. member access, optional access `?.`, indexing, calls, the postfix `?`, and the primaries `nameof(...)` and `typeof(...)`
2. postfix `++` and `--`
3. prefix `++`, `--`, `!`, `-`, and `~`
4. `as`, `is`, and `!is`
5. `*`, `/`, `%`
6. `+`, `-`
7. `<<`, `>>`
8. `&`
9. `^`
10. `|`
11. `<`, `<=`, `>`, `>=`
12. `==`, `!=`, `===`, `!==`
13. `&&`
14. `||`
15. `??`, which associates to the right
16. `..` and `..=` with an optional step in [range expressions](Collections#ranges)
17. the [`if` expression](#conditional-values) `if (c) a else b`

Assignments are statements. `=` stores a value and `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `^=`, `|=`, `<<=`, and `>>=` apply the corresponding binary operator before storing its result. Each compound assignment evaluates the destination's receiver and index once, reads the old value, then evaluates the right operand and stores the result. An operation that traps leaves the final store unexecuted.

`place += text;` appends text to a `string` place. The statement `place ..= text;` is retired: on a string place it is [E0287](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0287.md), and `neura check --fix` writes `place += text;`, joining an unparenthesized chain on the right with `+`. An integer destination is `E0262`, because `..=` in an expression is an [inclusive range](Collections#ranges): write `let r = n ..= 5;` for the range.

<!-- example: check -->
```neura
const banner = func(name: string) -> string {
    let line = "Hello";
    line += ", " + name;
    line += "!";
    return line;
};
```

Prefix and postfix increment and decrement require a mutable numeric binding, field, or element. They evaluate the destination once and add or subtract a one of its type. `++x` and `--x` yield the updated value. `x++` and `x--` yield the previous value. The usual arithmetic rules apply, including checked integer overflow. [Numbers](Numbers) specifies integer and floating-point arithmetic. `+` and `+=` also join strings, as a [string join](#string-chains).

`!` is the Boolean negation, a prefix operator on a `bool` or a class or interface reference, so `!a && b` is `(!a) && b` and `!x == y` is `(!x) == y`; write `!(x == y)` for the other reading. `x !is T` is `!(x is T)`, with the type rules of `is`: `!is` is one operator, the token `!` directly followed by `is`, with no space between (`x ! is T` is [E0201](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0201.md)). The words `not` and `is not` that could be written for them are retired: `not x` is [E0277](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0277.md) and `x is not T` is [E0291](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0291.md), and `neura check --fix` writes `!x` and `x !is T`, which build the same program.

<!-- example: check -->
```neura
let Shape = class ( export let sides: int = 0; );
let Circle = class : Shape ( export let radius: int = 1; );

const plain = func(shape: Shape, ready: bool) -> bool => shape !is Circle && !ready;
```

`a == b` compares values, and on class and interface references calls `a.equals(b)`, by the normal method selection and dispatch rules, including class overrides. `a === b` compares the identity of two class or interface references, and is [E0597](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0597.md) on a value, which has none. `a != b` is `!(a == b)` and `a !== b` is `!(a === b)`; `!==` is one token. [Equality](Types#equality) gives each kind of operand.

A [record](Types#records) has no identity, so `===` and `!==` on a record or a `T?` of one are [E0597](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0597.md); `==` and `!=` compare its components, and `.equals()` does too, with floats compared by bit pattern.

<!-- example: check -->
```neura
let Point = class (export x: int, export y: int);

const moved = func(from: Point, to: Point) -> bool => from != to;
```

### Conditional values

An `if` expression, `if (condition) when_true else when_false`, evaluates its Boolean condition and then evaluates only the selected arm. Both arm types must be assignable to the expression's expected type when one is available. Otherwise the first arm supplies the type, with contextual typing from the second arm for a first-arm `nil` or a numeric literal paired with a nonliteral. It is the loosest form: an arm extends as far right as it can, so `if (c) a else b + 1` is `if (c) a else (b + 1)`, and `else if` nests to the right. Both arms are required (`E0204` without `else`).

An `if` expression stands wherever an expression does, except at the start of a statement, where `if` begins an `if` statement: `if (c) { f(); } else { g(); }` is a statement and `let x = if (c) 1 else 2;` is an expression. An arm is an expression: one that begins with `{` would be a block that yields a value, which waits for the lifetime milestone's `yield` ([E0289](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0289.md)), so a braced range used as an arm is written in parentheses, `if (c) ({0 .. n}) else ...`.

<!-- example: check -->
```neura
const larger = func(a: int32, b: int32) -> int32 => if (a > b) a else b;
const grade = func(x: int32) -> string => if (x > 9) "high" else if (x > 4) "mid" else "low";
```

The conditional operator `c ? a : b` is retired: it is [E0278](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0278.md), and `neura check --fix` writes `if (c) a else b`, which builds the same program. A conditional used as a whole statement, `c ? f() : g();`, becomes `if (c) { f(); } else { g(); }`.

### String chains

Strings are joined with `+` and appended with `+=`. The string chain `a .. b .. c` is retired ([design](https://github.com/libneura/neura/blob/main/docs/design/Expressions030.md#string-chains)): `..` and `..=` make ranges only. When the first operand of `..` is a `string`, lowering reports [E0287](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0287.md), and `neura check --fix` writes `+` for each `..`, putting an operand written with `??` in parentheses since `??` binds more loosely than `+`; a program builds the same image with either spelling. A chain with an operand that is not a `string` is `E1100` as well and gets no fix, since `+` converts nothing to text either; a chain written in braces or with a step is `E0263` and gets no fix. A chain whose first operand is an integer is a [range](Collections#ranges), so `1 .. "a"` is `E1100` alone.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

const greet = func(name: string, count: int) -> string =>
    "Hello, " + name + "! You have " + count.to_string() + " messages.";

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(greet("Ada", 3));
        console.print_line(("[" + "x") + "]");
        return program.ExitCode.Ok;
    };
);
```

```text
Hello, Ada! You have 3 messages.
[x]
```

`a + b` with `string` operands joins them. The right operand of `+` is typed against `string`, so it may be one whose type only the expected `string` decides, such as a generic call's result; no value of another type is converted to text (`E0403`). `place += text` on a `string` place appends to it.

A string join tree is any nesting of string `+`, with or without parentheses: `a + b + c`, `(a + b) + c` and `a + (b + c)` are each one join. A join evaluates all its operands once each, left to right, and then builds its result once, copying each operand's bytes once, however many operands it has; parentheses group but do not add an allocation. Adjacent string constants in a join fold at compile time, so `name + "x" + "y"` joins two operands, and a static constant whose join has only constant operands is the joined constant. No user code runs as part of the join itself: a getter, a call or a conversion runs as the evaluation of its own operand, in that order. A result longer than the text length limit, or one the heap budget cannot hold, traps after every operand ran and stores nothing.

### Byte literals

A byte literal is one character between single quotes after a `b`, `b'A'`, and names one byte ([design](https://github.com/libneura/neura/blob/main/docs/design/Expressions030.md#character-literals), implemented). Its type is `byte` wherever it stands: `let c = b'A';` is a `byte` of 65, `b'A' + 1` is a `byte` of 66, `b == b'A'` compares a `byte` `b` with 65, and `b'a' .. b'z'` is a `byte[]`. A `byte` does not widen to another integer type, so `let d: int32 = b'B';` is `E0403`; the integer is written `b'B' as int32`. The `b` begins the literal only where it begins a token and touches the quote: `ab'A'` is the name `ab` followed by a character literal, and so is `b 'A'`. A byte literal builds the same program as the decimal literal of its byte.

| Form | Value |
| --- | --- |
| A printable ASCII character other than `'` and `\`, such as `b'A'` or `b'"'` | its code, 0x20 to 0x7E |
| `b'\n'`, `b'\r'`, `b'\t'`, `b'\0'` | 10, 13, 9, 0 |
| `b'\\'`, `b'\''`, `b'\"'` | 92, 39, 34 |
| `b'\xHH'`, with exactly two hexadecimal digits | any byte, 0x00 to 0xFF |

A character outside ASCII, such as `b'é'`, is `E0260`: use a character literal, `'é'`, for one Unicode character, or a string literal for text. A `\u{...}` escape, an empty literal, more than one character, a line or file end before the closing quote, a raw tab or control byte, and any other escape are `E0261`. A typographic quote `‘` or `’` is `E0101`.

The literal without the `b`, `'A'`, is a character literal: a [`char`](Types#characters), one Unicode scalar value, which is no integer. `b'A' as uint32` and `'A' as uint32` are both 65, but a `byte` and a `char` do not compare with each other.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

const count = func(text: string, wanted: byte) -> int {
    let found = 0;
    for (let value: byte in text.to_bytes()) {
        if (value == wanted) {
            found = found + 1;
        }
    }
    return found;
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let letter = b'A';
        let code: int32 = b'\n' as int32;
        console.print_line((letter + 1).to_string() + " " + code.to_string() + " " +
                           count("banana", b'a').to_string() + " " + (b'a' .. b'z').length.to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
66 10 3 25
```

### Escapes

A backslash in a string, interpolated string or byte literal starts an escape ([proposal](https://github.com/libneura/neura/blob/main/docs/design/Expressions030.md#escapes), implemented, proposed). Every escape a byte literal accepts is also accepted in a string.

| Escape | String literal | Byte literal |
| --- | --- | --- |
| `\n`, `\r`, `\t` | newline, carriage return, tab | 10, 13, 9 |
| `\0` | U+0000 | 0 |
| `\\`, `\'`, `\"` | backslash, apostrophe, quote | 92, 39, 34 |
| `\xHH`, exactly two hexadecimal digits | the byte 0xHH | the byte 0xHH |
| `\u{H}`, one to six hexadecimal digits in either case | the code point, encoded as UTF-8 | none: `E0261` |

A string is UTF-8 text, so the bytes that a literal's `\x` escapes and characters write must together be valid UTF-8: `"\xC3\xA9"` is `"é"`, and a lone `"\xE9"` is `E0270`, whose fix is `\u{E9}`. A `\u` escape names a Unicode scalar value: a surrogate (`\u{D800}` to `\u{DFFF}`) or a value above `\u{10FFFF}` is `E0269`, and a `\u` without braces, with no digits or more than six, or without its `}` is `E0268`. Any other escape is `E0104` in a string and `E0261` in a byte literal. The formatter keeps every escape as written.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let same = "caf\u{E9}" == "café" && "\xC3\xA9" == "\u{e9}" && "\u{1F600}" == "😀";
        console.print_line(same.to_string() + " " + "it\'s".byte_length.to_string() + " " + "a\0b".byte_length.to_string());
        let latin: byte = b'\xE9';
        console.print_line(latin.to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
true 4 3
233
```

### Optional access and coalescing

`receiver?.member` and `receiver?.method(arguments)` take a receiver of an optional type `T?` ([Optional types](Types#optional-types)) and evaluate it once. When it is absent, the result is absent and neither the member nor the arguments are evaluated; otherwise the result is the member or the call's result, in one optional layer, or `Some(Unit.Value)` after a call that returns nothing. A member whose type is already optional, as written where the expression stands, is not wrapped again: `user?.nickname` with `nickname: string?` has type `string?`, which is how `pet?.owner?.name` has the type `string?`. Reading a member of an optional with `.` is [E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md). A receiver that is never absent is [E0494](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0494.md), and `?.` is not an assignment target and takes no `++` or `--` ([E0233](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0233.md)).

`left ?? right` takes a `left` of type `T?` and evaluates it once. When it is absent the result is `right`, which is evaluated only then; otherwise it is the present value. Exactly one layer is unwrapped: with `left: T??` holding `Some(nil)`, the result is the absent `T?`, and `right` is not evaluated. The expression has type `T`, and `right` is typed with it and must be assignable to it, with no numeric conversion ([E0495](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0495.md)).

In a function whose result is optional, postfix `operand?` on an optional returns `nil` from the innermost function or lambda when the operand is absent, and otherwise gives its value, as `?` propagates `Err` for a `Result` ([E0496](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0496.md)). The library's `Optional`, `Unit` and `Result` are found by path, so none of these operators needs an import.

<!-- example: check -->
```neura
let Owner = class ( export let name: string = ""; );
let Pet = class ( export let owner: Owner? = nil; );

const owner_name = func(pet: Pet?) -> string => pet?.owner?.name ?? "nobody";
const greeting = func(pet: Pet?) -> string? {
    let name = pet?.owner?.name?;
    return "hello, " + name;
};
```

### Interpolated strings

`$"..."` is an interpolated string, of type `string`. Its holes, `{expression}` or `{expression:specification}`, are formatted into the text with the rules of [console formatting](StandardLibrary#console-formatting).

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

const report = func(name: string, paid: float64, items: int) -> string {
    return $"{name}: {items:>4} items, {paid:.2f} paid, {{braces}}";
};

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let width = 8;
        console.print_line(report("order", 12.5, 3));
        console.print_line($"[{"right":>{width}}] {$"nested {width}"}");
        return program.ExitCode.Ok;
    };
);
```

```text
order:    3 items, 12.50 paid, {braces}
[   right] nested 8
```

| Rule | Detail |
| --- | --- |
| Outside holes the literal has the escapes of a string literal. | `{{` and `}}` are single braces, and a single `}` is `E0227`. An interpolated string without holes is a string literal. |
| A hole holds one expression, and an optional specification after the first `:` outside parentheses, brackets and braces. | The specification is the text after the colon of a format field: fill, alignment, sign, `#`, `0`, width, precision and presentation. A range with a step at the top of a hole is written in parentheses; a choice is the `if` expression, `{if (ok) 1 else 2}`, which has no `:`. A width or precision may be a nested hole, `{value:>{width}}`, which holds an expression of an integer type and no specification. |
| The whole literal is on one line. | A line end before its closing `"`, in text or in a hole, is `E0103`. A hole contains no comment, a `"` inside a hole begins an ordinary nested literal, and interpolated strings nest to a depth of eight (`E0227`). |
| Every hole is evaluated once, in written order, before any text is formatted. | Nested holes included. A saved object is a reference: its `to_string()` runs during formatting, after every hole is evaluated, and sees what earlier formatting did. A value with a built-in `to_string()` that is not a scalar, text or object is turned into text when it is evaluated, as `Console.format` does; a hole of type `void` is `E0416`, and one without a text form is the error of `Console.format`. |
| The specification is checked when the program is compiled. | Against the hole's type, with the rules and the messages of the library (`E0486`). A checked interpolated string fails to format only when a nested width or precision is negative or larger than the library allows, which traps as `Console.vformat` does. The `c` presentation, which the library checks against the value, is not used. |
| A format string computed at run time stays with `Console.format`. | An interpolated string is a literal: its text and its specifications are fixed. |

`$` begins an interpolated string only directly before `"`; anywhere else it is `E0101`.

An interpolated string whose holes have no specification is the text of its pieces joined: each hole is evaluated once, in written order, into a constant, and then each is turned into text in written order, a string as it is, a class or interface reference by its `to_string()`, chosen by the hole's static type, an optional one, `C?`, as `nil` when it is absent and by `C`'s `to_string()` when it is present, and any other value by its `to_string()`. With `item` of type `Item?`, `$"{name}: {count} of {item}"` is `name + ": " + count.to_string() + " of " + (if (item == nil) "nil" else item.to_string())` with the holes evaluated first, and writes the same text as the formatter. It therefore does what those calls do and nothing more: a [`.Pure`](Tags#pure) function or the worker of a [parallel map](Concurrency#12-multicore-parallelmap) may interpolate scalars, strings, tuples, records, enums and objects whose class overrides `to_string()` without effects. An object whose class does not override `to_string()` is written with its identity, which a `.Pure` function and a parallel worker cannot use (`E0917`, `E0601`); override `to_string()` or interpolate a value read from the object. In a generic function or class, a hole whose type is a type parameter is turned into text by the `to_string()` of each type argument, and the function is pure or fit for a worker separately for each set of type arguments it is used with, as for any call through a type parameter ([Pure](Tags#pure)): `describe<int>` of `.Pure const describe = func<T>(x: T) -> string => $"<{x}>";` is pure, while `describe<Loud>`, for a class whose `to_string()` prints, is `E0917` with a note naming the specialization.

An interpolated string with a specification or a nested hole is a call of `Std.Io.Console.vformat` with a constant pattern that numbers the holes and an array of the packed values. `vformat` formats an object argument with whatever `to_string()` its class has, so such an interpolation can reach any class's `to_string()`, and a `.Pure` function or a parallel worker cannot use it; turn the value into text before the interpolation, or write the hole without a specification.

<!-- example: check -->
```neura
const Size = class (
    export last width: int;
    export const init = func(width: int) {
        instance.width = width;
    };
    export override const to_string = func -> string => "size " + width.to_string();
);

.Pure
const describe = func(name: string, count: int, size: Size) -> string => $"{name}: {count} at {size}";
```

### nameof

`nameof(path)` is a string constant: the declared name of the declaration `path` resolves to, without qualification.

<!-- example: check -->
```neura
let Invoice = class (
    export let total: int64 = 0;
);

let field = nameof(Invoice.total);   // "total"
let kind = nameof(Invoice);          // "Invoice"
```

| Rule | Detail |
| --- | --- |
| `path` is a name or a dotted path, with type arguments where a generic type is applied. | It may name a local, a parameter, a function or overload group, a field, a method, a class, an interface, an enum, a variant, a module, a type parameter, or an import alias, which gives the alias. A member is found on the static type of what precedes it. |
| Nothing is evaluated. | No receiver, getter, initializer or allocation. A use in `nameof` is not a read for definite assignment or for the unused-binding warning. |
| The operand resolves to one accessible declaration. | An unknown name is `E0304`, an unknown or inaccessible member `E0305`, and a built-in type, a literal, a call, an index or any other expression `E0487`. |
| The string is program data. | It is in the image and stays when names and source maps are stripped. It changes when the declaration is renamed, so it is not a stable name for stored data. |
| `nameof` is an operator where an expression starts and `(` follows. | No declaration may be named `nameof` (`E0311`). |

### typeof

`typeof(operand)` describes a type as a `Std.Reflect.Core.TypeInfo` record ([design](https://github.com/libneura/neura/blob/main/docs/design/Expressions030.md#typeof), implemented, proposed): its `kind` (a `Std.Reflect.Type.TypeKind`), its `name` with type arguments, and its `qualified_name`, the name the program uses for class text. The operand is a value, evaluated once, or a type, which is not evaluated. No import is needed; import `Std.Reflect.Core.TypeInfo` to name the record's type.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

let Shape = class ( );
let Circle = class : Shape ( );

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let shape: Shape = new Circle();
        let none: Shape? = nil;
        let held: any = 7 as int64;
        console.print_line(typeof(shape).name + " " + typeof(none).name + " " + typeof(held).name);
        console.print_line(typeof(int32[]).name + " " + typeof([1, 2]).kind.to_string());
        console.print_line((typeof(shape) == typeof(new Circle())).to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
Circle Shape? int64
int32[] Array
true
```

| Rule | Detail |
| --- | --- |
| A class or interface reference, `class` and `any` are described dynamically. | `typeof(shape)` of a `Circle` held as `Shape` is `Circle`; an `any` describes the value it holds. An optional, absent or present, is described by its static type, such as `Shape?` of kind `Enum`; once a test narrows it, it is a class reference again and is described by its class. `typeof` never traps. |
| Every other value is described by its static type. | Scalars, `string`, tuples (`(int32, string)`), arrays (`int32[]`), lists (`List<int32>`), enums (`Optional<int32>`) and function values (`func(int32) -> int32`). In a generic function, `typeof(value)` and `typeof(T)` describe the type argument of each specialization. |
| A type operand is described statically. | A built-in type name, a class, interface, record, enum or type parameter, a dotted path to one, an applied generic (`Box<int32>`), an array or a tuple type. A name that is both a type and a value is the type. |
| `==` compares types. | `TypeInfo` is a record, so `typeof(a) == typeof(b)` compares its components, the kind and the names. `===` on a record is [E0597](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0597.md). |
| The description is program data. | The kind and names are constants of the image: they stay when names and source maps are stripped and are the same through `.nir`. |
| `typeof` is a reserved word. | `typeof` without `(`, `typeof()`, and an operand with no type (a `void` call, a module, a function name that is not called) are `E0267`. |

### Return forms

`return if (c) a else b;` returns the value of an [`if` expression](#conditional-values), and `return unless (guard) value;` returns the value unless the guard holds ([design](https://github.com/libneura/neura/blob/main/docs/design/Expressions030.md#return-forms), implemented, proposed).

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

const sign = func(x: int) -> string {
    return if (x > 0) "Positive"
    else if (x == 0) "Zero"
    else "Negative";
};

const label = func(name: string) -> string {
    return unless (name == "") name;
    return "anonymous";
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(sign(4) + " " + sign(0) + " " + sign(-1) + " " + label("") + " " + label("Ada"));
        return program.ExitCode.Ok;
    };
);
```

```text
Positive Zero Negative anonymous Ada
```

| Rule | Detail |
| --- | --- |
| `return if (c1) v1 else if (c2) v2 else v3;` | It returns the value of the `if` expression: the conditions are evaluated in order until one holds, and only the selected value is evaluated and returned. Each arm is checked against the function's result type, which is the expression's type, so arms of two classes that share an interface the function returns are accepted. An arm that leaves the function itself, such as one with postfix `?`, leaves from inside the arm. An `else` that begins a line may stand at the statement's indent. |
| `return unless (g) v;` | The `bool` guard is evaluated first; when it is true nothing happens, otherwise `v` is evaluated and returned. It is `if (!(g)) { return v; }`. The value is read after the guard's `)`, so `return unless (g) (v);` returns `(v)`, and it may be a `return`'s whole value such as an `if` or a `match` expression. In a `void` function the value is omitted: `return unless (done);`. |
| `unless` after `return` begins a guard. | It is a [reserved word](#reserved-words), so it names only a member, and `return unless g;` without the parentheses is an error. Directly before the `;`, as in `return unless;`, it is read as a name, so a binding called `unless` is reported where it is declared ([E0284](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0284.md)), and its fix renames this use with it. |
| A guarded return can fall through. | It does not end a function that returns a value (`E0405`); a `return if` with its final `else` always returns. |
| `return v unless g;` is retired. | It is [E0280](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0280.md), and `neura check --fix` writes `return unless (g) v;`, moving the value and the guard as they are written; with a comment between them it has no fix. |
| `return if (c) -> a; else -> b;` is retired. | It is [E0279](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0279.md), and `neura check --fix` removes each `->` and each `;` between the arms. An old form that no `if` expression holds as written (no final `else`, a block arm) is `E0279` without a fix. |

### Comparison chains

A comparison is written for each value and joined with `||` or `&&`: `x == 0 || x == 1 || x == 2` tests whether `x` equals any of those values, and `x != 0 && x != 1` whether it differs from both. When the subject has an effect or is costly, read it once into a binding first: `const code = next(); code == 0 || code == 1`.

The comparison chain of 0.3.0, `x == 0 or 1 or 2` and `x != 0 and 1`, which compared one subject with several values joined by `or` or `and`, is retired: it is [E0292](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0292.md), and `neura check --fix` writes each comparison, with the subject again where reading it twice cannot be told from reading it once and in a `const chain_subject` before the statement otherwise. The words `and` and `or` join no comparison; `or` stays the separator of [overloads](#function-overloads).

## Limits

[Compile-time evaluation](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md) defaults to 1,000,000 operations and 1,000,000 heap cells per evaluation. The frame limit is 1,024. A build also counts the copies of `comptime for` against the step limit. Use the [project settings](Apps-Projects#compile-time-inputs) or pass `--comptime-steps N` and `--comptime-cells N` to the compiler.

A program is accepted or rejected by its text alone: the limits below are constants of the language, the same on every platform. The compiler runs its work on a thread whose stack has the same explicit size everywhere, 2 GiB, and each limit is chosen so that the deepest walk the compiler makes over a program at that limit uses at most a quarter of it. Only the commands that parse or lower source start that thread ([Tooling](Tooling#the-compilers-thread)).

| Limit | Value | Past it |
| --- | --- | --- |
| Syntax nesting | 4,096 levels | [E0809](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0809.md) |
| Lowering nesting | 6,144 levels | [E0810](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0810.md) |
| NeuraIR written to a `.nir` file | 1,024 levels of nodes and types together | [E0811](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0811.md), see [the format](NirFormat) |
| Interpolated strings inside one another | 8 | [E0227](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0227.md) |
| Template elements inside one another | 255 | [E1015](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1015.md) |
| Generic specialization | 32 nested instances, 4,096 instances, 4,096 parts of one instance's type arguments | [E0808](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0808.md), see [Polymorphism](Polymorphism) |

**Syntax nesting.** The parser counts one level for each expression, statement, declaration, type, pattern, tag argument, law proposition, proof step and template element that is inside another, and one more for each operator of a chain that it reads from left to right: each binary operator of `a + b + c`, each call, member access, optional access, index and postfix `?` of `a.b(c)[d]?`, each `as` and `is`, and each `??`. A parenthesized expression counts as an expression, so the `1` of a file-level `let v = ((1));` is at level 5: its statement, its declaration, its initializer and one level for each parenthesis. For example, a file-level `let` holds at most 4,093 nested parentheses or a chain of 4,092 `+` operators, and the body of a program's `main` 4,090 nested calls, 1,363 nested lambdas called in place, or 2,045 chained `.to_string()` calls. The parser reports the first construct that would be level 4,097 and checks nothing after it. The holes of a template continue the count of the element that holds them. An [external template](HtmlFactories#external-templates) is counted as a file of its own: its outermost element is at level 1, where the same template written in the source file continues the count of the declaration that holds it.

**Lowering nesting.** Lowering counts one level for each expression, statement, type, pattern and law item it lowers inside another, one more for each `if`, and one for each declaration it lowers or resolves inside another. A declaration whose type or value is used before lowering has resolved it is resolved at its first use, inside the declaration that uses it, so a chain of such uses nests: in `let a = b; let b = c; ...`, or in enums declared before the enums they hold, each declaration of the chain is lowered inside the one before, and the levels of all of them count together. Declaring each declaration before its uses keeps the chain flat. A cycle of declarations, such as enums that hold one another, nests as deep as the cycle is long. The code that lowering produces may nest at most as deep, so the arms of one `match`, which lower one inside the next, count one level each. For example, a chain of aliases `let A0 = A1; let A1 = A2; ...` declared before their targets may be 3,071 long, and so may a chain or a cycle of enums whose payloads name the next enum; a `match` without a `_` arm may have 6,139 arms, as its last arm also tests its own variant. Some statements lower into more levels than they parse into, so lowering's limit is the one they reach first: the body of `main` holds 3,070 nested `if` blocks, 3,069 nested `for` loops or 2,047 nested `match` expressions, and a chain of 3,070 `?.` accesses or `??` operators.

**Guaranteed nesting.** The table gives the depth to which each construct can be relied on to nest, written in a file-level declaration or in the body of a function declared in a file-level module. Each number is the smallest boundary of its row, rounded down, so it holds on every platform and leaves room for the code around the construct; code that is itself nested deeply leaves fewer levels for what is inside it. Every construct in the table nests at least 1,000 deep. Constructs it does not name, such as array literals, index chains or `if` expressions, have no guaranteed depth beyond the syntax and lowering limits, and interpolated strings, template elements and generic instances keep the smaller limits of the first table.

| Construct | Guaranteed |
| --- | --- |
| Parentheses; the operators of one chain, such as `1 + 1 + ...`, `x == 0 || x == 1 || ...` or `a as int as int ...`; nested calls; `!`; nested `while` loops and blocks that `defer` a call; nested patterns; tuple types; nested modules; parentheses in an interpolation hole or a test | 4,000 levels |
| Nested `if` blocks, `for` loops and `for ... in` loops; chains of `?.` accesses and `??` operators | 3,000 levels |
| Chains of aliases, of enums whose payloads name the next enum, and cycles of such enums, each declared before the declaration it names | 3,000 declarations |
| Chained method calls, such as `s.to_string().to_string()`; nested `match` expressions | 2,000 levels |
| Nested lambdas, each called in place | 1,000 levels |
| The arms of one `match` | 6,000 |

Levels of different constructs add up, and so do the levels of declarations resolved inside one another: four enums, each declared before the enum it holds and holding it in a tuple type 2,000 deep, pass lowering's limit, although each tuple type alone is far within it.

**A walk that no limit counts.** When a chain of enums is declared in order, each holding the enum declared before it, nothing is resolved inside anything and lowering's limit does not count the chain. Using the value members of its last enum, such as `to_string`, makes the compiler check them one enum inside the next. Its stack holds such a chain up to about 6.7 million enums; a longer one would overflow the stack and crash the compiler.
