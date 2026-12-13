# Module interfaces

*Proposal for 0.3.1-rc.2. The development compiler implements [exported value and type requirements](Comptime.md#module-requirements) and [tables](#tables). See [feature status](Status.md#compile-time-evaluation) for the boundary.*

This page replaces the earlier `module.contract` study, which was never part of the repository.

## Summary

A module is already an interface: a bodyless function is a requirement, `module:Base` inherits, and a `const` module closes the line. This proposal keeps that one construct and makes it a complete contract:

- `let M = module (...)` is open; `const P = module:M (...)` is closed and is checked complete where it is declared.
- A plain declaration fulfils a requirement, as in a class that implements an interface; `override` replaces an implementation.
- A module may require values, compile-time values, types and tables as well as functions. One new type, `table<K, V>`, gives an immutable, total mapping over a finite key type.
- Modules take module parameters (`module<R: Rulebook>`) and become values of type `module<Base>`.
- The contract's behaviour is stated with the laws that 0.3.1 ships. A closed module that writes no proof gets `decide`, and the reserved correctness tags become obligations checked by the same law checker.
- An open module can be made injectable into a running program from a separately built archive; the evidence the loader checks is the law certificate.

The development compiler recognizes `table` in type and literal positions. Existing value names such as `let table` are still valid. It uses `comptime` and the type name `type` from [Comptime](Comptime.md); [FullStack](FullStack.md) uses `table` for its routes.

## What exists today

[Modules](Modules.md#interfaces-and-inheritance) and [Laws](Laws.md#module-inheritance) define the following, checked with the 0.3.1 compiler:

| Rule today | What happens |
| --- | --- |
| A derived module supplies a requirement with `override let` or `override const`. | A plain declaration of an inherited name is E0502. |
| A function of a `const` module is declared `const`. | `override let` there is E0582. |
| A `const` member with a body cannot be replaced. | `override` of it is E0913, in a `let` module as well. |
| A `const` module cannot be inherited from; nothing checks that it is complete. | A `const` module that leaves a requirement without a body passes `neura check`; `neura build` reports E0434 at a call of the missing member. |
| `sealed` applies to classes and interfaces. | `sealed let M = module (...)` is E0901. |
| A `const` member needs an initializer. | `export const Limit: int;` is E0404. |
| A module member can name a type, `export const Position = Board;` ([Type overlays](Types.md#type-overlays)). | The name is the same type as `Board`. |
| A module is not a value and takes no type parameters. | `let current = Logger;` is E0422; `module<T>` does not parse. |
| An inheritable module may declare an abstract law; a derived module supplies `proof let Name: ...;`. | A `const` module, or a `let` module that leaves no requirement open, without the proof is E1404 at its `module:Base`. A module that still leaves a requirement open may defer it. |
| An inherited law statement cannot be replaced. | `override let` of a law is E1405. |
| `decide` checks a law whose quantified variables are `bool` or fieldless enums. | A tuple, payload enum or class variable is E1409 for `decide`; a statement over machine numbers or strings is E1421 (Laws Phase 2). |
| The correctness tags `.Total`, `.NoTrap`, `.NoAlloc`, `.MaxSteps`, `.Requires`, `.Ensures`, `.Commutative`, `.Associative` and `.Idempotent` are [reserved](Tags.md#how-the-compiler-treats-a-tag). | Each is E0908. `.Opaque`, `.Tested` and `.Injectable` are not registered (E0900). |

The running example of this page passes `neura check` and `neura prove` today. `Cycle` is open, with two requirements and an abstract law; `Traffic` fulfils it and supplies the proof:

<!-- example: check -->
```neura
const Light = enum (Red, Yellow, Green);

let Cycle = module (
    .Pure
    export let next = func(light: Light) -> Light;

    .Pure
    export let previous = func(light: Light) -> Light;

    export let Inverse = law (
        for light: Light;
        claim: { previous(next(light)) == light : Light };
    );
);

const Traffic = module:Cycle (
    .Pure
    export override const next = func(light: Light) -> Light => match (light) {
        Light.Red => Light.Green,
        Light.Green => Light.Yellow,
        Light.Yellow => Light.Red,
    };

    .Pure
    export override const previous = func(light: Light) -> Light => match (light) {
        Light.Red => Light.Yellow,
        Light.Yellow => Light.Green,
        Light.Green => Light.Red,
    };

    proof let Inverse: decide;
);
```

`neura prove` reports `Traffic.Inverse` with a certificate and `Cycle.Inverse` as abstract. Without the `proof let` line, `neura check` fails with E1404, "missing proof for inherited law 'Cycle.Inverse'", at `module:Cycle`. If `previous` maps `Yellow` to `Red`, `decide` fails with E1401 and reports the argument `light = Green` and the remaining claim `{ Red == Green : Light }`.

## Open and closed modules

| Declaration | Inheritable | May leave requirements and laws open | Usable as a concrete module |
| --- | --- | --- | --- |
| `let M = module (...)` | yes | yes | when complete |
| `sealed let M = module (...)` | only where `M` is declared | yes | when complete |
| `const P = module:M (...)` | no | no | always |

- A module is *complete* when it leaves no requirement without a body or value, binds every associated type, and has a certificate for every law it inherits.
- A `const` module is complete at its declaration, or it is an error there, at `module:Base`, that lists every missing member and law. This replaces the E0434 report at a call.
- A `let` module may stay incomplete. A concrete use of it is an error in lowering, at the use: a qualified use `M.name` where `name`, or a member its body reaches through `M`, has no implementation in `M`; a module argument `<M>`; or a conversion to `module<Base>`. An inherited body that calls a requirement is not a use of the base: it dispatches to the module the call selects, as today.
- The proof obligation of a `let` module stays as today: it arises when the module leaves no requirement open.
- `sealed` has the scope it has for classes and interfaces ([Polymorphism](Polymorphism.md#subtypes-and-dynamic-dispatch)): a module may derive from a sealed module only inside the module that declares it, or in its file when it is declared at the top of a file. Every provider of a sealed module is then known where it is declared. `sealed` with `const` is the existing contradiction.

With the proposal, a closed provider that forgets a member fails where it is written, even if nothing calls it:

<!-- example: fragment: proposed syntax, not implemented -->
```neura
const Stuck = module:Cycle (
    .Pure
    export const next = func(light: Light) -> Light => light;
);   // error at module:Cycle: 'previous' is not supplied
```

## Fulfilment and override

Fulfilment follows the rule that classes and interfaces already have ([Interfaces](Polymorphism.md#interfaces)):

| Inherited member | Derived module writes | Meaning |
| --- | --- | --- |
| requirement (no body, no value) | a plain declaration, `export const next = ...;` or `export let next = ...;` | fulfils it; `let` keeps it replaceable in further derived modules |
| `let` member with a body or value | `export override let` or `export override const` | replaces it |
| `const` member | nothing | cannot be replaced (E0913 today) |
| law | `proof let Name: ...;` | supplies a certificate; the statement stays |

`override` on a member that only fulfils a requirement becomes an error, as it is for an interface member (E0591), and a plain declaration of a name that has an implementation stays an error (E0502). This changes today's module rule, which requires `override` for both. The reason is that one word now means one thing in classes and modules: `override` marks the replacement of an implementation, so a reader sees which defaults a provider changes. `neura check --fix` removes `override` from fulfilments, which includes every program's `main`.

Today a program's entry module fulfils `main` with `override`:

<!-- example: check -->
```neura
import Std.Program as program;

let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        return program.ExitCode.Ok;
    };
);
```

The proposed form drops the word:

<!-- example: fragment: proposed syntax, not implemented -->
```neura
import Std.Program as program;

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        return program.ExitCode.Ok;
    };
);
```

## Member roles

| Member in an open module | Form | A provider |
| --- | --- | --- |
| required function | `export let next = func(light: Light) -> Light;` | declares it with a body, with the same signature and tags |
| required value | `export const Limit: int;` | binds it, `export const Limit = 8;` |
| required compile-time value | `export comptime BlockSize: int32;` ([Comptime](Comptime.md)) | binds it with a compile-time value |
| associated type | `export const Position: type;` | binds it with the alias form, `export const Position = Board;` |
| replaceable default | `export let` with a body or value | inherits it or replaces it with `override` |
| final operation | `export const` with a body or value | inherits it |
| law | `export let Name = law (...);` | supplies `proof let`, or relies on `decide` |

A required value, compile-time value or associated type is a `const` or `comptime` binding with a type and no initializer, allowed only in a `let` module; elsewhere it stays E0404. `type` is the built-in type name of [Comptime](Comptime.md), so `const Position: type` needs no new form, and a local or function named `type` keeps its meaning.

An associated type lets one module name a family of types. Inside `Rulebook` and its providers, `Position` and `Move` are the provider's types; outside, they are `Classic.Position` and `Classic.Move`.

<!-- example: fragment: proposed syntax, not implemented; Board is an immutable class declared elsewhere -->
```neura
let Rulebook = module (
    export const Position: type;
    export const Move: type;

    .Pure
    export let initial = func() -> Position;

    .Pure
    export let moves = func(position: Position) -> Move[];

    .Pure
    export let apply = func(position: Position, move: Move) -> Position;
);

const Classic = module:Rulebook (
    export const Position = Board;

    .Opaque
    export const Move = uint32;

    .Pure
    export const initial = func() -> Position => Board.start();

    .Pure
    export const moves = func(position: Position) -> Move[] => position.legal_moves();

    .Pure
    export const apply = func(position: Position, move: Move) -> Position => position.play(move);
);
```

`.Opaque` is a new tag on an alias binding of a module. Inside the declaring module the name is the alias, with every operation of its type. Outside, it is a distinct nominal type: the only operations are to copy, pass, return and store a value, and values are made and read only by the module's functions. Two modules that both bind `.Opaque export const Move = uint32;` declare two types, so passing a `Classic.Move` where an `Altitude.Move` is expected is a type error. The representation is unchanged: NeuraIR and the image hold a `uint32`. A binding without the tag stays an overlay ([Type overlays](Types.md#type-overlays)), so two providers that bind the same type share it.

## Tables

`table<K, V>` is an immutable, total mapping from a finite key type to values. It is defined here once and used by [FullStack](FullStack.md).

| Rule | Detail |
| --- | --- |
| Type | `table<K, V>`. `K` is `bool` or a non-generic enum. `V` is any type. |
| Literal | `table ( key => value, ... )` or `table<K, V> ( key => value, ... )`, with an optional trailing comma. Without type arguments, `K` and `V` come from the expected type; without one, `K` is the type the keys name and `V` the type of the first value, to which every other value must be assignable. |
| Keys | `true` and `false` for `bool`; for an enum, the variant's qualified name with no payload, `Light.Red` or `Page.Part`, also for a variant with a payload. A key is a name, never an expression. An optional `_ => value`, only as the last arm, covers every key not listed. |
| Exhaustiveness | Checked where the literal is written. A key named twice is an error at both arms; a key not covered, with no `_` arm, is an error that lists the missing keys; a `_` arm after arms that cover every key is an error, as an unreachable `match` arm is. |
| Values | Evaluated once, in written order, when the literal is evaluated; the `_` value once, in its place. |
| Lookup | `t[key]` evaluates `t`, then `key` once, and yields the value of the arm for the key's variant; for a payload variant the payload is ignored. A lookup cannot trap. |
| Operations | Lookup only: no update, no iteration, no `==`. A table is a value with no identity. A tag on the binding may give the compiler further checks and code over the arms, as `.Route` does in [FullStack](FullStack.md). |
| Requirement | `export const Labels: table<Light, string>;`, bound by a provider with a literal. |

For an implementer, the check of a literal over enum `E` with variants `v1 ... vn` in declaration order is: reject a `_` arm that is not the last; resolve every other key to a variant of `E` or reject it; mark each variant seen, rejecting a second mark; if the last arm is `_`, reject it when every variant is marked; otherwise report every unmarked variant. A `bool` key is the same check over `false, true`. Lowering then builds the value as `n` entries in declaration order, filling unmarked entries with the `_` value, and a lookup reads the entry at the key's discriminant.

<!-- example: check -->
```neura
const Light = enum (Red, Yellow, Green);

let Lamp = module (
    export const Labels: table<Light, string>;

    export const label = func(light: Light) -> string => Labels[light];
);

const English = module:Lamp (
    export const Labels = table (
        Light.Red => "stop",
        Light.Yellow => "wait",
        Light.Green => "go",
    );
);
```

With a payload enum the arm names the variant alone. FullStack's routes table is one:

<!-- example: fragment: proposed syntax, not implemented -->
```neura
export const Page = enum (Home, Part { id: int64 });

export const Pages = table<Page, string> (
    Page.Home => "/",
    Page.Part => "/parts/{id}",
);

last path = Pages[Page.Part { id: 7 }];   // "/parts/{id}"
```

## Module parameters

A module or a function may take a module parameter, written like a type parameter whose bound is a module: `module<R: Rulebook>`, `func<R: Rulebook>`. Inside, `R.initial()` calls the argument's member, and `R.Position` is its associated type. The argument is a complete module that derives from the bound, written `Opening<Classic>`; each distinct argument gives one specialization, as for generics ([Type arguments and specialization](Polymorphism.md#type-arguments-and-specialization)), the same one in every file. A parameterized module holds no mutable state and no startup block in the first version, so specialization never copies state or startup work. Several parameters are allowed.

<!-- example: fragment: proposed syntax, not implemented -->
```neura
const Opening = module<R: Rulebook> (
    .Pure
    export const twice = func(move: R.Move) -> R.Position =>
        R.apply(R.apply(R.initial(), move), move);
);

const first_moves = func<R: Rulebook>() -> R.Move[] => R.moves(R.initial());

last classic_moves = first_moves<Classic>();
last after = Opening<Classic>.twice(classic_moves[0]);
```

## Module handles

`module<Base>` is the type of a non-null handle to a complete module that derives from `Base`, or to `Base` itself when it is complete. A module name converts to it where one is expected, and `module<Derived>` converts to `module<Base>`. A call through a handle dispatches to the module it holds. A member whose signature mentions an associated type is reached through a `const` or `last` binding of the handle; the binding fixes the family, so `rules.Position` is a type within the binding's scope, and two bindings give two families even when they hold the same module. A value of such a type cannot leave the binding's scope: returning it, storing it outside, or capturing it in a closure that escapes is an error.

<!-- example: fragment: proposed syntax, not implemented -->
```neura
const opening_count = func(selected: module<Rulebook>) -> int {
    last rules = selected;
    last start: rules.Position = rules.initial();
    return rules.moves(start).length;
};

last count = opening_count(Classic);
```

## Laws as the module's contract

The contract of a module states behaviour with `law`, `given` and `proof let` as [Laws](Laws.md) defines them. No second construct is added. What the draft of this page wrote as `export const name = proof (...) => claim;`, a `where (...)` clause and a `prove name { ... }` block are a law, a `given` hypothesis and a `proof let`. These rules hold:

| Rule | Status |
| --- | --- |
| An inherited law is an obligation that no derived module can drop or weaken. | today: the statement is inherited, and replacing it is E1405 |
| A module that must supply a proof of an inherited law and writes no `proof let` gets `proof let Name: decide;` written implicitly. | new |
| When `decide` finds a counterexample, the error names the module, the law, the argument values and the evaluation trace of both sides. | new; today the error gives the argument and the remaining claim |
| When `decide` does not apply, the error asks for a `proof let` and says why: a variable of a type `decide` cannot enumerate, or the fuel ran out. | new; replaces the E1404 message in that case |
| A requirement's correctness tags are obligations that every provider inherits, checked by the same law checker. | new; each tag waits for its Laws phase |
| `.Tested(cases: N)` on a law: `neura test` checks it with a fixed seed. | new |

In Laws Phase 1, `decide` enumerates `bool` and fieldless enums, so the default covers the running example: the proposed `Traffic` differs from today's in two places, no `override` (fulfilment) and no `proof let` (the default).

<!-- example: fragment: proposed syntax, not implemented -->
```neura
const Traffic = module:Cycle (
    .Pure
    export const next = func(light: Light) -> Light => match (light) {
        Light.Red => Light.Green,
        Light.Green => Light.Yellow,
        Light.Yellow => Light.Red,
    };

    .Pure
    export const previous = func(light: Light) -> Light => match (light) {
        Light.Red => Light.Yellow,
        Light.Yellow => Light.Green,
        Light.Green => Light.Red,
    };
);
```

A law over a payload enum, a tuple or an immutable class is in the Laws Phase 1 domain but outside `decide`, so its provider still writes a `proof let`. The default is a certificate like a written one: the `.nir` law record carries it, and an importer checks it again.

A tag on a requirement stands for a law about the provider's implementation. `.Commutative` on `export let combine = func(left: Light, right: Light) -> Light;` stands for a law with `for (left: Light, right: Light);` and the claim `{ combine(left, right) == combine(right, left) : Light }`, which every provider inherits. Each tag becomes checkable in the [Laws phase](../design/Laws031.md#7-phased-rollout-plan) that gives the checker what it needs:

| Tag | Laws phase |
| --- | --- |
| `.Commutative`, `.Associative`, `.Idempotent` | Laws Phase 4 enables the tags. The law each stands for can be written today over Laws Phase 1 domains. |
| `.NoTrap` | Laws Phase 4 enables the tag; it needs the trap claims of Laws Phase 2. |
| `.Total` | Laws Phase 4 enables the tag; it needs Laws Phase 2 traps and, for loops, Laws Phase 4 loop induction. |
| `.Requires`, `.Ensures` | No phase yet. The Laws design lists them among the reserved tags but assigns them to no phase; today they take a condition as a string, and a precondition in a law is a `given`. |
| `.NoAlloc` | No phase yet. The Laws design does not cover allocation. |
| `.MaxSteps` | Not a law. The registry defines it as a step budget for each call, which is enforced when the call runs: [FullStack](FullStack.md#tags) uses it for endpoints. A proved step bound has no phase. |

`.Tested(cases: N)` marks a law to be checked by `neura test` for each complete module that inherits it, over `N` values drawn with a fixed seed. It needs no `proof let`, it is reported as tested and never as certified, and it cannot stand where a certificate is required: it does not fulfil an untagged inherited law, and it does not count for injection. Its statement follows the rules of every law statement, so the example below needs Laws Phase 2.

<!-- example: fragment: proposed syntax, not implemented; a statement over uint32 needs Laws Phase 2 -->
```neura
let Scale = module (
    .Pure
    export let halve = func(value: uint32) -> uint32;

    .Tested(cases: 1000)
    export let Shrinks = law (
        for value: uint32;
        holds: halve(value) <= value;
    );
);
```

Two contract changes follow:

- Providers stop writing proofs for decidable goals. Today every module that must supply a proof writes `proof let`. With the default, a closed module over `bool` and fieldless enums writes none, and a failure reports a counterexample instead of a missing proof.
- The optimizer may later use certified facts. Today laws are erased before optimization, and [the Laws design](../design/Laws031.md#what-031-must-demonstrate) requires, as a Laws Phase 1 demonstration, that a program with and without its laws gives byte-identical optimized NeuraIR and images. Letting the optimizer use a law ends that property: with the facts, the image may differ. The optimizer may use only facts that carry a certificate, never a `.Tested` law and never an unchecked tag, and it keeps every rule of IR optimization about traps, effects and resources. This step comes after this page's Phase 3 and needs its own decision.

## Injection

An open module tagged `.Injectable(id: "lamp@1")` is a contract that a running program can accept from a separately built archive, a `.nmod` file, without a compiler. The archive holds the providers' images, the law certificates of their contracts, and a manifest. A contract's identity is a digest of its id, its exported signatures and tags, and its law statements; a host accepts an archive whose digest matches its own.

A contract opts in with the tag alone: `.Injectable(id: "lamp@1")` written above `let Lamp` of [Tables](#tables) changes nothing else in it.

There are two ways in, through a library module `Std.Modules`:

- Direct, as an ordinary `module<M>`: only for a contract that declares no capability, holds no state, whose operations are pure and bounded, and whose every law has a certificate. The loader checks the certificates before the first call.
- Isolated, for every other contract. The provider runs in a session of its own with the capabilities the host grants and step and memory limits; a trap or an exhausted limit ends the session and returns an error to the host. Capabilities are declared with the reserved `.RequiresCapability` tag, which becomes checked here.

| Change to a contract | Compatible |
| --- | --- |
| Add a replaceable default with a body | yes: older archives inherit it |
| Add a requirement, change a signature, add or strengthen a law, add a capability | no: a new id, `lamp@2` |
| Remove a law, weaken a statement | no: the statement is part of the digest |

The direct way needs laws about traps and step bounds: Laws Phases 2 to 4 for traps and termination, and a proved step bound, which has no phase yet. So it comes after the isolated way. A certificate is a proof about NeuraIR, and laws are erased before conversion, so for the loader to rely on one, the archive must carry the NeuraIR that the certificate refers to and a check that the image's blocks are the conversion of that NeuraIR, as the lifter's structural check does for a block today ([Decompiler](../Decompiler.md#lifting)). How that link is recorded is open. The names of new image tables are not fixed here.

## Grammar delta

```ebnf
module-decl   = { tag } [ "export" ] [ "sealed" ] ( "let" | "const" ) name
                "=" "module" [ "<" module-param { "," module-param } [ "," ] ">" ]
                [ ":" qualified-name ] "(" { module-member } ")" ";" ;
module-param  = name ":" qualified-name ;
requirement   = { tag } [ "export" ] ( "const" | "comptime" ) name ":" type ";" ;
module-member = requirement | (* every member form of today *) ;
type          = (* today's types *) | "module" "<" qualified-name ">"
              | "table" "<" type "," type ">" ;
table-expr    = "table" [ "<" type "," type ">" ] "(" table-arm { "," table-arm } [ "," ] ")" ;
table-arm     = ( qualified-name | "true" | "false" | "_" ) "=>" expression ;  (* "_" only last *)
```

`table` begins a type only before `<`, and a literal only before `(` or `<` in expression position; elsewhere it is a [reserved word](CoreLanguage.md#reserved-words) that names only a member, so `rows.table()` keeps its meaning and a local named `table` becomes an error. No other word is reserved: `type` is a built-in type name, and the law forms are those of [Laws](Laws.md). `.Opaque`, `.Tested` and `.Injectable` are new tags.

## Stage contracts

The proposal adds nothing to C import.

| Stage | What it does | What it hands on |
| --- | --- | --- |
| Lexer | No new token. `table`, tags and law words keep their spans. | Tokens as today. |
| Parser | Parses `sealed` on a module, module parameters, `module<B>` and `table<K, V>` types, table literals, and bodyless `const` and `comptime` members. No completeness, typing or law checks. | Syntax with spans. |
| NeuraIR | Resolves fulfilment and `override`, sealed scope, associated types and `.Opaque` identity, table typing and exhaustiveness, module arguments and handle scopes. Checks completeness of each `const` module and each concrete use. Runs `decide` for a missing proof, turns correctness tags into law obligations, and leaves `.Tested` laws to `neura test`. Computes the contract digest of an `.Injectable` module. | Typed NeuraIR in which every concrete use names a complete module, tables are constant values indexed by discriminant, and laws are erased as today. |
| `.nir` boundary | Keeps law records and certificates as revision 1.16 does, the default certificate included. A new revision records table types, module parameters, handle types, the `.Opaque` identity of an alias symbol and the `.Tested` status, so an importer checks a provider against an imported contract. | A versioned `.nir`; a program that uses none of this keeps its earlier version. |
| IR optimization | Unchanged through Phase 3. Later, by its own decision, may use facts that carry a certificate. | Optimized NeuraIR. |
| IRtoNeuronConversion | Lowers a table lookup to a read of a constant entry by discriminant, and a handle call to dispatch over the providers in the image, as for class dispatch. Sees no law. | Neuron graphs and tables. |
| Output (`.nvr`) | No new section through Phase 3; an image of a program that uses none of this is unchanged. Phase 4 adds the archive and optional image tables whose names are not fixed. | Standalone image, or an archive in Phase 4. |
| Runtime | Phase 4: reads the manifest and digests without running provider code, checks certificates for the direct way, and runs isolated sessions within their grants and limits. | A handle or a session. |
| Decompiler | Reads tables and handles from executable content as constant reads and dispatch; module names come only from optional names. For an archive, reports what the loader checked separately from what is only recorded, and a `.Tested` law as tested. | Recovered structure with its evidence. |

## Phases

| Phase | Scope | What must be demonstrated |
| --- | --- | --- |
| 1. Unified core | Open and closed modules, sealed modules, fulfilment and `override`, member roles, `.Opaque`, `table<K, V>` | A `const` module that misses a member is rejected at its declaration with every missing member listed; a concrete use of an incomplete `let` module is rejected in lowering; `--fix` migrates `override` on fulfilments, `Std` included; a derivation outside a sealed module's scope is rejected; two providers' `.Opaque` types stay distinct through a `.nir`; missing and duplicate table arms are rejected, and lookup by a payload variant ignores the payload; a program that uses none of this builds the same image. |
| 2. Parameters and handles | `module<R: B>`, `func<R: B>`, `module<B>` | One specialization per argument across files; state in a parameterized module rejected; widening; an escaping family value rejected; repeated runs with the same inputs give the same output. |
| 3. Laws | The `decide` default, the new diagnostics, `.Tested`, tag obligations as their Laws phases arrive | The running example checks with no `proof let`; a broken provider is rejected with the module, law, arguments and trace; a law `decide` cannot enumerate asks for `proof let`; a `.Tested` law is reported as tested and refused where a certificate is required. |
| 4. Injection | `.Injectable`, the archive, `Std.Modules` | A host and a provider built separately; a tampered image or certificate refused; an isolated session's trap and limits contained; record and replay pin the archive. The direct way only after the Laws phases it needs. |

## Decisions

| Decision | Alternative the owner may prefer |
| --- | --- |
| One construct: `let` modules are open, `const` modules closed and complete. | A separate `module.contract` form, which the earlier study proposed and this page drops. |
| A plain declaration fulfils a requirement; `override` only replaces. | Keep today's rule, `override` on both. |
| Contracts state behaviour with `law`, `given` and `proof let`. | A `proof` declaration form of its own, as the draft proposed. |
| A missing proof means `decide`. | Require `proof let Name: decide;` written out. |
| A hidden representation is the tag `.Opaque` on an alias. | The modifier word `opaque`, which would be a new reserved word. |
| `table` is a reserved word that may still name a member. | A library type with a constructor call, which cannot check exhaustiveness at the literal. |
| `.Tested` laws never count as certified. | None proposed. |
| Single inheritance stays: one base per module, composition through module parameters. | Several stateless bases. |
| Primitive companions keep `module implements` as today ([Stdlib](Stdlib.md#7-primitive-companion-modules)). | Express their contracts as modules. |

## Deferred

| From the draft | Reason |
| --- | --- |
| `proof (...) => claim`, `where (...)` and `prove name { ... }` | Laws exist: `law`, `given` and `proof let`; loop witnesses are Laws Phase 4 loop induction. |
| `export type Name;` and `export opaque type Name = T;` | The requirement `export const Name: type;`, the alias form and `.Opaque` do both. |
| Bounds on associated types | Needs a bound syntax for type members; deferred. |
| Dependent pairs of a handle and a family value | The first version keeps family values inside a binding's scope. |
| A separate symbolic checker, solver and certificate format; the evidence levels | The law certificate is the only evidence; no second checker. |
| `.Tested(exhaustive: true)` and contract test commands | `decide` covers exhaustive finite checks; `neura test` runs `.Tested`. |
| `ModuleSession<M>`, `ActivationLimits`, the `using` lifecycle and the saved-state schema | Library design of `Std.Modules`, Phase 4. |
| `module<Base>?` | Needs nothing new: an optional of a handle follows the rules of optionals once handles exist. |
| Image table names and a detached certificate file in the archive | Not fixed until the certificate-to-image link is designed. |
| Optimizer use of facts in the first phases | A contract change that needs its own decision. |
| `neura verify`, `neura inspect` of an archive, `neura test --contracts`, `--target nmod`, editor features | Tooling follows the phases; `.Tested` laws run under `neura test`. |
