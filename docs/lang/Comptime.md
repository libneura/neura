# Compile-time evaluation

*Development feature. See [feature status](Status.md#compile-time-evaluation) for coverage.*

## Summary

The word `comptime` says that a value is computed by the compiler. It has four uses: a binding, a prefix on an expression or a statement, a prefix on `if`, `match` and `for`, and a modifier on a parameter. A compile-time value is fixed before the program runs: it can size an array, be the argument of a generic declaration, choose which branch of a function is compiled, or reject a build whose constants are wrong.

The language includes the reserved word `comptime`, fixed-size arrays `T[N]`, static projection `value.(field)`, the built-in type name `type`, and two library modules, `Std.Build` and `Std.Comptime`.

What may run at compile time is what [`.Pure`](Tags.md#pure) already allows, with the additions stated below. Everything `comptime` computes is gone before IR optimization: circuit conversion and the image see constants and ordinary specialized code.

[Module interfaces](ModuleInterfaces.md) uses `comptime` for required compile-time values and `type` for associated types. [Full-stack applications](FullStack.md) checks its `.Route` tables and `sql` queries when the program is compiled; those are checks of the compiler and need no `comptime` code.

## Running example

The [CRC-32 program](../../examples/comptime/comptime.nra) computes its lookup table at compile time and shares it at run time. It checks the same three bytes in both stages. Build and run it from the source tree.

```sh
neura build examples/comptime/comptime.nra -o crc.nvr
neura run crc.nvr
```

Both checksums are `891568578`. To move construction back to startup, change the two `comptime` bindings to `const`. This is the shared code with the startup form of the table.

<!-- example: check -->
```neura
import Std.Collections.Frozen as frozen;

/// The CRC-32 lookup table of the reflected polynomial 3'988'292'384.
.Pure
const crc32_table = func() -> frozen.FrozenList<uint32> {
    let entries: List<uint32> = new;
    for (let i: uint32 = 0; i < 256; i++) {
        let c = i;
        for (let bit = 0; bit < 8; bit++) {
            c = if ((c & 1) != 0) 3'988'292'384 ^ (c >> 1) else c >> 1;
        }
        entries.append(c);
    }
    return frozen.copy_of_list<uint32>(entries);
};

const Crc32Table = crc32_table();

.Pure
const crc32 = func(data: uint8[]) -> uint32 {
    let crc: uint32 = 4'294'967'295;
    for (let b in data) {
        crc = Crc32Table.get(((crc ^ (b as uint32)) & 255) as int) ^ (crc >> 8);
    }
    return crc ^ 4'294'967'295;
};
```

## The word `comptime`

`comptime` joins the [reserved words](CoreLanguage.md#reserved-words) under their rule: it may still name a value member reached after `.`, and nothing else. It has these four uses and no others:

| Use | Form | Where |
| --- | --- | --- |
| Binding | `comptime Name[: T] = expression;` | file, module, class and record bodies, function bodies |
| Prefix | `comptime expression`, and the statement `comptime expression;` | anywhere an expression or a declaration may stand |
| Control flow | `comptime if`, `comptime match`, `comptime for` | where `if`, `match` and `for` may stand |
| Parameter | `comptime n: T` in `(...)` and in `<...>` | parameter lists of functions, generic parameter lists |

`comptime` directly before `if`, `match` or `for` is always the control-flow form. To evaluate a whole `if` expression at compile time, parenthesize it: `comptime (if (c) a else b)`.

## Bindings

`comptime Crc32Table = crc32_table();` evaluates its initializer when the program is compiled.

- A `comptime` binding is closed, like a `const`. Its initializer is a compile-time context (next section). An annotation is optional.
- It has no deferred form: `comptime X: int32;` without a value is an error. The one form without an initializer is a requirement of a `let` module, `export comptime BlockSize: int32;`, which a derived module fulfils ([Module interfaces](ModuleInterfaces.md)).
- In a class or record body it belongs to the type, as a `static const` does, and `static` is not written.
- The only modifier is `export`, and tags apply as on a `const`. Names follow the [coding style](../style/CodingStyle.md): `PascalCase` at file, module and type level, `snake_case` for a local.
- Bindings are evaluated once per build, each after the bindings it reads. A cycle between them is an error.
- A binding whose value is a function, `comptime crc32_table = func() -> ... { ... };`, declares a compile-time-only function (see [What runs at compile time](#what-runs-at-compile-time)).

<!-- example: fragment: uses declarations from the surrounding discussion -->
```neura
comptime Crc32Table = crc32_table();
comptime Crc32OfAbc: uint32 = crc32([97, 98, 99]);
```

## Module requirements

An open module can require an exported compile-time value, an associated type or a [table](Collections.md#finite-tables), as [Module interfaces](ModuleInterfaces.md#member-roles) defines. A closed provider supplies each requirement with a plain export, without `override`: a `comptime` requirement with a `comptime` binding, and a `const` requirement with a `const` binding; the other kind is E0502. A `comptime` fulfilment is an ordinary compile-time value, so its initializer follows every rule of this page. Default functions read the provider's bindings at run time and use its associated types in parameter and result types. An imported contract keeps these declarations in its `.nir`.

Only a provider has a value for a `comptime` requirement. The open module that declares it has none, so it cannot use the requirement in a compile-time context of its own, such as an array length: `func(data: Item[Width])` in the open module is E1500, `'Width' is a comptime requirement, whose value each provider supplies`. Code outside reads the provider's value at compile time, as `Bytes.Width` below.

<!-- example: check -->
```neura
let Contract = module (
    export comptime Width: int;
    export const Item: type;
    export const Labels: table<bool, string>;
    export let first = func(data: Item[]) -> Item => data[0];
    export let label = func(key: bool) -> string => Labels[key];
);

const Bytes = module:Contract (
    export comptime Width = 2;
    export const Item = uint8;
    export const Labels = table (true => "yes", false => "no");
);

const First = Bytes.first([42, 0]);
comptime Buffer: uint8[Bytes.Width] = [0, 0];
```

## Compile-time contexts and `const`

A compile-time context is an array length, an argument for a value parameter of a generic declaration or for a `comptime` parameter, the condition of `comptime if`, the subject of `comptime match`, the collection of `comptime for`, the operand of `comptime`, or the initializer of a `comptime` binding. Such a context accepts literals, `comptime` bindings, `comptime` parameters, value parameters of generic declarations, and expressions and calls over them.

`const` is unchanged: it may still be initialized at run time, and `const Id = int64;` stays the alias form. The rule that separates the two is one sentence: **a `const` is never a compile-time value.** A `const` in a compile-time context is a new diagnostic, whose fix writes `comptime` as the binding's introducer when its initializer is itself a compile-time expression.

<!-- example: fragment: uses declarations from the surrounding discussion -->
```neura
const Id = int64;                 // a type alias, as today
const Retries = 3;                // a run-time constant, as today
comptime TableSize: int32 = 256;  // a compile-time value
comptime Half = TableSize / 2;    // accepted
comptime Twice = Retries * 2;     // error: 'Retries' is a const; declare it comptime
```

## What runs at compile time

A compile-time context may call a function tagged `.Pure` and a compile-time-only function. It may also use the operators of the language. Nothing else is called, and no separate marker exists. The tag is the contract because it is part of a function's interface, including in `.nir`: an untagged function that happens to be pure is not callable at compile time, so a library can change it without breaking a caller. The standard library functions meant for compile-time use need the tag.

A compile-time-only function is a function bound with `comptime`. Its body is checked by the rules of `.Pure`, and it may also call `Std.Build` and `Std.Comptime`, which only compile-time code may call. It is called only from compile-time contexts. It may take and give compile-time-only values, such as `type`, and it is never emitted into the image.

An evaluation may call a function and construct a class that is declared later or in another module, and a construction runs the same field initializers and constructors, and a call the same override, as at run time. A class may use a compile-time value that its own construction gives. The declaration is cyclic ([E0309](../diagnostics/E0309.md)) only where the value needs itself: in a field initializer of a class that the evaluated code constructs, or in a method that the evaluation runs. An override that dynamic dispatch could choose but does not run may use the value, whatever the order of the declarations. A function that the evaluated code names in a call is prepared even where the call does not run, so it should not use the value: whether that is reported as a cycle depends on the order.

`.Pure` is not enough by itself. These gaps between what it checks today and what the evaluator needs are rules of the evaluator:

| `.Pure` allows | At compile time |
| --- | --- |
| Reading a `const` of an immutable type, whatever its initializer: a `.Pure` function may read a `const` that the program computed at run time | A read of a file, module or static binding that is not `comptime` is a new diagnostic at the read, with the chain of calls that reached it |
| Loops and recursion with no bound | Evaluation is bounded by fuel (below) |
| Traps | A trap is a compile error (below) |
| Calling a [kernel](../runtime/Kernels.md) on lists it owns | The evaluator runs the runtime implementation at the kernel ABI version and charges its declared steps |
| A generic function, checked per specialization only in a whole-program build | The evaluator runs the specialization it calls and checks it as `.Pure` first |
| Floating-point arithmetic, which the optimizer does not fold today ([Numbers](Numbers.md)) | The evaluator computes it as the IR reference evaluator does, which the backend tests compare with the circuits ([Backend](../Backend.md)) |
| `Std.Reflect`, which is not `.Pure` today | The compiler recognizes the standard library structural descriptor operations in pure code |
| A call of a function tagged [`.MaxSteps(steps: N)`](Tags.md#catalogue) | The call is E1501, directly or through any chain of calls, and also after dynamic dispatch: the limit counts machine steps of the built image, which the evaluator does not count, so a compile-time result could differ from the run-time trap. Evaluation stays bounded by fuel. Call the function at run time, or call an untagged `.Pure` function at compile time |

### Determinism

The evaluator runs typed NeuraIR with the language's semantics, left to right, on one thread, in a heap of its own. Two builds of the same sources, options and embedded files give the same values on every host.

| At compile time | Allowed |
| --- | --- |
| Operators and conversions with their checked failures; locals, loops, recursion; objects and lists the evaluation allocates; calls of `.Pure` and compile-time-only functions | yes |
| `Std.Build` (declared target and options) and `Std.Comptime` (embedding, diagnostics) | yes |
| Host requests (files, console, network, environment, clock, randomness), foreign calls (`Std.DynamicForeign`, `import c(...)`), tasks, channels, timers, function values, object identity | no |

### Values that cross to run time

A compile-time value used by run-time code becomes part of the program:

| Value | At run time |
| --- | --- |
| `bool`, numbers, `char`, `string` | a constant |
| tuples, enums and records whose parts cross | a constant of their words |
| arrays and `List<T>` whose elements cross | a new array or list at each evaluation of the use, as a literal is |
| `FrozenList<T>` whose elements cross | one value, built once by the program's initialization from constant elements, as a `const` global is today; every use shares it, since nothing can change it ([FrozenList](Collections.md#frozenlist)) |
| `table<K, V>` of [Module interfaces](ModuleInterfaces.md#tables) whose values cross | a constant of its words, as a tuple: a table is an inline aggregate ([Collections](Collections.md#finite-tables)), and a lookup at run time is the same balanced comparison of the key's ordinal as for a `const` table. Its rules are those of a table everywhere: a missing key is E0410, an unreachable arm E0491, an assignment through it E0402 |
| class instances, function values, `any`, `type` | does not cross: a new diagnostic at the use |

A read of a `comptime` binding is a constant expression, not a read of storage, so `.Pure` accepts it whatever its type.

### Fuel and traps

The evaluator charges each operation against a step budget and each heap cell against a cell budget. The [defaults](CoreLanguage.md#limits) are one million steps and one million heap cells per evaluation. A [project](../apps/Projects.md#compile-time-inputs) may set either limit. Exhausting either stops the build with a new diagnostic that shows the evaluation stack. Frame depth and specialization keep the limits of the language. A trap during evaluation, such as an overflow, an index out of range, a failed cast or `trap_with_message`, is a compile error. It carries the trap's message and the evaluation stack, and its primary span is the compile-time context that started the evaluation.

## Expressions and statements

`comptime expression` binds at unary precedence: `a + comptime f(3)` is `a + (comptime f(3))`. Its value must cross to run time. As a statement, `comptime expression;` may stand wherever a declaration may: in file, module, class and record bodies, and in function bodies. It is evaluated once, or once per specialization inside generic code and in a function with a `comptime` parameter. Its value is discarded.

A check is `comptime` before an ordinary call that traps. With a `.Pure` helper over [`Failure.trap`](Stdlib.md#51-failure-model), the same check runs at compile time or at run time:

<!-- example: fragment: uses declarations from the surrounding discussion -->
```neura
import Std.Core.Failure as failure;

.Pure
const require = func(holds: bool, message: string) {
    if (!holds) {
        failure.trap(message);
    }
};

comptime PageSize: int32 = 4096;
comptime HeaderBytes: int32 = 64;
comptime require(PageSize % HeaderBytes == 0, "the page size must be a multiple of the header size");
```

## `comptime if`, `comptime match` and `comptime for`

| Form | Rule |
| --- | --- |
| `comptime if (c) { ... } else { ... }` | `c` is a compile-time `bool`. Only the taken branch is compiled. An `else` may hold another `comptime if`. A plain `if` there is a run-time `if`. The expression form is `comptime if (c) a else b`. |
| `comptime match (v) { arms }` | `v` is a compile-time value. The arms and their coverage are those of `match`. Only the selected arm is compiled. |
| `comptime for (let x in c) { ... }` | `c` is a compile-time range, array or list. The body is compiled once per element, in order, with `x` a compile-time value in each copy. `break` and `continue` are new diagnostics. The number of copies counts against the fuel. |
| Untaken branches | Always parsed, with their names resolved. A branch is type-checked unless its condition depends on a type parameter or a `comptime` parameter. In that case it is checked in each specialization that takes it. An untaken branch is not compiled, so a call in it is not specialized. Return and definite-assignment analysis see the selected code. |

<!-- example: fragment: uses declarations from the surrounding discussion -->
```neura
const Checksum = enum (Crc32, Adler32);
comptime Algorithm = Checksum.Crc32;

const checksum = func(data: uint8[]) -> uint32 {
    comptime match (Algorithm) {
        Checksum.Crc32 => {
            return crc32(data);
        },
        Checksum.Adler32 => {
            return adler32(data);
        },
    }
};
```

## Compile-time parameters

A parameter written `comptime n: T` takes a compile-time argument. The function is specialized for each distinct value, as a generic function is for each type argument. The specializations count against the same limits. In a generic parameter list, `<T, comptime N: int32>` gives a function, class, record, interface or enum a value parameter. A type argument for it is a literal, a name, or a parenthesized expression: `Block<16>`, `Block<Size>`, `Block<(Size * 2)>`. Inference matches it as it matches a type: `uint8[Size]` against `uint8[4]` gives `Size = 4`. A function with a `comptime` parameter is not a function value.

<!-- example: fragment: uses declarations from the surrounding discussion -->
```neura
const power = func(base: int64, comptime exponent: int32) -> int64 {
    comptime require(exponent >= 0, "the exponent must not be negative");
    comptime if (exponent == 0) {
        return 1;
    } else comptime if (exponent % 2 == 0) {
        last half = power(base, exponent / 2);
        return half * half;
    } else {
        return base * power(base, exponent - 1);
    }
};
```

## Fixed-size arrays

`T[N]` is new. `N` is a compile-time `int32` that is not negative. A `T[N]` is an array of length `N`, with the representation, lifetime and region rules of `T[]` ([Arrays and lists](Collections.md)). A `T[N]` converts to `T[]` implicitly. A `T[]` becomes a `T[N]` only with `as`, which traps on another length as a failed cast does. A literal or range of `N` elements has the type `T[N]` where one is expected. An index that is a compile-time value is checked at compile time against `N`. `T[N][M]` reads left to right, as `T[][]` does.

<!-- example: fragment: uses declarations from the surrounding discussion -->
```neura
const byte_sum = func<comptime Size: int32>(block: uint8[Size]) -> uint32 {
    let sum: uint32 = 0;
    comptime for (let i in 0 .. Size) {
        sum = sum + (block[i] as uint32);
    }
    return sum;
};
```

## The type `type`

`type` becomes a [built-in type name](Types.md#built-in-type-names), as `int` is, and not a keyword. It is the type of types, and it is usable only at compile time. A `type` value never crosses to run time. Run-time code keeps `typeof(...)` and `Std.Reflect`. In Phase 1 it is only an annotation, where [Module interfaces](ModuleInterfaces.md) declares an associated type, `export const Position: type;`. In Phase 3 a compile-time-only function may return a type, a `comptime` binding may hold one and be used as a type, and `comptime match` may select on a type parameter. Type parameters stay `<T>`: a `comptime T: type` parameter is not a form.

<!-- example: fragment: uses declarations from the surrounding discussion -->
```neura
comptime smallest_unsigned = func(largest: uint64) -> type {
    return if (largest <= 255) uint8 else if (largest <= 65'535) uint16 else if (largest <= 4'294'967'295) uint32 else uint64;
};

comptime PaletteIndex = smallest_unsigned(255);
comptime TextureIndex: type = comptime match (PaletteIndex) {
    uint8 => uint16,
    _ => uint32,
};
```

## Reflection and static projection

Compile-time reflection is `Std.Reflect` evaluated at compile time, with its own names: `TypeDescriptor.of<T>()`, `fields`, `variants`, `FieldInfo.name`, `MemoryLayout`, `Attributes`. A descriptor obtained at compile time is a compile-time value, and it puts nothing into the image. Inside generic code it is evaluated per specialization, where `T` is concrete.

The compiler uses the same descriptor builder for field, variant, method, constructor, parameter, attribute and layout information. Descriptor ordinals are local to the current type universe. Carry a descriptor or member across a module boundary to preserve its association with the linked type. The evaluator's restrictions on object identity, host effects and function values still apply.

Compile-time code sees an [`.Opaque`](ModuleInterfaces.md#member-roles) associated type as code at run time does. Inside its module the type is its representation, so `types.of<Piece>()` describes it. Outside, the uses that would reveal the representation are E0403 before anything is evaluated: a descriptor, a type argument, text conversion and operators. A `comptime match` on the type outside its module matches it as a distinct type, so an arm for the representation does not apply.

Static projection `value.(p)` is the one new operator. `p` is a compile-time `FieldInfo` of the static type of `value`, or a compile-time integer index into a tuple. The result has that field's or element's static type, so it may differ in each copy of a `comptime for`. It reads, and assigns where a field read could, exactly as `value.name` or `t[0]` would. A descriptor of another type, or an index out of range, is a new diagnostic.

<!-- example: fragment: uses declarations from the surrounding discussion -->
```neura
import Std.Reflect.Type.TypeDescriptor as types;

const describe = func<T>(value: T) -> string {
    let text = "";
    comptime for (let field in types.of<T>().fields) {
        text += $"{field.name}={value.(field)} ";
    }
    return text;
};
```

## Libraries

`Std.Build` and `Std.Comptime` are modules of compile-time-only functions.

| Member | Meaning |
| --- | --- |
| `Std.Build.target()` | The target being built: its name and kind as the project's `neura.toml` declares them ([Projects and bundles](../apps/Projects.md)), or the single-file program. It never describes the build host: an image is the same on every host. |
| `Std.Build.option<T>(name)` | The value of an option that the manifest declares with a default and the target or the command line may set. `T` is `bool`, `int64` or `string`. An undeclared name or another type is a new diagnostic. |
| `Std.Comptime.embed_text(path)`, `embed_bytes(path)` | A file's text (checked UTF-8) as a `string`, or its bytes as a `FrozenList<uint8>`. The path is relative to the declaring file and stays inside its project or source root. The file is a build input. Each is evaluated in the build that compiles the declaring file, and only outside generic code and functions with `comptime` parameters, so a `.nir` carries the bytes, never a path. |
| `Std.Comptime.error(message)`, `warning(message)`, `note(message)` | A diagnostic at the compile-time context that reached the call, with the evaluation stack. `error` stops the build; the others continue. |

<!-- example: fragment: uses declarations from the surrounding discussion -->
```neura
import Std.Build as build;
import Std.Comptime as ct;

comptime Tracing = build.option<bool>("tracing");
comptime Schema = ct.embed_text("schema/parts.sql");
comptime require(Schema.byte_length > 0, "schema/parts.sql is empty");
```

## Grammar delta

```text
comptime-binding := ["export"] "comptime" name [":" type] "=" expression ";"
unary            += "comptime" unary
statement        += "comptime" expression ";"
                  | "comptime" if-statement | "comptime" match-statement | "comptime" for-statement
expression       += "comptime" "if" "(" expression ")" expression "else" expression
                  | "comptime" "match" "(" expression ")" "{" arms "}"
else-branch      += "else" "comptime" if-statement
parameter        += "comptime" name ":" type ["=" expression]
type-parameter   += "comptime" name ":" type
type-argument    += literal | "(" expression ")"
type             += type "[" expression "]"
postfix          += postfix "." "(" expression ")"
```

`comptime` before `if`, `match` or `for` takes the control-flow forms, not `unary`. In a type, `[` with an expression before `]` is a length, and `[]` is still the array of any length.

## Stage contracts

| Stage | Contract for `comptime` | Hands on |
| --- | --- | --- |
| C import | None. A generated module calls `Std.DynamicForeign`, so none of its functions is callable at compile time. | Ordinary Neura source |
| Lexer | None. `comptime` stays an identifier token, as `scope` and `defer` do; reserving it is a rule of the parser and of name resolution. | Tokens |
| Parser | Reads `comptime` in the positions of the grammar delta, `T[N]` in types, and `.(` after an expression, with spans for the word and each form. Evaluates nothing and resolves no name. | Syntax nodes for the four uses, the array length and the projection |
| NeuraIR | Resolves names. Checks compile-time contexts, the `const` rule and the call rule. Runs the evaluator: during lowering for code that depends on no type or `comptime` parameter, and during specialization for code that does. Specializes `comptime` parameters and value parameters with type parameters. Keeps the selected branches and repeats `comptime for` bodies. Replaces each compile-time value by its run-time form. Reports traps, fuel exhaustion and values that cannot cross. | NeuraIR with no `comptime` construct after specialization |
| NeuraIR, written to `.nir` | Before specialization, as for generics today. An importer that specializes a function with a `comptime` parameter needs: its body with the parameter marked compile-time, value parameters and `T[N]` lengths that name them, dependent branches unselected, `comptime for` bodies not yet repeated and `.(p)` projections not yet resolved; the values of the exported `comptime` bindings it reads, marked as compile-time values; and the bodies of the `.Pure` functions it calls, which `.nir` already carries, and of the compile-time-only functions, marked as such. The [NeuraIR 1.26 format](../NirFormat.md#revision-126-compile-time-evaluation) records those marks. A `.nir` holds values computed with its own build's options and embedded files; code specialized by the importer reads the importer's target and options. | A versioned `.nir` |
| IR optimization | None. It receives constants and specialized functions and folds them by its existing rules. | Unchanged |
| IRtoNeuronConversion | None. | Unchanged |
| Output | Nothing new reaches `.nvr`: no version, section, exit or trap reason. An image of a program that uses no `comptime` keeps its bytes. | An image a compatible runtime runs without source |
| Decompiler | Recovers constants, initialization from constants, and one function per specialization. It cannot tell a compile-time value from a literal. Only optional provenance (the source map, names) relates a specialization to its source. | Unchanged |

## Phases

| Phase | Scope | Must be demonstrated |
| --- | --- | --- |
| 1 | `comptime` bindings; `comptime expression` and the statement; `comptime if` and `comptime match` on values; calls of `.Pure` functions; fuel; traps as diagnostics; `type` as an annotation | The running example gives the same `crc32` results with `const` and with `comptime`. A trap and fuel exhaustion are reported with the evaluation stack. Every row of the gap table has a test. A program without `comptime` builds an identical image. |
| 2 | `comptime` parameters and value parameters; `T[N]`; `comptime for`; compile-time-only functions; `Std.Build`; `Std.Comptime` | Specializations agree with run-time evaluation over boundary values. A `.nir` round trip specializes as source does. Two builds with the same options and files are identical. |
| 3 | `type` values; `comptime match` on types; compile-time `Std.Reflect`; `value.(field)` | `describe<T>` over records, tuples and enums agrees with `Std.Reflect` at run time. The reflection entry points it uses pass `.Pure`. |

## Decisions

- **`const` and `comptime` stay distinct.** A `const` is never a compile-time value, so a `.Pure` function that reads a literal `const` runs at compile time only once that binding is `comptime`. Alternative: accept a `const` whose initializer is a compile-time expression in compile-time contexts.
- **`.Pure` decides what runs.** No second marker exists, and `.CompileTime` is retired when `comptime` lands. Its "instead" text names `comptime`. Alternative: a separate opt-in tag.
- **`comptime` is a reserved word, not a keyword**, so a value member may still be named `comptime`. Alternative: a full keyword.
- **Untaken branches are checked unless they depend on a parameter.** This needs no per-target check mode.
- **Class instances do not cross to run time.** An instance has identity, and when it would be built is open. Alternative: build an `.Immutable` instance once during initialization, as `FrozenList` is.
- **Arrays and lists cross as literals do**, rebuilt at each evaluation, because they are mutable and an array belongs to its region. A shared table is a `FrozenList`.
- **`value.(i)` indexes a tuple with a compile-time integer.** Alternative: widen today's `t[0]` to any compile-time index and keep `.(...)` for descriptors only.
- **Type parameters stay `<T>`.** Values join them as `comptime N: T`. Alternative: types as `comptime T: type` parameters.
- **`Std.Build` describes the declared target, never the host.**

## Deferred

| Construct of the draft | Reason |
| --- | --- |
| `comptime { ... }` blocks and their shorthand on a binding | A function covers them: `comptime Crc32Table = crc32_table();` |
| `comptime const name = func ...`, `export static comptime` | One introducer: `comptime name = func ...`; a type-level binding is already static |
| `comptime assert(...)`, `comptime error(...)`, `comptime warn(...)`, `comptime note(...)` | No grammar of their own: `comptime` before a call that traps, and the functions of `Std.Comptime` |
| `comptime while` | A loop inside a function called at compile time |
| Type synthesis (`Type.build_record`, `SoA`, `Partial`, `ReadOnly`, `Builder`) | Needs `type` values and a design for nominal identity |
| Declaration-level `comptime if` in class, record and module bodies | Changes layouts and interfaces per build; needs its own rules |
| `neura check --all-targets` | Untaken branches are already checked unless dependent |
| `reflect(T)` | The library's names are used |
| `Build.Target.Os`, `Build.Target.PointerBits`, profiles | An image does not depend on the host |
| Crossing of `.Immutable` class instances and `Map<K, V>` | Identity and build time are open |
| Layout assertions in NVR words | Reachable through `MemoryLayout` in Phase 3; no form of their own |
| Named value arguments such as `Quantity<Meters: 1>` | Positional value parameters first |
