# Compile-time evaluation

*Status: proposal for 0.3.1-rc.2. Nothing on this page is implemented in 0.3.1-rc.1 except where it says "today".*

## Summary

The word `comptime` says that a value is computed by the compiler. It has four uses: a binding, a prefix on an expression or a statement, a prefix on `if`, `match` and `for`, and a modifier on a parameter. A compile-time value is fixed before the program runs: it can size an array, be the argument of a generic declaration, choose which branch of a function is compiled, or reject a build whose constants are wrong.

The proposal adds the reserved word `comptime`, fixed-size arrays `T[N]`, static projection `value.(field)`, the built-in type name `type`, and two library modules, `Std.Build` and `Std.Comptime`.

What may run at compile time is what [`.Pure`](Tags.md#pure) already allows, with the additions stated below. Everything `comptime` computes is gone before IR optimization: circuit conversion and the image see constants and ordinary specialized code.

[Module interfaces](ModuleInterfaces.md) uses `comptime` for required compile-time values and `type` for associated types. [Full-stack applications](FullStack.md) checks its `.Route` tables and `sql` queries when the program is compiled; those are checks of the compiler and need no `comptime` code.

## What exists today

- `comptime` and `type` are ordinary identifiers.
- `const` closes a binding but does not make it a compile-time value ([closed and open declarations](CoreLanguage.md#closed-and-open-declarations)). Its initializer may call any function. A file-level `const` with a literal initializer is set before any initializer runs. Every other `const` is computed by the program when it runs. `const Id = int64;` binds a type alias.
- The tag `.CompileTime` is reserved and rejected. Its "instead" text points to a `const` with a literal initializer ([Tags](Tags.md#optimization)).
- `.Pure` is checked. A pure function writes no state it did not allocate, reads no reassignable binding and no `const` of a mutable type, makes no host request, uses no scheduler operation and no object identity, calls no function value, and calls only functions pure for its arguments. It may allocate, loop and trap. Most standard library functions carry no `.Pure` tag. A generic function is checked per specialization. A function of a prebuilt `.nir` module counts as pure only when it carries the tag.
- Generic functions and types take type parameters only, and every instance is specialized when the program is built, within the [limits](CoreLanguage.md#limits) of the language.
- An array's length is a property of the value, not of its type ([Arrays and lists](Collections.md#construction-and-length)). A tuple is indexed only with an integer literal ([Tuples](Types.md#tuples)).
- [`Std.Reflect`](Stdlib.md#22-stdreflect) describes types at run time. The compiler emits descriptors as image constants, and the library parses and caches them when the program runs ([design](../design/Reflect030.md)). A `.Pure` function that calls `TypeDescriptor.of<T>()` is rejected today.
- The proof checker of [laws](Laws.md) already evaluates pure functions on closed terms (`decide`), within a proof fuel budget and over the domains of Laws Phase 1.

The running example of this page is a CRC-32 table. Today it is computed by the program when it starts:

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

<!-- example: fragment: proposed syntax, not implemented -->
```neura
comptime Crc32Table = crc32_table();
comptime Crc32OfAbc: uint32 = crc32([97, 98, 99]);
```

## Compile-time contexts and `const`

A compile-time context is an array length, an argument for a value parameter of a generic declaration or for a `comptime` parameter, the condition of `comptime if`, the subject of `comptime match`, the collection of `comptime for`, the operand of `comptime`, or the initializer of a `comptime` binding. Such a context accepts literals, `comptime` bindings, `comptime` parameters, value parameters of generic declarations, and expressions and calls over them.

`const` is unchanged: it may still be initialized at run time, and `const Id = int64;` stays the alias form. The rule that separates the two is one sentence: **a `const` is never a compile-time value.** A `const` in a compile-time context is a new diagnostic, whose fix writes `comptime` as the binding's introducer when its initializer is itself a compile-time expression.

<!-- example: fragment: proposed syntax, not implemented -->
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

`.Pure` is not enough by itself. These gaps between what it checks today and what the evaluator needs are rules of the evaluator:

| `.Pure` allows | At compile time |
| --- | --- |
| Reading a `const` of an immutable type, whatever its initializer: a `.Pure` function may read a `const` that the program computed at run time | A read of a file, module or static binding that is not `comptime` is a new diagnostic at the read, with the chain of calls that reached it |
| Loops and recursion with no bound | Evaluation is bounded by fuel (below) |
| Traps | A trap is a compile error (below) |
| Calling a [kernel](../runtime/Kernels.md) on lists it owns | The evaluator runs the kernel with the runtime's own implementation at the kernel's ABI version, charging its declared steps. Until it does, a kernel call is a new diagnostic |
| A generic function, checked per specialization only in a whole-program build | The evaluator runs the specialization it calls and checks it as `.Pure` first |
| Floating-point arithmetic, which the optimizer does not fold today ([Numbers](Numbers.md)) | The evaluator computes it as the IR reference evaluator does, which the backend tests compare with the circuits ([Backend](../Backend.md)) |
| `Std.Reflect`, which is not `.Pure` today | Compile-time reflection needs entry points of `Std.Reflect` that pass the check (Phase 3) |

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
| `FrozenList<T>`, and `table<K, V>` of [Module interfaces](ModuleInterfaces.md), whose elements cross | one value, built once by the program's initialization from constant elements, as a `const` global is today; every use shares it, since nothing can change it ([FrozenList](Collections.md#frozenlist)) |
| class instances, function values, `any`, `type` | does not cross: a new diagnostic at the use |

A read of a `comptime` binding is a constant expression, not a read of storage, so `.Pure` accepts it whatever its type.

### Fuel and traps

The evaluator charges each operation against a step budget and each heap cell against a cell budget. Both budgets are fixed numbers that do not depend on the host. A project may raise them, and the [limits](CoreLanguage.md#limits) will record their defaults. Exhausting either stops the build with a new diagnostic that shows the evaluation stack. Frame depth and specialization keep the limits of the language. A trap during evaluation, such as an overflow, an index out of range, a failed cast or `trap_with_message`, is a compile error. It carries the trap's message and the evaluation stack, and its primary span is the compile-time context that started the evaluation.

## Expressions and statements

`comptime expression` binds at unary precedence: `a + comptime f(3)` is `a + (comptime f(3))`. Its value must cross to run time. As a statement, `comptime expression;` may stand wherever a declaration may: in file, module, class and record bodies, and in function bodies. It is evaluated once, or once per specialization inside generic code and in a function with a `comptime` parameter. Its value is discarded.

A check is `comptime` before an ordinary call that traps. With a `.Pure` helper over [`Failure.trap`](Stdlib.md#51-failure-model), the same check runs at compile time or at run time:

<!-- example: fragment: proposed syntax, not implemented -->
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

<!-- example: fragment: proposed syntax, not implemented -->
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

<!-- example: fragment: proposed syntax, not implemented -->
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

<!-- example: fragment: proposed syntax, not implemented -->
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

<!-- example: fragment: proposed syntax, not implemented -->
```neura
comptime smallest_unsigned = func(largest: uint64) -> type {
    return if (largest <= 255) uint8 else if (largest <= 65'535) uint16 else if (largest <= 4'294'967'295) uint32 else uint64;
};

comptime PaletteIndex = smallest_unsigned(255);
```

## Reflection and static projection

Compile-time reflection is `Std.Reflect` evaluated at compile time, with its own names: `TypeDescriptor.of<T>()`, `fields`, `variants`, `FieldInfo.name`, `MemoryLayout`, `Attributes`. A descriptor obtained at compile time is a compile-time value, and it puts nothing into the image. Inside generic code it is evaluated per specialization, where `T` is concrete.

Static projection `value.(p)` is the one new operator. `p` is a compile-time `FieldInfo` of the static type of `value`, or a compile-time integer index into a tuple. The result has that field's or element's static type, so it may differ in each copy of a `comptime for`. It reads, and assigns where a field read could, exactly as `value.name` or `t[0]` would. A descriptor of another type, or an index out of range, is a new diagnostic.

<!-- example: fragment: proposed syntax, not implemented -->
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

<!-- example: fragment: proposed syntax, not implemented -->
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
| NeuraIR, written to `.nir` | Before specialization, as for generics today. An importer that specializes a function with a `comptime` parameter needs: its body with the parameter marked compile-time, value parameters and `T[N]` lengths that name them, dependent branches unselected, `comptime for` bodies not yet repeated and `.(p)` projections not yet resolved; the values of the exported `comptime` bindings it reads, marked as compile-time values; and the bodies of the `.Pure` functions it calls, which `.nir` already carries, and of the compile-time-only functions, marked as such. The marks need a NeuraIR revision. A `.nir` holds values computed with its own build's options and embedded files; code specialized by the importer reads the importer's target and options. | A versioned `.nir` |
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
