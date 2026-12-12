<!-- Generated from docs/lang/Laws.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Laws

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

A law declares a proposition that the compiler checks with a proof. It quantifies over every value in its domain. A module can export a law as part of its contract or keep it private for use in its own proofs.

In a `let` or `const` initializer, `law()` starts a law declaration and needs a claim. Parenthesize the callee as `(law)()` to call a zero-argument function named `law`.

<!-- example: check-file: examples/laws/boolean.nra -->
```neura
let BooleanLaws = module (
    .Pure
    let invert = func(flag: bool) -> bool => !flag;

    /// Two inversions preserve every Boolean.
    .Since("0.3.1")
    export let DoubleInversion = law (
        for flag: bool;
        claim: { invert(invert(flag)) == flag : bool };
    );
        | proof: {
            match (flag) {
                false => {==},
                true => {==},
            }
        };
);
```

The proof considers both Boolean values. In each case `{==}` reduces the two sides and checks that the resulting terms are equal. The [source example](https://github.com/libneura/neura/blob/main/examples/laws/boolean.nra) can be checked with `neura prove examples/laws/boolean.nra`.

## Statements and proofs

`for` introduces a universal variable, `given` introduces a hypothesis, and `last` names a pure expression. Use `claim` for a proposition or `holds` for a Boolean expression that must be true. More than one claim forms a conjunction. Quantifiers and hypotheses nest in the order they are written. Supply a value for `exists` with a `witness` step. A witness can use only the bindings in scope at that quantifier. Use `intro` for universals and named hypotheses that follow an existential.

Phase 1 covers Booleans, enums with or without payloads, tuples, and immutable class values. A [record](Types#records) is not covered in this release: a law cannot quantify over a record type, construct a record or call a record's method (E1409). A record is a value with components, which the checker would treat as a named tuple, but its constructor, its component reads and its methods, which take the record as their receiver, are not yet terms of the checker or of a NeuraIR law certificate. Plain `for` and `exists` over a class range over live instances. Write `for?` to include `nil` in a universal quantifier: `for? x: C;` binds `x` as a `C?`, which a test such as `x == nil` narrows as in code ([Narrowing](Types#narrowing)), and a `for?` law takes a `C?` argument, `nil` included. As a witness for an `exists` over `C`, the binder stands for itself and the proof checker requires it to be non-nil there. Elsewhere an untested binder is a `C?` where a `C` is expected, which is [E1409](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1409.md): as an argument to a function that takes a `C`, and as a side of an equality typed at `C`, so `{ x == x : C }` is an error and `{ x == x : C? }` compares the optionals. A `.nir` artifact whose statement compares such a binder at `C` is refused by the proof checker the same way. Propositional equality compares the contents of values according to their types. Laws can call pure functions whose admissible operations terminate without trapping.

Use `match` to refine an enum or Boolean. Within a constructor arm, a recursive law call can serve as an induction hypothesis if it uses a strictly smaller structural subterm. `rewrite proof in { ... }` requires a motive with a hole written `_`. `reverse rewrite` reverses the direction. Use `have` to name an intermediate proof, `calc` for an equality chain, and `split` for a conjunction. `decide` checks closed or finite goals within the proof fuel budget.

Reflexivity, `{==}`, does not split on whether a `for?` binder is `nil`. A claim that passes the binder to a function that takes a `C?` and compares the result with a test of the binder is not proved by `{==}` alone; split the cases with `if`, and prove each one:

<!-- example: check -->
```neura
.[Immutable]
const Flag = class ( export last enabled: bool = true; );

let Flags = module (
    .Pure
    export let present = func(flag: Flag?) -> bool => flag != nil;

    export let Present = law (
        for? flag: Flag;
        claim: { present(flag) == (flag != nil) : bool };
    );
        | proof: {
            if (absent: flag == nil) {
                {==}
            } else {
                {==}
            }
        };
);
```

## Module inheritance

An inheritable module can declare an abstract law by omitting its `| proof:` clause. A concrete derived module supplies the proof with `proof let LawName: { ... };`. The inherited statement stays fixed. An override that changes a function used in an inherited proof causes the compiler to check the proof against the new implementation.

Separately compiled modules retain law statements and certificates in [NeuraIR 1.16](NirFormat#revision-116-laws). A compiler reading an artifact verifies the certificates again. Once verification finishes, the compiler removes laws and proofs before optimization and circuit conversion.

## Diagnostics and later phases

`neura prove` checks laws without compiling a circuit. A failed proof also prevents `neura check` and `neura build` from succeeding. [Diagnostics](Diagnostics#e14xx-laws-and-proofs) lists the law codes. E1412 is reserved for trap propositions. E1417 and E1418 are reserved for class invariants, and E1419 for the independent verdict checker. E1420 rejects an axiom declaration outside the trusted standard library. E1421 reports a feature deferred to a later phase.

The [design](https://github.com/libneura/neura/blob/main/docs/design/Laws031.md#7-phased-rollout-plan) describes later phases for machine numbers, traps, and trusted axioms, as well as interface and class declarations, generic laws, project-wide laws and loop induction. A later-phase construct receives a diagnostic when used with a Phase 1 compiler.
