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

A law may quantify over Booleans, enums with or without payloads, tuples, immutable class values and the machine values described below. A [record](Types#records) is not covered in this release: a law cannot quantify over a record type, construct a record or call a record's method (E1409). A record is a value with components, which the checker would treat as a named tuple, but its constructor, its component reads and its methods, which take the record as their receiver, are not yet terms of the checker or of a NeuraIR law certificate. Plain `for` and `exists` over a class range over live instances. Write `for?` to include `nil` in a universal quantifier: `for? x: C;` binds `x` as a `C?`, which a test such as `x == nil` narrows as in code ([Narrowing](Types#narrowing)), and a `for?` law takes a `C?` argument, `nil` included. As a witness for an `exists` over `C`, the binder stands for itself and the proof checker requires it to be non-nil there. Elsewhere an untested binder is a `C?` where a `C` is expected, which is [E1409](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1409.md): as an argument to a function that takes a `C`, and as a side of an equality typed at `C`, so `{ x == x : C }` is an error and `{ x == x : C? }` compares the optionals. A `.nir` artifact whose statement compares such a binder at `C` is refused by the proof checker the same way. Propositional equality compares the contents of values according to their types. A law can call a function declared `.Pure`, or one tagged only `.Commutative`, `.Associative` or `.Idempotent`, since those tags already require purity. In either case the checker verifies that each body the call reaches is pure and that its admissible operations terminate without trapping.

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

## Induction

For structural induction, match an enum and apply the law to a payload of the same enum type. The checker looks for a single lexicographic argument order that decreases at every recursive call. For example, a function can change an accumulator before its recursive enum argument in the parameter list. The checker can put the enum first in the order.

For integer induction, write `measure: n;` on a law with an explicit proof. Use `measure: outer, inner;` for a lexicographic measure. Earlier components must stay equal until one decreases. The checker must establish a non-negative, strictly smaller value at that position. A branch test such as `n > 0` justifies `n - 1`. Dividing a positive integer by a constant greater than one or shifting it right by a valid positive count also makes progress. An unguarded subtraction that may trap fails [E1411](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1411.md), even in a recursive call.

[The countdown example](https://github.com/libneura/neura/blob/main/examples/laws/induction.nra) proves that `drain` returns zero. Its zero case reduces directly. In the other branch the recursive law call supplies the proof for `n - 1`. The compiler separately checks termination of the function body. A recursive proof that repeats the same argument fails [E1413](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1413.md). Non-generic laws in one module can also prove each other by induction when every call in the cycle strictly decreases a shared integer measure. A cycle without this evidence fails [E1414](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1414.md).

### Loop induction

The example's second law proves that flipping a Boolean twice on every iteration preserves its original value. A `loop_induct` block proves an equality whose left side calls a pure function. The optional name in parentheses identifies that function. The `invariant` and `variant` clauses name the function's state variables in parentheses. They may also use the law's arguments.

<!-- example: fragment: proof of PreservesFlag in examples/laws/induction.nra -->
```neura
loop_induct(flip_twice) {
    invariant(current): { current == flag : bool };
    variant(left): left;
    entry: {==};
    step: invariant;
    exit: invariant;
};
```

- `entry` establishes the invariant after initialization. In a `do` loop the checker executes the unguarded first iteration before this proof.
- `step` assumes the invariant and the loop condition, then proves the invariant for the updated state. The checker verifies a non-negative, strictly decreasing integer variant on every path, including the update of a `for` loop. For an unsigned counter `i` incremented by one while `i < n`, use `n - i`.
- `exit` assumes the invariant and the negated condition, then proves the returned value satisfies the claim. Both `step` and `exit` can use `invariant` as a proof of the invariant at the loop head.

The checker supports one top-level `while`, three-clause `for` or post-test `do` loop with straight-line initialization, local state, no early exits and one return expression after the loop. It checks safety and termination on arbitrary loop state before applying the written invariant. Loops that need a stronger invariant to prove arithmetic safety or termination remain unsupported. Both measures and loop proofs are replayed from NeuraIR and erased before execution.

Run `neura prove --verdict examples/laws/induction.nra` to [independently check](#independent-proof-checking) both example proofs.

## Generic laws

Write `law<T>` to prove a statement for every supported type `T`. The checker treats `T` as an opaque type when it checks the proof. A proof can pass a value of `T` through a generic pure function, form a tuple or enum with it, and use propositional equality at `T`.

In the [identity example](https://github.com/libneura/neura/blob/main/examples/laws/generic.nra), `Identity` unfolds the body of `identity<T>`. Then `Twice` uses `Identity<T>` twice, with the result of the first call and with the original value. The final proof instantiates `Twice` at `bool`.

<!-- example: check-file: examples/laws/generic.nra -->
```neura
export let GenericLaws = module (
    .Pure
    export const identity = func<T>(value: T) -> T => value;

    export let Identity = law<T> (
        for value: T;
        claim: { identity<T>(value) == value : T };
    );
        | proof: {==};

    export let Twice = law<T> (
        for value: T;
        claim: { identity<T>(identity<T>(value)) == value : T };
    );
        | proof: trans(Identity<T>(identity<T>(value)), Identity<T>(value));

    export let BooleanExample = law (
        for flag: bool;
        claim: { identity<bool>(identity<bool>(flag)) == flag : bool };
    );
        | proof: Twice<bool>(flag);
);
```

Supply the type arguments explicitly when applying a generic law in a claim or proof. To apply the same generic function to both sides of an equality witness `equal`, write `cong<T>(identity, equal)`.

A declaration such as `law<T: Marker>` uses the same [bounds](Polymorphism) as a function. The checker verifies the bounds at each application, including when reading a certificate from NeuraIR. Only types supported in law statements may be supplied. A bound does not supply proofs about an interface's methods. Dynamic dispatch through a type parameter is outside the proof language.

A witness of type `T` must also work when `T` is an immutable class. The checker therefore requires evidence that the witness is present, such as an earlier `for x: T` binding.

An inherited `proof let` can use the type parameter names from the original declaration. Recursive proofs must keep those type arguments unchanged. Use an explicit proof for an arbitrary `T`. The checker cannot enumerate a variable of type `T` with `decide`, and `.Tested` requires concrete domains.

## Module inheritance

An inheritable module can declare an abstract law by omitting its `| proof:` clause. The statement stays fixed. A provider that leaves requirements open may defer the proof. A provider that supplies them all can write `proof let LawName: { ... };` or let the compiler try `decide`. The default checks all combinations of Boolean and fieldless enum arguments and checks a closed claim directly. A failure reports the provider, the arguments and both evaluations. A type outside this enumeration or exhausted proof fuel calls for an explicit proof ([E1404](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1404.md)).

In [the traffic light example](https://github.com/libneura/neura/blob/main/examples/laws/traffic.nra), `Cycle` requires `next` and `previous` and declares the inverse law. `Traffic` supplies both functions. Running `neura prove examples/laws/traffic.nra` reports `Cycle.Inverse` as abstract and `Traffic.Inverse` as proven. Changing the yellow arm of `previous` to return red breaks the proof at `light = Green`.

A law may name an associated type or constant of its contract. The checker resolves each against the provider when it checks the statement and any explicit proof. An associated type bound to a Boolean or fieldless enum can therefore use `decide`. A table lookup uses the key's discriminant, exactly as in ordinary code, including when the variant has a payload. A table used as a proof constant must have literal entries.

`.Commutative`, `.Associative` and `.Idempotent` each add a quantified law over a module function. They require the function to be pure. The following provider discharges eight cases of associativity, four of commutativity and two of idempotence.

<!-- example: check -->
```neura
let Algebra = module (
    .[Commutative, Associative, Idempotent]
    export let combine = func(left: bool, right: bool) -> bool;
);

const Union = module:Algebra (
    export const combine = func(left: bool, right: bool) -> bool => left || right;
);
```

To prove an inherited tag explicitly, name the operation followed by the tag. The generated statement uses the binders `x`, `y` and `z` in that order, as many as the law takes. Unary idempotence means `f(f(x)) == f(x)`. Binary idempotence means `f(x, x) == x`.

<!-- example: check -->
```neura
let Mapping = module (
    .Idempotent
    export let normalize = func(value: int) -> int;
);

const Identity = module:Mapping (
    export const normalize = func(value: int) -> int => value;

    proof let normalize.Idempotent: {==};
);
```

If an override changes a function that an inherited proof uses, the compiler checks the proof against that implementation. Separately compiled modules retain the statement and certificate, including an implicit `decide`, in [NeuraIR](NirFormat#revision-116-laws). Importing a module verifies the certificates again. The compiler erases laws and proofs before optimization and circuit conversion. [Module contract tags](Tags#module-contracts) also describe the separate effect checks and runtime conditions.

## Class invariants

An `invariant law` describes the state of each instance after construction and at the boundary of every method call. The [account example](https://github.com/libneura/neura/blob/main/examples/laws/account.nra) keeps its balance nonnegative. A withdrawal checks the amount against the current balance before subtracting it.

<!-- example: check -->
```neura
export let Account = class (
    export let balance: int64 = 0;
        | get: balance;

    export let NonNegative = invariant law (
        holds: balance >= 0;
    );

    export let withdraw = func(amount: int64) -> bool {
        if (amount < 0 || amount > balance) {
            return false;
        }
        balance -= amount;
        return true;
    };
);
```

Run `neura prove examples/laws/account.nra` to check the full example, including its setter and constructor. Removing the upper check on `amount` lets a withdrawal take the balance below zero. The compiler reports [E1401](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1401.md) when it cannot establish the invariant.

The checker starts with the field initializers and verifies every constructor overload, including implicit construction. For a method or setter that writes a guarded field it assumes the invariant on entry and checks every normal return. It checks the invariant before calls that might re-enter the instance and discards earlier branch facts after the call. A subclass inherits these guarantees. It can call the base class's checked operations and declare additional invariants on its own fields.

A guarded field can be private, immutable, or exposed through [accessors](Types#accessors). An unguarded public write is [E1417](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1417.md). Taking a mutable reference to the field is [E1418](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1418.md), even inside the class. These restrictions let the checker account for every write, including writes in a separately compiled program.

Use `holds` for Boolean fields and comparisons of integer fields with literals, or `claim` for an equality. Combine conditions with `&&` or multiple clauses. Each field's allowed values must form a single interval. The checker tracks comparisons, branches, checked addition and subtraction, and loops that preserve the invariant at each iteration. It checks the result on normal paths, so arithmetic overflow can still trap. Omit the proof or write `| proof: decide;` to run this check. A `{==}` attachment requests the same check. Unsupported predicates and control flow fail verification. The compiler erases the invariant before circuit conversion.

## Machine values and arithmetic outcomes

A typed integer literal and an integer operation use the same widths, signedness, checked arithmetic, shift bounds and rounding of integer division as [ordinary code](Numbers). An equality requires two total expressions, even if both sides spell the same expression ([Resource limits](#resource-limits)). The checker evaluates closed operations and permits symbolic operations it can establish as safe, including comparisons, Boolean bit operations and division by a positive constant. It rejects a possible trap it cannot rule out ([E1411](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1411.md)).

`no_trap` claims normal termination. `traps` requires a trap, optionally naming the class. `outcome` requires equal results or the same trap class on both sides. The checker recognizes `ArithmeticError` from integer operations. An unresolved possible trap remains an error. Each of these claims is scoped as [Resource limits](#resource-limits) describes.

<!-- example: check -->
```neura
let Division = module (
    let Halving = law (
        for value: int32;
        no_trap: value / 2;
    );
        | proof: {==};

    let ZeroDivisor = law (
        traps(ArithmeticError): 1 / 0;
    );
        | proof: {==};

    let SameTrap = law (
        outcome: { 1 / 0 == 2147483647 + 1 : int32 };
    );
        | proof: {==};
);
```

### Resource limits

`no_trap`, `.NoTrap`, `.Total` and law equalities are claims about the language semantics with unbounded frame depth and heap: a call can still stop at the machine's frame-depth, heap or whole-run step limit, but the per-call limit of a function under `.MaxSteps` is part of its meaning and counts as a possible trap. So a law about a recursive function without `.MaxSteps` can be proved even where a run of the same call would need more frames than the machine allows.

A law, a trap claim, `decide`, `.NoTrap` and `.Total` treat a call of a function under `.MaxSteps` as a call that may trap ([E1411](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1411.md)), an [endpoint](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md#tags) whose budget a task scope enforces included, whether the law calls it directly, through another function, or through the override that a provider supplies when an inherited law is checked again for that provider. The note names the function and the label points at its `.MaxSteps`. The checker counts no machine steps, and the steps of a call depend on optimization ([Tags](Tags#resource-management)), so it establishes no static bound for such a call. An override that adds or lowers `.MaxSteps` therefore fails every inherited law that reaches it.

<!-- example: error: E1411 -->
```neura
let Counter = module (
    .[Pure, MaxSteps(steps: 5)]
    export let drain = func(n: uint32) -> uint32 => if (n == 0) 0 else drain(n - 1);

    export let Drains = law (
        no_trap: drain(100);
    );
        | proof: {==};
);
```

String equality uses UTF-8 bytes and `byte_length` counts them. A float in a propositional equality is compared by its encoding, so each NaN equals itself and positive and negative zero differ. Executable comparisons, including a comparison in `holds`, follow IEEE 754. The checker evaluates closed float arithmetic with the same bit operations and rounding as the compiled program. The `to_bits` and `from_bits` conversions preserve every bit.

## Sampling a law

`.Tested(cases: N)` marks a test-only statement. `neura test` checks it in each complete provider in a listed file. `N` is an integer from 1 to 1,000,000. Each law starts its own fixed random stream. Samples include boundary values for integers and, for floating-point arguments, both zeroes and a NaN. A failed sample reports its case number and arguments. A false `given` excludes that sample.

<!-- example: test -->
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

const Half = module:Scale (
    .Pure
    export const halve = func(value: uint32) -> uint32 => value / 2;
);
```

`neura prove` labels these records `TESTED` and leaves the sampling to `neura test`. A tested statement has no certificate. It cannot be used as evidence in another proof, take a `proof let`, replace an inherited obligation or establish eligibility for direct injection.

## Independent proof checking

`neura check`, `neura build` and the import of a `.nir` file rely on the law checker alone. Use `neura prove --verdict` to require an optional second check of every proven law. The SDK first checks the ordinary certificates. A separate checker then reads the typed statements and function bodies before proof erasure. It resolves inherited calls against each provider, including overrides that reuse an inherited proof. Abstract and sampled laws keep their original status.

For example, `neura prove --verdict examples/laws/boolean.nra` evaluates both possible inputs to `invert` and checks the result of two calls against the input. It reaches its verdict without replaying the author's `match` proof.

The second checker covers the following cases.

- For [module laws](#module-inheritance) it enumerates Boolean and fieldless enum quantifiers, with at most 65,536 values per enum. It evaluates logical connectives, conditionals, tuples, equality, string literals, closed checked integer arithmetic through 64 bits and calls to pure functions built from supported expressions and local bindings. It can also carry an arbitrary universally quantified value through a function. In [the generic example](https://github.com/libneura/neura/blob/main/examples/laws/generic.nra) the result must be the same opaque value as the input. Different variable names give no evidence that two values differ.
- For [induction](#induction) it checks a local recursive function that tests an unsigned counter against zero and calls itself with the predecessor. For a `while` loop with an unsigned countdown and straight-line local assignments, it verifies an equality invariant at entry and after one arbitrary step, then checks the return value at exit. Mutual induction, lexicographic measures and inherited induction proofs are outside this check.
- For [class invariants](#class-invariants) it checks for writes and mutable aliases, then follows paths through initialization, constructors and methods that write guarded fields. It uses linear inequalities to rule out a violation on each normal return. It handles Boolean and integer bounds, branches, addition and subtraction, as in [the account example](https://github.com/libneura/neura/blob/main/examples/laws/account.nra). Calls and loops in these paths fall outside this check.

In short, the second checker covers Boolean and fieldless enum quantifiers with closed checked integer arithmetic and calls to pure functions built from supported expressions; induction over a local recursive function or `while` loop that counts an unsigned counter down to zero; and class invariants made of linear integer and Boolean bounds over paths without calls or loops. Everything else, a law the law checker proves included, is outside it. An unsupported operation, a counterexample or an exhausted verification budget fails the command with [E1419](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1419.md). For example, the ordinary checker supports arithmetic trap claims and floating-point operations that the second checker cannot verify. See [Check proofs](Tooling#check-proofs) for build and archive options. [Direct injection](Module-Interfaces#direct-certified-injection) does not use either checker at run time: the runner runs every input row of a finite Boolean or fieldless-enum provider and checks the host's laws on the resulting tables. Both points depart from the original proposal ([Decisions](Module-Interfaces#decisions)).

## Diagnostics and later phases

For source and `.nir` files, `neura prove` checks laws without compiling a circuit. For a [provider archive](Module-Interfaces#injection), it also rebuilds the recorded image. A failed proof also prevents `neura check` and `neura build` from succeeding. [Diagnostics](Diagnostics#e14xx-laws-and-proofs) lists the law codes. [E1412](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1412.md) reports a refuted trap claim. [E1417](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1417.md) and [E1418](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1418.md) protect class invariant fields. E1420 rejects an axiom declaration outside the trusted standard library. E1421 reports a feature deferred to a later phase.

The [design](https://github.com/libneura/neura/blob/main/docs/design/Laws031.md#7-phased-rollout-plan) also describes formatted strings, arbitrary trapping calls and memory operations, trusted axioms, interface declarations, general class laws and project-wide laws. These remain outside the checked subset.
