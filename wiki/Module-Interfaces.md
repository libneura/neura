<!-- Generated from docs/lang/ModuleInterfaces.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Module interfaces

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

## Summary

An open module declares what its providers must supply. It can also give implementations they inherit. A closed module supplies every requirement, directly or by inheritance. Write a plain declaration to fulfil a requirement and `override` to replace an implementation.

- Use [associated types and required values](#member-roles) to describe a family of operations. A [table](#tables) gives a value for every variant of a finite key type.
- Use a [module parameter](#module-parameters) to specialize code for a provider or a [handle](#module-handles) to choose one at run time.
- State [laws](#laws-as-the-modules-contract) once in the base. A complete provider inherits the obligations. When no proof is written, the compiler tries `decide`.
- Use [isolated sessions](#isolated-sessions) for stateful providers or [direct certified injection](#direct-certified-injection) for a statically bounded, finite provider.

## A contract and its provider

`Cycle` requires two operations. Its law says that taking one step forward then one step back must restore the original light. The compiler can check every light, so `Traffic` needs no written proof.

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

`neura prove` reports `Cycle.Inverse` as abstract and `Traffic.Inverse` as proven. Change `previous(Yellow)` to return `Red` and the compiler reports E1401. For `light = Green`, `next` gives `Yellow` and `previous` gives `Red`.

## Open and closed modules

| Declaration | Inheritable | May leave requirements and laws open | Usable as a concrete module |
| --- | --- | --- | --- |
| `let M = module (...)` | yes | yes | when complete |
| `sealed let M = module (...)` | only where `M` is declared | yes | when complete |
| `const P = module:M (...)` | no | no | always |

- A module is *complete* when it leaves no requirement without a body or value, binds every associated type, and discharges every inherited proof obligation.
- A `const` module is complete at its declaration, or it is an error there, at `module:Base`, that lists every missing member and law. The diagnostic is E0434.
- A `let` module may stay incomplete. A concrete use of it is an error in lowering, at the use: a qualified use `M.name` where `name`, or a member its body reaches through `M`, has no implementation in `M`; a module argument `<M>`; or a conversion to `module<Base>`. An inherited body dispatches to the module the call selects.
- The proof obligation of a `let` module arises when the module leaves no requirement open.
- `sealed` has the scope it has for classes and interfaces ([Polymorphism](Polymorphism#subtypes-and-dynamic-dispatch)): a module may derive from a sealed module only inside the module that declares it, or in its file when it is declared at the top of a file. Every provider of a sealed module is then known where it is declared. `sealed` with `const` is the existing contradiction.

A closed provider that forgets a member fails where it is written, even if nothing calls it.

<!-- example: error: E0434 -->
```neura
const Light = enum (Red, Yellow, Green);
let Cycle = module (
    .Pure
    export let next = func(light: Light) -> Light;
    .Pure
    export let previous = func(light: Light) -> Light;
);
const Stuck = module:Cycle (
    .Pure
    export const next = func(light: Light) -> Light => light;
);   // error at module:Cycle: 'previous' is not supplied
```

## Fulfilment and override

Fulfilment follows the rule that classes and interfaces already have ([Interfaces](Polymorphism#interfaces)):

| Inherited member | Derived module writes | Meaning |
| --- | --- | --- |
| requirement (no body, no value) | a plain declaration, `export const next = ...;` or `export let next = ...;` | fulfils it; `let` keeps it replaceable in further derived modules |
| `let` member with a body or value | `export override let` or `export override const` | replaces it |
| `const` member | nothing | cannot be replaced (E0913) |
| law | optional `proof let Name: ...;` | the statement stays fixed and the default proof is `decide` |

Using `override` to fulfil a requirement is E0591. Omitting it when replacing a default is E0502. Run `neura check --fix file.nra` to remove unnecessary occurrences, including on a program's `main`.

A requirement must be exported: a provider sees only exports, so a bodyless `let helper = func(x: int) -> int;` that is not exported could never be fulfilled, and is E0434 at its declaration, with a fix that adds `export`. A fulfilment is exported and has the requirement's signature and interface tags; otherwise it is E0502, which names the requirement. The interface tags are those that change what a caller may do with a call: `.NoDiscard`, `.ThreadSafe` and `.NotThreadSafe` are on both or on neither. `.Pure` on the requirement requires it on the fulfilment (E0917). The other correctness tags, `.Total`, `.NoTrap`, `.NoAlloc` and the algebraic tags, pass from the requirement to its fulfilment, which is checked against them ([Laws](Laws)); lifecycle, documentation and optimization tags are not compared.

<!-- example: check -->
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
| required compile-time value | `export comptime BlockSize: int32;` ([Comptime](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md)) | binds it with a compile-time value |
| associated type | `export const Position: type;` | binds it with the alias form, `export const Position = uint32;` |
| replaceable default | `export let` with a body or value | inherits it or replaces it with `override` |
| final operation | `export const` with a body or value | inherits it |
| law | `export let Name = law (...);` | supplies `proof let`, or relies on `decide` |

Only an open module may declare an uninitialized `const` or `comptime` requirement. Elsewhere a `const` needs an initializer (E0404) and a `comptime` binding a value (E1500). The provider binds a `comptime` requirement with a `comptime` binding, evaluated as any other [compile-time value](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md#module-requirements), and a `const` requirement with a `const` binding; the other kind is E0502. The open module itself has no value for a `comptime` requirement, so it cannot use one where a compile-time value is needed, such as an array length (E1500). `type` is a reserved word, used as the type of a type requirement.

The provider below represents both a position and a move with an integer. Only the position is interchangeable with a plain integer outside the module.

<!-- example: check -->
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
    export const Position = uint32;

    .Opaque
    export const Move = uint32;

    .Pure
    export const initial = func() -> Position => 0;

    .Pure
    export const moves = func(position: Position) -> Move[] => [1];

    .Pure
    export const apply = func(position: Position, move: Move) -> Position => position + move;
);
```

Apply `.Opaque` to an alias binding in a module. Inside the declaring module the name is the alias, with every operation of its type. Outside, it is a distinct nominal type: the only operations are to copy, pass, return and store a value, and values are made and read only by the module's functions. Every operation that would read the representation is E0403 outside the module: `to_string`, `hash_code`, `equals`, interpolation, `==` and other operators, `as`, `typeof`, and boxing in an `any`, directly or through a tuple, list, optional, record or enum that holds the value. An opaque type is a type argument only of a built-in container (an array, a list, a tuple, an optional or a table) or of a generic declared inside its own module, since a generic such as `Map<K, V>` or `func<T>(x: T) => x.to_string()` could read it (E0403). For the same reason a value of an associated type is abstract where its provider is not known: generic code over a module parameter or a handle cannot convert, hash, compare or box it, and asks the contract for an operation instead. Two modules that both bind `.Opaque export const Move = uint32;` declare two types, so passing a `Classic.Move` where an `Altitude.Move` is expected is a type error. NeuraIR retains the public identity for import and uses `uint32` for execution. A binding without the tag stays an overlay ([Type overlays](Types#type-overlays)), so two providers that bind the same type share it.

## Tables

`table<K, V>` is an immutable, total mapping from a finite key type to values. It is defined here once and used by [FullStack](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md).

| Rule | Detail |
| --- | --- |
| Type | `table<K, V>`. `K` is `bool` or a non-generic enum. `V` is the value type. The entire inline value must fit in 64 words (E0449). |
| Literal | `table ( key => value, ... )` or `table<K, V> ( key => value, ... )`, with an optional trailing comma. Without type arguments, `K` and `V` come from the expected type; without one, `K` is the type the keys name and `V` the type of the first value, to which every other value must be assignable. |
| Keys | `true` and `false` for `bool`; for an enum, the variant's qualified name with no payload, `Light.Red` or `Page.Part`, also for a variant with a payload. A key is a name, never an expression. An optional `_ => value`, only as the last arm, covers every key not listed. |
| Exhaustiveness | Checked where the literal is written. A key named twice is an error at both arms; a key not covered, with no `_` arm, is an error that lists the missing keys; a `_` arm after arms that cover every key is an error, as an unreachable `match` arm is. |
| Values | Evaluated once, in written order, when the literal is evaluated; the `_` value once, in its place. |
| Lookup | `t[key]` evaluates `t`, then `key` once, and yields the value of the arm for the key's variant; for a payload variant the payload is ignored. A lookup cannot trap. |
| Operations | Lookup only: no update, no iteration, no `==`. A table is a value with no identity. The [FullStack](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md) proposal uses this form for routes. |
| Requirement | `export const Labels: table<Light, string>;`, bound by a provider with a literal. |

For an implementer, the check of a literal over enum `E` with variants `v1 ... vn` in declaration order is: reject a `_` arm that is not the last; resolve every other key to a variant of `E` or reject it; mark each variant seen, rejecting a second mark; if the last arm is `_`, reject it when every variant is marked; otherwise report every unmarked variant. A `bool` key is the same check over `false, true`. Lowering then builds the value as `n` entries in declaration order, filling unmarked entries with the `_` value, and a lookup reads the entry at the key's discriminant. The executable lookup reads the key's ordinal once and selects the entry with a balanced comparison tree on it, at most ⌈log₂ n⌉ comparisons deep. The entries are inline value words, so a table is limited to 64 value words in all (E0449), which bounds the number of keys and, for a wider value type, fewer keys ([Status](Status#outside-this-release)).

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

<!-- example: check -->
```neura
export const Page = enum (Home, Part { id: int64 });

export const Pages = table<Page, string> (
    Page.Home => "/",
    Page.Part => "/parts/{id}",
);

last path = Pages[Page.Part { id: 7 }];   // "/parts/{id}"
```

## Module parameters

A function or a module can take one or more module parameters. In `module<R: Rulebook>` and `func<R: Rulebook>`, the bound makes the exports of `Rulebook` available through `R`. Write the provider in angle brackets. It must be a complete module that meets the bound. A module parameter can also be forwarded to another declaration with a compatible bound.

The following function and module use the provider's own position and move types. A move returned by `first_moves<Classic>` has type `Classic.Move`, including its opaque identity.

<!-- example: fragment: uses Rulebook and Classic from Member roles, with a position that has a legal move -->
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

[Specialization](Polymorphism#type-arguments-and-specialization) makes one instance for each distinct list of arguments in the linked program. Two files that call `Opening<Classic>.twice` use the same implementation, including when they import prebuilt NeuraIR. A parameterized module holds no state and runs no startup work, so specialization never copies either. Each of its bindings is a function, a type or alias, a `comptime` value, or a `const` whose initializer is a constant expression of a deeply immutable type: it holds no class instance, list or array, and computes its value only with operators, literals, other constants and calls of pure functions. A `let` binding, a startup block, an allocation or a call that may not be pure, including a call of the module argument's own operations, is E0404 at the binding (E0218 for a startup block); the NeuraIR verifier refuses the same in a `.nir` file.

<!-- example: error: E0404 -->
```neura
let Rule = module ();
let Stateful = module<R: Rule> (
    let calls = 0;
);
```

## Module handles

A `module<Base>` holds a complete module that derives from `Base`, or `Base` itself when complete. A module name converts to a handle where the context expects one. A `module<Derived>` can widen to `module<Base>`. Handles are non-null. Use `module<Base>?` for an optional selection.

The following example chooses a provider at run time. The compiler emits dispatch over the linked providers. Evaluating a call reads the handle once before its arguments.

<!-- example: check -->
```neura
let Score = module (
    export let value = func(input: int) -> int;
);

let Bonus = module:Score (
    export let value = func(input: int) -> int => input + 1;
);

const Double = module:Bonus (
    export override const value = func(input: int) -> int => input * 2;
);

const choose = func(twice: bool) -> module<Bonus> => if (twice) Double else Bonus;
last rule: module<Score> = choose(true);
last result = rule.value(8);
```

When a signature uses an associated type, first bind the handle to a local `const` or `last`. That binding fixes the family for its scope. Two bindings give different families even when they hold the same provider. A value of `rules.Position` can be passed to `rules.moves`. Returning it from the enclosing function, storing it outside the scope, or letting a closure that captures it escape is an error.

<!-- example: fragment: uses Rulebook and Classic from Member roles -->
```neura
const opening_count = func(selected: module<Rulebook>) -> int {
    last rules = selected;
    last start: rules.Position = rules.initial();
    return rules.moves(start).length;
};

last count = opening_count(Classic);
```

<!-- example: error: E0403 -->
```neura
let Box = module (
    export const Item: type;
    export let make = func() -> Item;
    export let read = func(item: Item) -> int;
);

const mix = func(selected: module<Box>) -> int {
    last left = selected;
    last right = selected;
    return left.read(right.make());
};
```

## Laws as the module's contract

A provider cannot replace a law statement (E1405). It may supply an explicit `proof let Name: ...;`. Otherwise the checker tries `decide` over Booleans and fieldless enums. It reports a counterexample with the provider, law, inputs and evaluation trace. If it cannot enumerate the variables or exhausts its fuel, write an explicit proof. [Laws](Laws) describes the supported expressions, proof forms and diagnostics.

| Contract | How it is checked |
| --- | --- |
| `.Commutative`, `.Associative`, `.Idempotent` | Generate law obligations on the implementation. |
| `.Pure`, `.NoTrap`, `.Total`, `.NoAlloc` | Static checks reject implementations that cannot establish the requested property. See the [tag catalogue](Tags#catalogue) for limits. |
| `.Requires`, `.Ensures` | Check preconditions and postconditions at run time, including inherited conditions. |
| `.MaxSteps` | Enforce a per-call budget at run time. Direct injection also checks a static upper bound against the budget. A law, `.NoTrap` and `.Total` treat each call as one that may trap, also when a provider's override adds or lowers the limit ([Resource limits](Laws#resource-limits)). |
| `.Tested(cases: N)` | Run a reproducible sample of N cases with `neura test`. |

A tested law needs no proof. Its result cannot discharge a proof obligation or justify an optimization. The following example uses a machine integer domain for which enumerating every input would be impractical.

<!-- example: check -->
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

The compiler records each certificate in the prebuilt module. An importer rechecks it against the recorded bodies. Proof records disappear before optimization and conversion.

The law checker is the only check that `neura check`, `neura build` and the import of a `.nir` file rely on. `neura prove --verdict`, and `neura build --verdict`, add an optional second opinion: an independent checker that reads the statements and bodies again and covers only Boolean and fieldless enum quantifiers with closed checked integer arithmetic and calls to pure functions built from supported expressions; induction over a local recursive function or `while` loop that counts an unsigned counter down to zero; and class invariants made of linear integer and Boolean bounds over paths without calls or loops ([Independent proof checking](Laws#independent-proof-checking)). It reports anything else as [E1419](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1419.md), even a law the law checker proves.

## Injection

Tag an open contract with `.Injectable(id: "counter@1")`. The compiler exports `Counter.ContractDigest` as a string. It hashes the contract id, required signatures, types, tags and law statements, independently of source paths and proof choices. Change the id when changing requirements, signatures, laws or capabilities. Adding a replaceable default keeps the digest compatible if the default needs no new capability. The host supplies compatible new defaults to older providers automatically.

### Trusting an archive

Both `Std.Modules.open` and `Std.Modules.inject` require an operator pin. With no matching pin they return error 14 (`CapabilityDenied`) before decoding or running provider code. The runner computes SHA-256 over **every byte** supplied by the host program, including the trailing checksum. Neither the contract digest nor the checksum stored in the archive is a pin.

For a provider from another publisher, get the expected digest through an authenticated channel. Do not compute a pin from an unverified download or accept a public key supplied by the download. For example, a publisher can sign a finished archive with `openssl dgst -sha256 -sign publisher-private.pem -out counter.sig counter.nmod`. With a separately trusted publisher public key, verify the detached signature and launch the host:

```sh
pin=$(python3 scripts/verify-module.py --public-key publisher-public.pem --signature counter.sig counter.nmod) || exit 1
neura run --trust-module-sha256 "$pin" host.nvr -- counter.nmod
```

The [verification helper](https://github.com/libneura/neura/blob/main/scripts/verify-module.py) uses the OpenSSL command-line tool and prints a digest for the same bytes it verified. It does not verify laws or decide which version to deploy. The runner checks the pin, not a signature: an operator can also authorize a locally built, unsigned archive as below. A new build with different bytes requires a new pin. A pin authorizes those bytes for the entire invocation, not a filename, and grants no additional services.

### Isolated sessions

The [counter example](https://github.com/libneura/neura/blob/main/examples/modules/injection/host.nra) builds the [provider](https://github.com/libneura/neura/blob/main/examples/modules/injection/provider.nra) and the host separately from a shared [contract](https://github.com/libneura/neura/blob/main/examples/modules/injection/counter.nra). Run these commands from the repository root.

```sh
neura build examples/modules/injection/provider.nra -o counter.nmod
neura inspect counter.nmod
neura prove counter.nmod
neura build examples/modules/injection/host.nra -o host.nvr
pin=$(python3 -c 'import hashlib; print(hashlib.sha256(open("counter.nmod", "rb").read()).hexdigest())')
neura run --trust-module-sha256 "$pin" host.nvr -- counter.nmod
```

The first two calls add 4 and −1 to the same counter. The third inverts a Boolean. The output is `4`, `3`, then `false`.

[Std.Modules](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra) provides three operations for isolated sessions.

1. `open(bytes, Counter.ContractDigest, grants, max_steps, max_cells)` checks the operator pin, archive, contract digest, capabilities and image before starting a separate NVM. A successful result carries a `Session` whose constructor is internal to the library. Each session owns its state. Both limits must be positive.
2. `call(session, name, arguments)` invokes an exported contract operation. The session protocol supports copied strings, decimal integers and the Boolean strings `true` and `false`. A fieldless enum uses its zero-based integer discriminant. For the [lamp](#tables), calling `label` with `"1"` selects `Light.Yellow` and returns `"wait"`. A void result produces the empty string. The packager rejects other wire types. A trap or an exhausted budget ends the session and returns error 5 to its host.
3. `close(session)` releases the session. Later calls on that session return error 1. The session also exposes `call` and `close` as methods.

Declare capabilities on the contract or its operations with `.RequiresCapability("clock")` or the corresponding service name. A provider cannot add grants. The host must grant every declared capability and the enclosing runner must allow it. A denied grant returns error 14. The allowed groups are `clock`, `console`, `entropy`, `env`, `fs`, `http_client` and `net`. Sessions do not load native libraries or run concurrent images.

An archive has one closed provider. Its manifest, NeuraIR evidence and image share a SHA-256 checksum. The runtime checks integrity, image structure and imports without loading a compiler. These checks do not authenticate the publisher: anyone can replace the image and recompute the checksum. An isolated provider is untrusted code confined by its session's capabilities and limits: the archive digest is an integrity check, not authentication, its recorded certificates stay unverified until `neura prove` checks them, and the host must not rely on its laws. Use `neura prove file.nmod` in the SDK to replay certificates and check that conversion of the recorded NeuraIR reproduces the image; it refuses an archive whose image was replaced. `neura inspect` and `neura decompile` report the checksum as an integrity check and the recorded certificates and test-only laws as unverified. The evidence records source paths relative to the common directory of the provider's sources, as an image's source map does, so building the same sources in another directory gives the same archive and the archive names no directory of the machine that built it. Recording includes the archive bytes in the open request.

### Adding a default

A new host can add `export let bump = func() -> int32 => add(1);` to `Counter`. It can then call `bump` on the original `counter.nmod`. The new default calls the old provider's `add` on the same session, with the same state, grants and callback budgets. A callback in the archive always wins. A failed callback ends the session without retrying the host's implementation.

The host includes the defaults for the contracts it imports. A digest string alone cannot supply a body. Portable defaults support scalar expressions, local bindings, conditionals, `match` and calls to exported operations on the receiver. They can use Booleans, fieldless enums, strings, void results and checked arithmetic on the signed and unsigned integer widths from 8 through 64 bits. Each session has an additional expression budget equal to `max_steps`, with a nesting limit of 96. The provider must supply operations whose bodies use other features, such as loops or private helpers. An absent operation with no portable default returns error 1. A host built with the original session protocol keeps its original behavior.

A portable default with [`.MaxSteps`](Tags#module-contracts) spends one step on entry, one for each branch taken and one when control returns from a call. The work of every nested call also counts, including the NVM steps an older callback runs. The tighter limit applies when both the caller and callee have a budget. An exhausted budget ends the isolated session with error 5. The session's expression budget still applies separately.

### Direct certified injection

The [host](https://github.com/libneura/neura/blob/main/examples/modules/certified/host.nra) asks for a `module<Toggle>` using `modules.inject<module<Toggle>>(bytes, 100)`. On `modules.Injection.Ok(handle)` it calls `handle.invert(true)` like any other module method. A rejected archive or an insufficient step limit returns `modules.Injection.Error(4)`. Build the [provider](https://github.com/libneura/neura/blob/main/examples/modules/certified/provider.nra) separately against the same [contract](https://github.com/libneura/neura/blob/main/examples/modules/certified/toggle.nra).

```sh
neura build --verdict examples/modules/certified/provider.nra -o toggle.nmod
neura prove --verdict toggle.nmod
neura inspect toggle.nmod
neura build examples/modules/certified/host.nra -o toggle-host.nvr
pin=$(python3 -c 'import hashlib; print(hashlib.sha256(open("toggle.nmod", "rb").read()).hexdigest())')
neura run --trust-module-sha256 "$pin" toggle-host.nvr -- toggle.nmod
```

The host prints `false true`. The native runner verifies the provider before returning a handle. It needs neither a compiler nor the provider's source files.

1. The host supplies the expected id, digest, operation domains, portable defaults and law statements. The runner requires a finite certificate, at least one contract law, no sampled laws and no grants. Operations take and return Booleans or fieldless enums. Generic operations, associated types, run-time preconditions and postconditions are outside this profile.
2. The runner computes a static upper bound in NVM block steps for startup and every operation. Each block costs one step plus the greatest cost of its alternatives. A call includes both the callee and the continuation. Startup stops at the private ready request. The analysis rejects cycles, state operations, other host services, kernels and scheduling. Each image bound must fit the positive limit passed to `inject` and any applicable `.MaxSteps`. For a missing operation, the runner also checks the portable default against its declared `.MaxSteps`, counting the more expensive branch and the full cost of nested calls before building the lookup tables. `neura inspect` reports the bounds independently of proof status.
3. The runner checks the certificate's artifact hashes, then invokes the delivered circuit for **every** input row, including rows that no law mentions. It compares every result with the certificate, evaluates missing portable defaults and verifies all the host's contract laws on the resulting tables. A trap, disagreement, unsupported statement or exhausted verification budget prevents admission.
4. Only the verified tables remain. Calls use a checked lookup, with no further provider execution. A run can hold up to 16 certified handles. The verifier allows up to 1,024 callbacks, 64 arguments per operation, 65,536 total rows, one million NVM block steps and one million expression evaluations.

How admission is verified: the runner neither replays the law certificate nor checks that the image is the conversion of the archived NeuraIR. It checks the provider by its behaviour: the static step bounds of step 2, the run of every input row of step 3 against the certificate's tables, and the host's own law statements evaluated over those tables. This covers only contracts of the profile in step 1: stateless operations without grants whose arguments and results are Booleans or fieldless enums, with at least one law and no sampled law. Whether the image is the conversion of the recorded NeuraIR is checked only by `neura prove file.nmod` in the SDK, which rebuilds the image.

Use `open` for providers requiring state, capabilities or larger domains. An original archive with no finite certificate remains usable through `open`. Rebuild it to obtain a certificate for `inject`. `neura prove --verdict` also checks the circuit when a finite certificate is present. The independent [law checker](Laws) may reject proofs outside its supported fragment.

### Archive layout

`NMOD0001` begins with those eight ASCII bytes. Counts are little-endian unsigned 32-bit words. A blob has a byte count followed by the bytes. The complete archive is limited to 64 MiB.

| Field in order | Encoding |
| --- | --- |
| Contract id, hexadecimal contract digest, provider name | Three UTF-8 blobs |
| Required capabilities | A count and that many UTF-8 blobs in sorted order |
| Conversion flags | Bits 0 through 3 select optimization, nil-check elision, source maps and lift hints. Bit 4 marks a finite certificate |
| Evidence counts | Two words for certificates and sampled laws |
| Evidence, image | A [NeuraIR](NirFormat) blob and an [NVR](NVR) blob |
| Finite certificate, if bit 4 is set | Canonical JSON blob up to 2 MiB with SHA-256 hex digests `evidence` and `image`, and `operations` mapping names to result discriminants. The last argument varies fastest. |
| Checksum | The 32 SHA-256 bytes covering every preceding byte |

## Grammar delta

```ebnf
module-decl   = { tag } [ "export" ] [ "sealed" ] ( "let" | "const" ) name
                "=" "module" [ "<" module-param { "," module-param } [ "," ] ">" ]
                [ ":" qualified-name ] "(" { module-member } ")" ";" ;
module-param  = name ":" qualified-name ;
requirement   = { tag } [ "export" ] ( "const" | "comptime" ) name ":" type ";" ;
module-member = requirement | (* other module members *) ;
type          = (* other types *) | "module" "<" qualified-name ">"
              | "table" "<" type "," type ">" ;
table-expr    = "table" [ "<" type "," type ">" ] "(" table-arm { "," table-arm } [ "," ] ")" ;
table-arm     = ( qualified-name | "true" | "false" | "_" ) "=>" expression ;  (* "_" only last *)
```

`table` begins a type only before `<`, and a literal only before `(` or `<` in expression position; elsewhere it is a [reserved word](CoreLanguage#reserved-words) that names only a member, so `rows.table()` keeps its meaning and a local named `table` becomes an error. No other word is reserved: `type` is a built-in type name, and the law forms are those of [Laws](Laws). `.Opaque`, `.Tested` and `.Injectable` are new tags.

## Stage contracts

The parser retains module headers, declarations and table arms with their spans. Lowering resolves inheritance, checks completeness and opaque identity, and validates law obligations. [NeuraIR 1.25](NirFormat) preserves this information for import. Specialization resolves module parameters and lowers handle calls to dispatch over linked providers and, for contracts used by `inject`, verified table lookups. Hosts keep an executable description of the contract goals and portable defaults across proof erasure. Table entries are stored in discriminant order, and a lookup selects one by the key's ordinal (`enum_tag`) with a balanced comparison tree; the table stays an inline aggregate within the inline limit. Conversion sees executable operations after proof erasure. A program that uses none of these features can keep its earlier format.

## Phases

A changed image or certificate no longer matches the original operator pin, even if someone recomputes the archive checksum. Pinning is separate from proof: `neura prove file.nmod` checks the recorded evidence and conversion, while direct admission independently checks the host’s laws over the finite input domain. Isolated sessions do not verify laws.

The executable checks cover the [core and isolated sessions](https://github.com/libneura/neura/blob/main/tests/modules/contracts.py), [direct injection](https://github.com/libneura/neura/blob/main/tests/modules/certified.py), [tables](https://github.com/libneura/neura/blob/main/tests/collections/tables.py), [parameters and handles](https://github.com/libneura/neura/blob/main/tests/modules/parameters.py) and [laws](https://github.com/libneura/neura/blob/main/tests/laws/qualification.py). A prebuilt provider and a separately compiled host exercise the archive boundary.

## Decisions

A module has one base. Module parameters compose contracts. Primitive companions retain [`module implements`](Stdlib-Design#7-primitive-companion-modules). The law certificate format is shared with the rest of the language.

The proposal decided the following. The last two rows mark where the implementation departs from it.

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
| Primitive companions keep `module implements` as today ([Stdlib](Stdlib-Design#7-primitive-companion-modules)). | Express their contracts as modules. |
| **Changed.** Proposed: the law certificate is the only evidence, with no second checker. Implemented: the law checker remains the only check of `check`, `build` and `.nir` import, and `--verdict` adds an optional independent checker over the fragment that [Laws as the module's contract](#laws-as-the-modules-contract) lists. Reason: a second implementation gives an opinion that does not share the law checker's code, for the goals it covers. | Keep the proposal: no second checker, and no E1419. |
| **Changed.** Proposed: for the direct way the archive carries the NeuraIR behind the certificate and a check that the image's blocks are its conversion, and the loader checks the certificates. Implemented: the runner replays no law certificate and checks no conversion; it bounds the image's steps, runs every input row of a finite Boolean or fieldless-enum contract and checks the host's laws on the resulting tables ([Direct certified injection](#direct-certified-injection)). Reason: the runner has no compiler, and a finite table can be checked against the laws by evaluation, without designing the certificate-to-image link. | Keep the proposal: design the certificate-to-image link and admit any provider whose certificates check. |

## Deferred

Bounds on associated types, escaping dependent pairs, saved session state and optimizer use of proven facts have no implementation in this version. See [Comptime](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md) and the [laws design](https://github.com/libneura/neura/blob/main/docs/design/Laws031.md) for the related work.
