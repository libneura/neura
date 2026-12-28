<!-- Generated from docs/lang/Tags.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Tags

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

A tag tells the compiler how to treat the declaration below it: that a function is deprecated, that a class is immutable, that a call's result must be used, or that the optimizer should inline a function. Tags are written with `.` on the lines before the declaration.

<!-- example: check -->
```neura
let Shapes = module (
    .Deprecated(as_of: "0.2.0", use_instead: area, reason: "it rounds the result")
    export let rough_area = func(width: int32) -> int32 {
        return width * width;
    };

    .[Inline(always: true), Since("0.2.0")]
    export let area = func(width: int32) -> int32 {
        return width * width;
    };

    .Internal
    export let cache_size: int32 = 64;
);
```

`neura tags` prints every tag with its arguments, the declarations it applies to, and its status; `neura tags <Name>` prints one. The registry holds 98 tags, with 31 implemented, 19 informational and 48 reserved. The [catalogue](#catalogue) below lists them all.

## Syntax

```text
tags  := ( sigil tag | sigil '[' tag (',' tag)* [','] ']' )+
sigil := '.'
tag   := Name [ '(' [ arg (',' arg)* [','] ] ')' ]
arg   := [ident ':'] literal
```

A literal is a string, an integer or floating-point number (with an optional `-`), `true` or `false`, a qualified name such as `area` or `Shapes.area`, or a bracketed list of those. Tag names are PascalCase. `.[A, B]` is a group of tags on one line; several tag lines and groups may stack, and their tags apply together. Tags belong to the declaration that follows them:

- a `let`, `const`, or `last` declaration, with or without `export` and `static`, including functions, overload groups (the tags apply to every alternative), classes, interfaces, modules, enums, and singletons, at the top of a file, inside a module, class, or interface body, or as a local binding inside a function body;
- an enum variant, written before the variant's name: `.Likely Ready,`;
- a parameter, written before its name: `func(.Unit("ms") timeout: int64)`.

A field's [accessor clauses](Types#accessors) are part of its declaration: tags go above the field and apply to it, and a clause takes no tags of its own. A bodyless function bound to a host service or a [kernel](Kernels) takes tags like any other function.

<!-- example: check -->
```neura
let Ticket = class (
    /// The code printed on the ticket.
    .Deprecated(as_of: "0.2.0", reason: "print the label")
    export let code = "T-1";
        | get: code;

    .Note("set once by the constructor")
    export last label: string;

    export let init = func(text: string) -> void {
        label = text;
    };
);
```

[download.nra](https://github.com/libneura/neura/blob/main/examples/tags/download.nra) shows tags with `last` fields and accessors, beside an anonymous record, in one program.

A field of an [anonymous record](Types#anonymous-records) takes documentation tags only, which are kept nowhere: every anonymous record with the same fields is one type, whose fields keep no tags.

### The tag sigil

A tag is written with `.`, as `.Pure`, and a group of tags as `.[Pure, Since("0.3.1")]`.

<!-- example: check -->
```neura
let Limits = module (
    .Internal
    export let cache_size: int32 = 64;

    .[Inline(always: true), Since("0.3.1")]
    export let pages = func(bytes: int32) -> int32 {
        return bytes / cache_size;
    };
);
```

A `.` starts a tag only where a declaration, an enum variant, or a parameter may begin. After an expression it is still member access, so a call chain continued on the next line with `.method()` is unchanged. A `.` in tag position that is not followed by a tag name or `[` is [E0271](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0271.md).

Tags could also be written with `#`, which meant the same. That sigil is retired: `#` before a tag or a group is [E0272](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0272.md), and `neura check --fix` replaces it with `.`, which changes nothing else in the program. `#` is not a token of the language anywhere else.

Tags cannot precede a statement such as a loop, a destructuring declaration, or the discard binding `_`; each is error `E0909`. A documentation comment may stand before the tags, among them, or between them and the declaration; the comment closest to the declaration documents it.

An argument is positional, in the order of the tag's signature, or named, `name: value`; a positional argument cannot follow a named one. An argument without a default must be given. A parameter written `...` in the signature takes any number of positional values, and also accepts a list, so `.Allow(deprecated, experimental)` and `.Allow([deprecated, experimental])` are the same. A name argument (`name` in a signature) accepts a qualified name or a string. A warning argument accepts a warning's name, with `_` for `-` (`unused_result`), or its code (`W0003`), as a name or a string.

## How the compiler treats a tag

Each tag has one of three statuses:

- **Implemented.** The compiler checks or does what the tag says, as described [below](#implemented-tags).
- **Informational.** The compiler validates the tag, records it, and shows it in `neura docs`, but the program behaves as if it were not there. `.Hot`, `.Cold`, `.Likely`, and `.Unlikely` are hints that no pass reads yet.
- **Reserved.** The tag names a promise, such as memoization, that the compiler does not keep or check yet. Its targets and arguments are validated, and then it is error `E0908`, which names what to write instead. A reserved tag is rejected rather than ignored so that no program, and no reader of one, relies on a guarantee that does not hold.

No tag that the optimizer or the runtime relies on is merely trusted: such a property is checked or derived by the compiler, and the tag is reserved until that check exists. There is deliberately no tag that disables bounds checks or overflow checks.

The compiler validates the tags of every declaration while it lowers the program to NeuraIR:

| Rule | Code |
| --- | --- |
| The tag is registered; a close name is suggested, and applied by `neura check --fix` when it is within two edits. | `E0900` |
| The tag applies to this kind of declaration. | `E0901` |
| Each argument exists and is in its place; each required argument is given; none is given twice. | `E0902`, `E0903`, `E0904` |
| Each argument has the type of its parameter. | `E0905` |
| A tag that does not repeat is given once. | `E0906` |
| No two tags contradict each other: `Inline` and `NoInline`, `const` and `sealed`, `Hot` and `Cold`, `Likely` and `Unlikely`, `Stable` and `Experimental`, `ThreadSafe` and `NotThreadSafe`, `Immutable` and `NotThreadSafe`, `synchronized` and `NotThreadSafe`, `Blocking` and `NonBlocking`, `Unroll` and `NoUnroll`, or an `Allow` and a `Deny` of the same warning. | `E0907` |
| The tag is not reserved. | `E0908` |
| An `Allow` or `Deny` names a warning that exists. | `E0915` |

Every accepted tag is stored on its symbol as a NeuraIR `tag` attribute ([NeuraIR format, revision 1.10](NirFormat#revision-110-symbol-attributes-and-deferred-initialization)), with the tag's registry id, its name, its arguments, and its source span. A program that imports a prebuilt `.nir` module therefore sees the tags of its declarations, and the use-site checks below apply to them as to source.

## Implemented tags

### Deprecated

`.Deprecated(as_of: string = "", use_instead: name = "", reason: string = "")` marks a declaration that should no longer be used. Every use of it warns with `W0001`, "'f' is deprecated since <as_of>: <reason>", with a label at the tag: a call, a read, a reference to a type in an annotation, a `new`, a base class, or a match arm, an import of a deprecated module, and an override of a deprecated method. A deprecated or experimental `init` warns at each use of the constructor listed under [Internal](#internal), named as "the constructor of 'C'". Uses inside the deprecated declaration itself, and inside other deprecated code, do not warn. A field is part of its class's representation, so the class's own methods, constructors, initializers, and accessor bodies use a deprecated or experimental field without a warning; a use from outside the class warns once, whether it reads or writes the storage or goes through the field's accessors. When `use_instead` names a declaration beside the deprecated one that the use would reach the same way, the warning suggests the replacement, and `neura check --fix` applies it; otherwise it says what to use in a help line.

<!-- example: warning: W0001 -->
```neura
let Shapes = module (
    .Deprecated(as_of: "0.2.0", use_instead: area)
    export let rough_area = func(width: int32) -> int32 {
        return width * width;
    };

    export let area = func(width: int32) -> int32 {
        return width * width;
    };
);

let total: int32 = Shapes.rough_area(3);
```

A use of a deprecated declaration of the standard library warns in a user program like any other. Warnings that arise in the standard library itself are hidden unless `--warn-library` is given ([Tooling](Tooling#diagnostics)).

### Experimental

`.Experimental(feature: string = "")` marks a declaration that may change or disappear without a deprecation period. Every use outside experimental code warns with `W0002`; `.Allow(experimental)` on the code that opts in, or `-Wno-experimental`, silences it.

### Internal

`.Internal` limits a declaration to its library. In the standard library that is the whole standard library, as for modules with an `Internal` path component ([Modules](Modules#standard-library-imports)). Elsewhere, the library is the directory of the declaring file with its subdirectories: in the project layout of [Project structure](ProjectStructure), the declaring module, its sibling modules, and their children. A use from a file outside that directory tree is error `E0911`, with a label at the tag. A constructor is used by `new`, by `super.init(...)`, and by a class without a constructor, whose implicit constructor does the same. Such a class uses only its direct base's constructor, once, at the base in its header, whether or not it is ever constructed: a library's class without a constructor is the library's use of its base's, so a program may construct it and derive from it. An `.Internal` `init` therefore makes a class constructible only inside its library: a program gets an instance from the library's functions. A `new` that writes no class uses the class that its place expects, and a copy `with(...)` the record of its source. An override uses the method it replaces, and an implementation the requirement it implements, so an interface with an internal requirement is implemented only inside its library. A program may hold a value of an internal class that the library gave it, in a binding or parameter whose type is inferred, hand it back, and reach its members through the value: each member is limited by its own `export` and its own tags, as a member of a class that is not exported is. An alias that the library itself exports is a name of its own: with `export let Open = Secret;` in the library, a program writes `Open` where it could not write `Secret`, and `new`, with or without the name, constructs the class. A binding outside the library names nothing more than the class's own name does. `.Internal` composes with `export`: an exported internal member is visible to the other modules of its library and hidden from the programs that use the library. Inside one file the tag has no effect, since a file is always inside its own library.

On a component of a [value record](Types#records), `.Internal` hides the component's name from programs outside the library: `account.secret` there is [E0911](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0911.md). The value is still part of the record. Its `to_string` text and its interpolation show it, `==` and `!=` compare it, `Std.Reflect` reads it, `JsonBridge` writes and reads it, and a codec that the library derives, `export let AccountJson = derive json.Codec<Account>;`, encodes and decodes it. A `derive` written outside the library names the component and is E0911 too. A record pattern outside the library matches the component only with `_` in its position, `vault.Account(id, _)`, or leaves it out of a braced pattern, `vault.Account { id }`; a binding, a literal or another pattern in its position, and its name in a braced pattern, even as `secret: _`, are E0911 ([Match](Types#match)).

<!-- example: fragment: two files; the second is checked against the first with the library's directory as an import root -->
```neura
// In lib/vault.nra:
let Vault = module (
    export const Account = record (id: int, .Internal secret: int);

    export const open = func(id: int, secret: int) -> Account => Account(id, secret);
);

// In app/main.nra, outside lib/:
import Lib.Vault as vault;

const a = vault.open(1, 42);
const b = vault.open(1, 43);
const text = a.to_string();  // Vault.Account(id: 1, secret: 42)
const same = a == b;         // false: the secrets differ
const hidden = a.secret;     // E0911
const shown = match (a) {
    vault.Account(id, _) => id,
};
const bound = match (a) {
    vault.Account(_, secret) => secret,  // E0911
};
```

`Std.Reflect` applies the standard library's `.Internal`: a tagged type is not in a program's reflection universe, and a tagged field, constructor or method is listed as not exported, so the dynamic layer cannot read, write, construct or call it ([Reflection universe](https://github.com/libneura/neura/blob/main/docs/design/Reflect030.md#the-descriptor-model)). It does not apply a project's `.Internal` limit. That limit depends on the directory where a use is written, and a reflective access has no such place.

### Hidden

`.Hidden` leaves a declaration, and everything declared inside it, out of `neura docs` and of the generated standard library API listings. It has no other effect.

### NoDiscard

`.NoDiscard(reason: string = "")` on a function or method says that its result must be used. On a class, interface, or enum, it says the same of every call that returns that type, and on a class also of `new`. An expression statement that calls such a function, or that is a `new` of such a class (`new Lease();`), discards the result and warns with `W0003`, suggesting `let _ = ...;`, which discards a value on purpose and does not warn. `.NoDiscard` on a function that returns `void` is error `E0916`.

<!-- example: warning: W0003 -->
```neura
.NoDiscard(reason: "the result says whether the write happened")
const write = func(text: string) -> bool {
    return text.byte_length > 0;
};

const save = func() -> void {
    write("data");
};
```

### Final and Sealed

A class declared `const` forbids every subclass (`E0912`); a method declared `const` forbids every override (`E0913`) ([closed and open declarations](CoreLanguage#closed-and-open-declarations)). The tag `.Final` that said this is retired ([E0234](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0234.md)): `neura check --fix` removes it and writes `const` as the declaration's introducer. The [modifier](CoreLanguage#modifiers) `sealed`, written before `let`, on a module, class or interface permits derivation and implementation only inside the module that declares it, or inside its file when it is declared at the top of a file (`E0914`), so that every subtype is known where the type is declared. A module or class cannot be both `const` and `sealed`. [Polymorphism](Polymorphism) describes inheritance and overriding.

### Pure

`.Pure` on a function or method says that a call of it can be observed only through its result or its trap: the same arguments, with the same state reachable from them, give the same result or the same trap, and nothing else changes. The compiler checks it. A pure function:

- writes no module, file, or static binding, and no field or element of an object it did not allocate during the call. It may build and fill objects, arrays, and lists of its own and return them; a constructor and a field initializer may write the object they build. An object it allocated stays its own wherever it is held, but what is stored into one of its objects is reachable from it: a list it received and stored in a field of a new object is still not its own;
- reads no reassignable binding, and no `const` binding whose type is mutable (an array, a list, or a class that is not `.Immutable`); a `const` of an [immutable type](Types#immutable-classes) is fine;
- makes no host request, uses no scheduler operation, and uses no object's identity (`hash_code` and `to_string` of the root class);
- calls no function value, and calls only functions that are pure for the arguments it passes. A function that writes only the objects of its parameters, and nothing else, is pure for a call that passes objects the caller allocated: a pure function may fill a `StringBuilder` or a list of its own through a helper. A [kernel](Kernels) writes the list it receives for a writable view or a state, such as the list `Sorting.sort_ascending` sorts or a `Sha256`'s running state, and only reads its other arguments, so a pure function may pass it only lists of its own for those;
- counts every function a call can run: for a method, the implementation in every class that can be the receiver, including an implementation of an interface requirement, which needs no `override`; for `==` through `equals`, `hash_code`, and `to_string` of a value, those members of every class inside it, as the elements of a list or the parts of a tuple.

A pure function may allocate, may trap (overflow, a bounds check, a failed cast), and may loop. It may read any object reachable from its arguments, a [monitor](Concurrency#81-monitors) included, which another task can change between two calls: in a program that uses tasks every call is a scheduling point, and the optimizer reuses, moves, or inlines no such call, so each call reads the state as it is then. A function that breaks a rule is error `E0917` at the tag, with a label at each call on the way to the first operation that breaks it, as a task-safety error labels its chain.

A generic function is checked with each set of type arguments it is used with, after specialization, because a call through a type parameter, such as `item.to_string()`, reaches the member of the type argument. `neura build`, and `neura check` of a program with an entry point, report a specialization that is not pure as `E0917` at the tag, with a note naming the specialization, such as `text<Box>`; the check of the generic declaration alone counts such a call as pure. The whole-program check also sees implementations in other modules, so a library function marked `.Pure` that calls an interface method can be rejected for an implementation in the program that uses it.

<!-- example: check -->
```neura
.Pure
const squares = func(count: int32) -> List<int64> {
    let result: List<int64> = new;
    for (let i = 0; i < count; i++) {
        result.append((i as int64) * (i as int64));
    }
    return result;
};
```

The optimizer uses the property the compiler infers, so an untagged pure function benefits as much as a tagged one; the tag turns "not pure" into an error ([IR optimization](IrOptimization#pure-calls)). A function of a prebuilt `.nir` module counts as pure only when it carries `.Pure`, which was checked when the module was compiled: the tag is part of the module's interface, and a later version of the module cannot make a caller's `.Pure` false without changing that interface.

### Module contracts

A provider inherits conditions and correctness obligations from its requirements and from replaced implementations. The [law checker](Laws#module-inheritance) checks `.Commutative`, `.Associative` and `.Idempotent` over a module operation. Use `proof let combine.Commutative: ...;` to prove an inherited tag when the domain cannot be enumerated.

The compiler checks `.NoAlloc`, `.NoTrap` and `.Total` conservatively from the operations the function can reach. An unknown effect fails the check. For a pure function known to be allocation-free, the law checker can also establish that an operation such as division by two is safe for every input. A global read during startup may still fail and a possible trap must be ruled out for each provider. `.Total` requires purity and a proof of termination without trapping. An unbounded loop or recursion without structural descent fails this check. `no_trap`, `.NoTrap`, `.Total` and law equalities are claims about the language semantics with unbounded frame depth and heap: a call can still stop at the machine's frame-depth, heap or whole-run step limit, but the per-call limit of a function under `.MaxSteps` is part of its meaning and counts as a possible trap. So `.NoTrap` and `.Total` fail on a function under `.MaxSteps`, or one that calls such a function, with a note that names it ([Resource limits](Laws#resource-limits)). `.NoAlloc` says nothing about frames: a call still uses them, up to the frame-depth limit.

`.Requires` and `.Ensures` accept a string containing a read-only Boolean expression over the parameters. A postcondition of a function that returns a value can also use `result`. A condition may use literals, comparisons, arithmetic, Boolean operations, casts and direct field or index reads. Calls, updates and references to surrounding bindings are unavailable. Each condition runs in declaration order, from the base down to the provider. A false condition traps with its text. A return expression runs once before its postconditions. These checks remain in the executable and supply no proof certificate.

<!-- example: check -->
```neura
let Limits = module (
    .Requires("value >= 0")
    .Ensures("result <= value")
    export let halve = func(value: int32) -> int32;
);

const Whole = module:Limits (
    export const halve = func(value: int32) -> int32 => value / 2;
);
```

See [module interfaces](Module-Interfaces) for `.Opaque` aliases and `.Injectable` contracts, and [laws](Laws) for `.Tested`.

### Immutable

`.Immutable` on a class says that no field of an instance changes after construction. The compiler checks that every instance field is declared `last` or `const` (`E0918`) and has an immutable type (`E0919`): `bool`, a number, `string`, a tuple or enum whose parts are immutable, or a class marked `.Immutable`. An `.Immutable` class extends only `.Immutable` classes, and every class that extends it is `.Immutable` (`E0920`). A field whose type is a type parameter counts as immutable here; a specialization whose type arguments are mutable, such as `Pair<List<int32>>` of an `.Immutable` class `Pair<T>`, is not immutable, so tasks cannot share it. Tasks may share the instances of an `.Immutable` class ([Concurrency](Concurrency#51-transferable-types)).

### Frozen

`.Frozen` belongs to the standard library: only `Std.Collections.Frozen` and `Std.Ui` may write it, and anywhere else it is `E0581`. On a class it says that every type argument given to the class is deeply immutable ([Collections](Collections#frozenlist)): a written argument that is not is `E0580`, and a type parameter written as such an argument carries the requirement to the arguments of its own declaration. On a `last` field of list type it marks frozen storage: the constructor assigns it once, from a list the constructor created and only filled, and the class's code reads it only by index and length; any other use is `E0581`. The `.Immutable` check accepts a frozen field whose element type is immutable. `FrozenList<T>` and `ui.State<T>` carry it.

### ThreadSafe and NotThreadSafe

`.ThreadSafe` on a function or method says that it is [task-safe](Concurrency#52-task-safe-calls). The compiler checks it with the same analysis as a `spawn`, and a function that is not task-safe is error `E0608` at the tag, with the call chain that a spawn of it would report. `.ThreadSafe` on a class says that tasks may share its instances and call every exported method: the class is `.Immutable` or a [monitor](Concurrency#81-monitors) (otherwise `E0609`, with a label at the member that breaks the rule), and each exported method is task-safe (`E0608`).

`.NotThreadSafe` declines that promise, with a meaning that depends on what it marks:

- On a function or method, the author declines to promise task safety: a spawned call or a parallel worker that can reach it is error `E0601` with a label at the tag, even when the analysis would allow it. *Can reach* is the task-safety analysis's union ([Concurrency](Concurrency#52-task-safe-calls)): the call a `spawn` starts or a parallel map's worker, and everything it can call transitively, through every implementation a virtual call can run and every function value of a called type that the program creates. The task that runs `main` is not checked, so it may call the function even in a program that spawns other tasks, and so may anything that only `main` reaches. A `.ThreadSafe` function or method that can reach it is `E0608`.
- On a class, its instances stay in the task that holds them: an instance of the class, or of a class that extends it, is never transferable, so it cannot be given to another task (`E0602`, with a label at the tag), sent on a channel, or shared as a monitor. A task may allocate an instance of its own and call its methods, which are task-safe or not by the usual rule. The class cannot also promise sharing: `.Immutable` or `synchronized` on the same declaration is `E0907`, and a `synchronized` method of the class, of a base, or of a subclass, or `.ThreadSafe` or `.Immutable` on a subclass, is `E0610`.

Both tags are persisted in `.nir` files, so they hold for the programs that import a module.

### Synchronized

The [modifier](CoreLanguage#modifiers) `synchronized`, written before `let`, on an instance method makes it run with exclusive access to its receiver: a task that calls it while another task is inside a synchronized method of the same instance waits, first come, first served. On a class it is shorthand for every exported method with a body. The accessors of a class with synchronized methods take the guard too. A synchronized method may call the synchronized methods of its own receiver: the guard is re-entrant for calls on the receiver, which differs from `Guarded.with`. A constructor, a destructor, a static function, an interface method or bodyless requirement, and a function bound to a host service or a kernel cannot be `synchronized` (`E0921`), and an override of a synchronized method must be `synchronized` too (`E0922`). [Concurrency](Concurrency#81-monitors) gives the rules: when tasks may share an instance, how the guard is released, and the cost.

<!-- example: check -->
```neura
synchronized let Tally = class (
    let count: int64 = 0;

    export let add = func(amount: int64) -> int64 {
        count = count + amount;
        return count;
    };

    export let add_twice = func(amount: int64) -> int64 {
        add(amount);
        return add(amount);
    };
);
```

### HostEffects

`.HostEffects(allocates: bool = true, traps: bool = true, scheduler: bool = true, retains: bool = true)` declares what a call of a host binding may do. The standard library writes it on a function that is bound to a host service and has no body, which has nothing for the compiler to summarize: the compiler records the four answers as the function's `host.effects` attribute ([NeuraIR format](NirFormat#revision-110-symbol-attributes-and-deferred-initialization)), and the [effect summary](IrOptimization#effect-summaries) of the binding, and of every function that calls it, reads them. A call of a host binding is always a host request, so there is no argument for that. An argument that is left out says the effect may happen, so no omission asserts a guarantee. A binding without the tag is unknown in every fact. The tag is a promise that nothing checks: the host implements the service. It has no writes argument in 0.3.1: a host binding, with or without the tag, writes everything its receiver and arguments reach. On a function that has a body, a function bound to a kernel, or any function that is not a host binding it is error `E0923`, because a function with a body is summarized from its body and a kernel from its signature.

### Inline and NoInline

`.Inline(always: bool = false)` and `.NoInline` give a function or method the inlining directive that the `inline-calls` optimization pass reads ([IR optimization](IrOptimization)). `.NoInline` sets the directive to never: the pass leaves every call of the function in place. `.Inline(always: true)` sets it to always, which lifts the pass's size budget. The pass still refuses a function that may trap, calls another function, is recursive, allocates, touches the heap or module state, or is part of a program that uses tasks, because inlining would change a trap's location, the frames, or the task schedule. When it refuses an `always` function, the optimizer warns once with `W0004` and the reason. `.Inline` without `always: true` records the request and leaves the decision to the pass's ordinary rules. The directive changes no output or trap: an optimized and an unoptimized build of the same program print the same thing, and only `--stats` step counts differ.

### Allow and Deny

`.Allow(warnings...)` silences the named warnings (`W0001` to `W0005`, among them the accessors' `setter-never-stores`, [W0005](https://github.com/libneura/neura/blob/main/docs/diagnostics/W0005.md)) inside the tagged declaration and everything declared inside it, and `.Deny(warnings...)` makes them errors there, with a label at the `.Deny`. The innermost tag that names a warning decides. Both apply to warnings that are reported inside the declaration, whatever declaration they are about. Command-line options do not override them: `-Wno-<name>` does not hide a denied warning, and `-Werror` makes the remaining warnings errors.

<!-- example: check -->
```neura
let Api = module (
    .Deprecated
    export let old = func() -> int32 {
        return 1;
    };
);

.Allow(deprecated)
let Compatibility = module (
    export let read = func() -> int32 {
        return Api.old();
    };
);
```

## Catalogue

Each table gives a tag's signature, the declarations it applies to, its status, and its meaning; a reserved tag also gives what to write instead. "Declarations" are modules, classes, interfaces, enums, variants, functions, methods, laws, fields, and file and module bindings, but not locals or parameters.

### API lifecycle

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Deprecated(as_of: string = "", use_instead: name = "", reason: string = "")` | declarations | implemented | Every use outside deprecated code warns (W0001), naming the replacement. |
| `.Experimental(feature: string = "")` | declarations | implemented | Every use outside experimental code warns (W0002). |
| `.Internal` | declarations except variants | implemented | Usable only inside the declaring library: its directory tree, or the whole standard library. |
| `.Hidden` | declarations | implemented | Left out of `neura docs` and the generated API listings; no other effect. |
| `.Since(version: string)` | declarations | informational | The release that introduced the declaration. |
| `.Stable` | declarations | informational | The declaration's interface will not change incompatibly. |
| `.Removed(version: string, reason: string = "")` | declarations | informational | The release in which the declaration will be or was removed. |
| `.PreviewFeature(name: string)` | declarations | informational | The preview feature the declaration belongs to. |

### Correctness

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.NoDiscard(reason: string = "")` | classes, interfaces, enums, functions, methods | implemented | Discarding the result of a call warns (W0003); on a type, any call that returns it. |
| `.Final` | classes, methods | implemented | Written as the introducer `const`; the tag itself is retired ([E0234](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0234.md)). A class that no class may extend, or a method that no method may override. |
| `.Sealed` | modules, classes, interfaces | implemented | Written as the [modifier](CoreLanguage#modifiers) `sealed`; the tag itself is retired ([E0294](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0294.md)). Extended or implemented only inside the module or file that declares it. |
| `.Immutable` | classes | implemented | Every instance field is `last` or `const` of an immutable type, and every base and subclass is `.Immutable` (E0918-E0920); tasks may share the instances. |
| `.Pure` | functions, methods | implemented | Checked: no observable effect, and the same result or trap for the same arguments and state; may allocate and trap (E0917). |
| `.Opaque` | module aliases | implemented | Gives an alias a distinct type outside its module. |
| `.Total` | functions | implemented | Checks that a pure function returns normally for every argument, given unbounded frame depth and heap; never holds under `.MaxSteps`. |
| `.NoTrap` | functions | implemented | Checks that a call cannot trap, given unbounded frame depth and heap; never holds under `.MaxSteps`. |
| `.Idempotent` | module functions | implemented | Checks `f(f(x)) == f(x)` or `f(x, x) == x`. |
| `.Commutative` | module functions | implemented | Checks `f(x, y) == f(y, x)`. |
| `.Associative` | module functions | implemented | Checks `f(f(x, y), z) == f(x, f(y, z))`. |
| `.Unsafe(reason: string = "")` | modules, classes, functions, methods | reserved | Callers must uphold a rule the compiler cannot check. Instead: Neura has no unchecked operations; state the rule in the doc comment. |
| `.Requires(condition: string)` | functions | implemented, repeatable | Checks a precondition on entry. |
| `.Ensures(condition: string)` | functions | implemented, repeatable | Checks a postcondition before each normal return. |
| `.Invariant(condition: string)` | classes | reserved, repeatable | A condition that holds between method calls. Instead: write a validate() method and call it in tests. |
| `.Frozen` | classes, fields | implemented | Standard library only: on a class, its type arguments are deeply immutable (E0580); on a `last` list field, storage assigned once from a list the constructor created and never exposed (E0581). |

### Optimization

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Inline(always: bool = false)` | functions, methods | implemented | Asks inline-calls to inline the function; always: true lifts the size budget (W0004 when refused). |
| `.NoInline` | functions, methods | implemented | Inline-calls never inlines the function. |
| `.Hot` | functions, methods | informational | A hint that the function runs often; no effect today. |
| `.Cold` | functions, methods | informational | A hint that the function runs rarely; no effect today. |
| `.Likely` | variants, functions, methods | informational | A hint that calls or this variant are common; no effect today. |
| `.Unlikely` | variants, functions, methods | informational | A hint that calls or this variant are rare; no effect today. |
| `.Unroll(count: integer?)` | functions, methods | reserved | Unroll the loops of the function. Instead: unroll the loop by hand where it matters. |
| `.NoUnroll` | functions, methods | reserved | Never unroll the loops of the function. Instead: no pass unrolls loops today; omit the tag. |
| `.Vectorize` | functions, methods | reserved | Evaluate the loops of the function several items at a time. Instead: use Parallel.map or the GPU graph device for data-parallel work. |
| `.Memoize(capacity: integer?)` | functions, methods | reserved | Cache results by argument. Instead: keep a Std.Collections.Map of results. |
| `.Specialize(types: name...?)` | classes, functions, methods | reserved, repeatable | Compile separate copies for the named type arguments. Instead: every generic is already specialized for each instantiation; omit the tag. |
| `.TailCall` | functions, methods | reserved | Require that the self-calls in tail position reuse the frame. Instead: rewrite the recursion as a loop. |
| `.Flatten` | functions, methods | reserved | Inline every call made by the function. Instead: mark the callees .Inline(always: true). |
| `.CompileTime` | functions, methods, fields, file and module bindings | reserved | Evaluate during compilation. Use [`comptime`](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md) to evaluate a binding or expression during compilation. |

### Concurrency

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.ThreadSafe` | classes, functions, methods | implemented | Checked: the function is task-safe (E0608), or tasks may share the class's instances and call its exported methods (E0609). |
| `.NotThreadSafe` | classes, functions, methods | implemented | No spawned task or parallel worker may call the function (E0601); no task may give the class's instances to another (E0602), and the class cannot be shared (E0610). |
| `.Synchronized` | classes, methods | implemented | Written as the [modifier](CoreLanguage#modifiers) `synchronized`; the tag itself is retired ([E0294](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0294.md)). The method, or every exported method of the class, runs under its instance's re-entrant guard (E0921, E0922). |
| `.Isolated` | functions, methods | reserved | Touches no state shared with other tasks. Instead: `neura check --task-safety` reports which functions can be a parallel worker. |
| `.Atomic` | fields, file and module bindings | reserved | Reads and writes are indivisible across tasks. Instead: use Std.Concurrent.AtomicInt64 or a Guarded. |
| `.Blocking` | functions, methods | reserved | May wait for another task. Instead: document it; the scheduler already suspends a task that waits. |
| `.NonBlocking` | functions, methods | reserved | Never waits for another task. Instead: document it; no analysis proves it yet. |
| `.Cancellable` | functions, methods | reserved | Returns early when its task is cancelled. Instead: poll the cancellation of the task scope explicitly. |
| `.GuardedBy(guard: name)` | fields, file and module bindings | reserved | Accessed only while the named guard is held. Instead: keep the value inside the Guarded itself. |

### Testing

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Tested(cases: integer)` | laws | implemented | Checks a fixed sample in `neura test`. Samples never count as proofs. |
| `.Test(name: string = "")` | functions, methods | reserved | A test case. Instead: declare tests with Std.Test as docs/lang/Testing.md describes. |
| `.Ignore(reason: string = "")` | functions, methods | reserved | A test that is skipped. Instead: leave the test out of the suite and say why in a comment. |
| `.Benchmark` | functions, methods | reserved | A benchmark. Instead: measure with `neura run --stats` or the tests/bench-wall harness. |
| `.Fixture` | classes, functions, methods | reserved | Shared test setup. Instead: call a setup function at the start of each test. |
| `.Timeout(milliseconds: integer)` | functions, methods | reserved | Fail the test after the given time. Instead: run the test with `neura test --max-steps`. |
| `.ExpectTrap(message: string = "")` | functions, methods | reserved | A test that passes when it traps. Instead: write a trap program with its expected diagnostic. |
| `.Property(cases: integer?)` | functions, methods | reserved | A property-based test over generated inputs. Instead: write a seeded loop over random inputs. |
| `.BeforeEach` | functions, methods | reserved | Runs before each test. Instead: call the function at the start of each test. |
| `.AfterEach` | functions, methods | reserved | Runs after each test. Instead: call the function at the end of each test. |
| `.Repeat(count: integer)` | functions, methods | reserved | Runs a test several times. Instead: loop inside the test. |

### Documentation

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Example(text: string)` | declarations | informational, repeatable | A short usage example. |
| `.SeeAlso(target: name)` | declarations | informational, repeatable | A related declaration or document. |
| `.Author(name: string)` | declarations | informational, repeatable | An author of the declaration. |
| `.Todo(text: string)` | declarations, locals, parameters | informational, repeatable | Work still to do. |
| `.Fixme(text: string)` | declarations, locals, parameters | informational, repeatable | A known defect to fix. |
| `.Note(text: string)` | declarations, locals, parameters | informational, repeatable | A remark for readers. |
| `.License(spdx: string)` | declarations | informational | The SPDX license expression of the declaration. |
| `.Owner(team: string)` | declarations | informational, repeatable | The team that maintains the declaration. |

### Interop and layout

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Export(symbol: string?)` | functions, methods | reserved | Make the function callable from C. Instead: Neura calls C through import c(...); C cannot call into an image yet. |
| `.Callback` | functions, methods | reserved | A function C code may call back. Instead: pass a Neura function value to Std.DynamicForeign, which supports upcalls. |
| `.NativeName(name: string)` | functions, methods, fields, file and module bindings | reserved | The C symbol name of a declaration. Instead: import c(...) names declarations as the header does. |
| `.Repr(layout: name)` | classes, enums | reserved | A fixed memory layout. Instead: object layout is the runtime's; marshal through Std.DynamicForeign. |
| `.Align(bytes: integer)` | classes, fields | reserved | A minimum alignment. Instead: object layout is the runtime's; marshal through Std.DynamicForeign. |
| `.Packed` | classes | reserved | No padding between fields. Instead: object layout is the runtime's; marshal through Std.DynamicForeign. |

### Diagnostics control

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Allow(warnings: warning...)` | declarations except variants | implemented, repeatable | Silences the named warnings inside the declaration. |
| `.Deny(warnings: warning...)` | declarations except variants | implemented, repeatable | Turns the named warnings into errors inside the declaration. |
| `.Expect(warnings: warning...)` | declarations except variants | reserved, repeatable | Silences the named warnings and reports when none occurs. Instead: use .Allow. |

### Security

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Injectable(id: string)` | open modules | implemented | Names a versioned contract for loading providers. |
| `.RequiresCapability(capability: name...)` | modules, functions, methods | implemented, repeatable | Declares capabilities an isolated provider needs from the host. |
| `.Sensitive` | classes, fields, file and module bindings, locals, parameters | implemented | Rejected in endpoint schemas ([E1041](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1041.md)). A secret: on a field or class, [`Std.Reflect.Codec`](Stdlib-Design#22-stdreflect) writes a placeholder instead of the value. On other declarations it is only recorded; `to_string`, traces, `--record` and `--task-dump` do not read the tag. |
| `.Untrusted` | functions, methods, fields, file and module bindings, parameters | reserved | Data from outside the program that must be validated before use. Instead: validate the value where it enters the program. |
| `.ConstantTime` | functions, methods | reserved | Runs in time independent of secret inputs. Instead: write the comparison without early exits; no analysis proves it yet. |

### Serialization

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Serializable` | classes, enums | reserved | Can be written and read by Std serializers. Instead: write to_json and from_json with Std.Encoding.Json explicitly. |
| `.SerialName(name: string)` | classes, variants, fields | informational | The name [`Std.Reflect.Codec`](Stdlib-Design#22-stdreflect) uses for a field or variant, and for a class in schemas. `derive json.Codec` does not read it. |
| `.Skip` | fields | informational | Left out when [`Std.Reflect.Codec`](Stdlib-Design#22-stdreflect) serializes. `derive json.Codec` does not read it. |
| `.SerialDefault(value: literal)` | fields | reserved | The value used when the input has no entry. Instead: supply the default in the explicit from_json. |

### Resource management

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Resource` | classes | reserved | Instances must be destroyed before they become unreachable. Instead: destroy the instance explicitly or bind it in a scope block. |
| `.NoAlloc` | functions | implemented | Checks that a call cannot allocate heap cells; it may still use frames. |
| `.MaxSteps(steps: integer)` | functions, methods | implemented | A positive step budget for each call; on an endpoint it also charges the tasks the call spawns. |
| `.HostEffects(allocates: bool = true, traps: bool = true, scheduler: bool = true, retains: bool = true)` | functions | implemented | What a call of this host binding may do; an omitted argument says it may (E0923). |

Each invocation of a function with `.MaxSteps` starts a fresh budget. Supply a positive integer, or the compiler reports `E0905`. A fulfilment or override keeps any limit on the inherited declaration and may impose a smaller one. Nested calls also spend the caller's budget. The first step beyond a limit traps with the [NVM step limit](NVM#per-call-step-limits). The whole-run limit still applies. This counts steps in the compiled program, so optimization can change how many steps a call needs. [Direct certified injection](Module-Interfaces#direct-certified-injection) additionally requires the static bound of each operation to fit its declared limit. A declaration alone does not establish a bound. The law checker establishes none either: a law, a trap claim, `.NoTrap` and `.Total` treat each call of a function under `.MaxSteps` as one that may trap ([Resource limits](Laws#resource-limits)). The budget counts the steps of the calling task's own frame stack: a task that a budgeted function spawns runs on its own stack and is not charged, so `.MaxSteps` is not a resource bound for concurrent code. While a call under `.MaxSteps` is open, the task runs without tier-2 function programs and tier-3 native code, which push and pop frames without the per-call accounting; tier-2 regions still run, also as native code. The rest of the program keeps every tier: a caller in native code leaves it for the call ([Per-call step limits](NVM#per-call-step-limits)).

On an [`.Endpoint`](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md#the-server-boundary) function the same budget is enforced around the application call by a budgeted task scope ([NVR 1.20](NVR#scheduler-operations-15)) instead: parameter decoding, validation and response encoding are not charged, the tasks that the call spawns inside the scope are, and the endpoint does not enter the per-call `STEP` section, so its calls keep every tier. Both mechanisms may be active at once, as when an endpoint calls a function under its own `.MaxSteps`: each traps at its own limit and neither resets the other, and the whole-run `--max-steps` limit applies to both. A trap names the limit it met: `N steps per call` for a function's budget, `N steps of a scope budget` for an endpoint's, and `N steps` for the whole run. The law checker, purity analysis and the compile-time evaluator treat a call of an endpoint under `.MaxSteps` as one that may trap, like any other.

<!-- example: check -->
```neura
.MaxSteps(steps: 100)
const twice = func(value: int) -> int => value * 2;
```

### Numerics

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Unit(name: string)` | functions, methods, fields, file and module bindings, locals, parameters | informational | The unit of measure of the value or result, such as "ms". |
| `.Range(min: number, max: number)` | functions, methods, fields, file and module bindings, locals, parameters | reserved | The value always lies within [min, max]. Instead: check the bounds where the value is produced and trap_with_message. |

### Applications

The [full-stack application contract](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md) describes the generated calls, wire types and browser partition.

| Tag | Applies to | Status | Meaning |
| --- | --- | --- | --- |
| `.Server(base: string, version: integer = 1)` | modules | implemented | A versioned group of HTTP endpoints under an absolute base path. |
| `.Endpoint(route: string)` | functions | implemented | The method and path determine how arguments bind. |
| `.Route` | file and module bindings | implemented | A total table between page variants and URL patterns. |
| `.Component` | functions | implemented | A view created at mount, used as a template element or root. |
| `.Scoped` | file and module bindings | implemented | Local stylesheet classes and keyframes. |
| `.Auth(policy: name)` | modules, functions | implemented | Requires an authenticated principal for the policy. |
| `.Public` | functions | implemented | Admits requests without a principal. |
| `.Cache(max_age: integer)` | functions | implemented | A query response may be reused for this many seconds. |
| `.Invalidates(targets: name...)` | functions | implemented | A successful action makes the named queries stale. |
| `.Validate(validator: name)` | functions | implemented | A pure validator can answer before the endpoint runs. |
| `.Bridge(name: string)` | modules | implemented | A group of desktop bridge operations. |

## Adding or enabling a tag

The registry is `src/neura-ir/tags.def`: one line per tag with its stable id, targets, argument schema, and status. A new tag appends a line with the next free id. A reserved tag is enabled by changing its status to `implemented` and adding the check or behavior it promises; the validation of its targets and arguments already runs. A tag that a later release retires stays registered as reserved, so that its id is never reused.
