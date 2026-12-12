# Neura 0.3.0: class hooks and startup blocks

This note fixes the design of the 0.3.0 milestone that adds class-level read and admission hooks and the startup block `static scope`. A class hook runs whenever a reference of that class is read from storage or admitted to storage, a parameter or a result; it is a rule about a class's references everywhere, where a [field accessor](../lang/Types.md#accessors) is a rule about one field. The note builds on [semantic facts and representations](Representation030.md), which reserved the hook fact and the policy provenance of a reference, and on [storage and construction](Storage030.md), whose value words carry that provenance. It is a design note in the sense of [the 0.3.0 baseline](Release030.md). Rows move to [Types](../lang/Types.md), [Modules](../lang/Modules.md), [NVR](../runtime/NVR.md) and [NVM](../runtime/NVM.md) in the change that implements them.

Status: *proposed* on 2026-11-17. The owner was away and had asked for autonomous work toward 0.3.0, so the rows are implemented as written by autonomous agents and await the owner's confirmation. Later changes to a row are made here, with the reason.

This note is a design record, and the feature it designs, class hooks, was removed in 0.3.1: a hook clause is now E0295 ([Removed in 0.3.1](#removed-in-031)). Its examples keep the syntax of 0.3.0, and some forms in them are retired; [Types](../lang/Types.md) states the current form.

A program that declares no class hook and no startup block keeps its image bytes, its steps and its peak cells.

## Removed in 0.3.1

Class hooks were removed in 0.3.1; startup blocks stay. A hook made every read and store of a class reference a call that the program did not show, gave each reference that a hook could reach a second word for its policy, and gave `nil` a class, which optional types have since replaced: a class type is never absent, and `C?` is the optional ([Optional types](../lang/Types.md#optional-types)). A `| get:` or `| set:` clause at the head of a class body is now [E0295](../diagnostics/E0295.md); a clause after a member is still an [accessor](../lang/Types.md#accessors). Write instead:

- for a hook that rejected nil, a reference of a non-optional class type;
- for a hook that checked or replaced a reference, a call of that code where the value is read or stored, or a field with accessors.

The codes `E0215`, `E0216` and `E0538` to `E0546` are retired. NeuraIR 1.22 and NVR 1.16 hold no hook attributes or operations; the runtime still executes the images 0.3.0 wrote ([NVR](../runtime/NVR.md#class-hooks-18)), and a `.nir` file with a hook is refused ([NeuraIR 1.22](../NirFormat.md#revision-122-no-class-hooks)). The sections below that describe hooks are kept as headings only; the rows about hooks in the later tables record the 0.3.0 milestone.

## What exists at the baseline

| Area | Baseline |
| --- | --- |
| Accessor clauses | `Parser::accessor_clauses` reads `\| get:` and `\| set:` after a member's `;` into `Declaration::accessors`. `declare_accessors` and `lower_accessors` (`lowering_accessors.inc`) make hidden functions `$get_<field>` and `$set_<field>`, linked by the attributes `accessor.get`, `accessor.set` and `accessor.of`. No member may begin with `\|`, so a clause before the first member is free. |
| Words | `get`, `set`, `value`, `instance` and `scope` are ordinary identifiers that the parser reads by context. `static` and `override` are keywords. `static scope` does not parse: `declaration()` expects `let` after `static`. |
| Startup | Each file has one body, built in `Lowering::run`, of its bindings and top-level statements in source order. `Converter::order_initialization` orders the files, and makes an initializer written as a literal an image constant (`Converter::constant_initializer`). Class statics run on first active use behind the guards of `lower_static_initializers`. A file-level `scope { }` is `E0607`. |
| References | A reference is one handle word. Nil is word 0 and carries nothing: a typed nil cannot be told from an untyped one at run time. An object's class is read from its header (`StateOp::ReadTag`). |
| Summaries | `PurityAnalysis::Fact::Hooks` and `Summary::hooks` exist and nothing sets them. |
| Tier 3 | `analyse_flags` (`tier2.cpp`) proves which frame slots are initialized at each entry of a function program. It assumes that parameters are initialized at entry 0, that every other slot is not, and that a `Call` exit sets only its result slots. |

## Class hook clauses

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

## Policies

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

## Events

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

### Recursion

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

## Representation

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

## Lowering and artifacts

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

### Derivation

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

### Rows other milestones add

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

### Optimization and tiers

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

### Debugger

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

## Startup blocks

<!-- example: fragment: 0.3.0 design that the compiler does not accept yet -->
```neura
static scope {
    last handlers = load_handlers();
    register_all(handlers);
}
```

```text
startup-block = "static" "scope" block
```

| Rule | Status |
| --- | --- |
| `static scope { ... }` is written among the top-level statements of a file or among the members of a module. It has no `export`, no tags and no `;` after its `}`. | proposed; implemented |
| `scope` after `static` is read by context. `static let` and every other use of `static` and `scope` are unchanged. | proposed; implemented |
| The block is an ordinary block: its bindings are local to it and it may shadow nothing an ordinary block could not. It is not a task scope and is not evaluated by the compiler. | proposed; implemented |
| It runs once per execution, at its place in source order among its file's initializers and top-level statements, under [the existing order](../lang/Modules.md#initialization). A module's block runs where the module is written. A file may have several. | proposed; implemented |
| A block runs whether or not anything in its file or module is used, and is never removed as unreachable. A module shared by several imports, from source or from `.nir`, runs its blocks once. A module that inherits another does not run the base's blocks again. | proposed; implemented |
| It is an error in a function, a class, an interface, an enum, a nested block, or a generic declaration (`E0218`). | proposed; implemented |
| `return` in the block is `E0470`. So is postfix `?` on a `Result`, once the absence milestone adds it. A fallible helper's result is handled in the block. | proposed; implemented |
| The block is not inside a function: `scope { }`, `spawn` and `select` written in it are rejected as they are at file level today (`E0607`, `E0603`, `E0606`). Calling a function that uses them is legal where it is legal from a top-level statement. | proposed; implemented |
| A trap in a block ends the run before `main`. Each test of `neura test` runs every block again in a fresh execution. `check`, `emit-ir`, the language server and test discovery run none. A library with startup blocks and no entry point is not runnable. | proposed; implemented |
| Class statics keep first-active-use initialization. A block that uses a class initializes it there. | proposed; implemented |
| Lowering adds the block to its file's body as an `IrOp::Block` with its own span, in `Lowering::run`. No NeuraIR or NVR version changes. | proposed; implemented |
| A debugger launch sets its breakpoints before the first initializer runs, so a breakpoint in a startup block stops. | proposed; implemented |
| The formatter writes `static scope {` on one line and the body as a block. The language server lists a startup block in the outline as `static scope` and folds it. | proposed; implemented |

### Hook-bearing initializers

Class hooks were removed in 0.3.1 ([Removed in 0.3.1](#removed-in-031)); this section described them.

## Diagnostics

The class hook codes below (`E0215`, `E0216`, `E0538` to `E0546`) are retired since 0.3.1; a hook clause is `E0295`. The milestone shares its assigned codes with the lifetime milestone (`defer`, `using`, generators and events; `docs/design/Lifetime030.md` on its own branch), which uses `E0219` to `E0222`, `E0471` to `E0479` and `E0550`. `E0223`, `E0224`, `E0312` to `E0314`, `E0547` to `E0549` and `E0551` to `E0559` are assigned to neither and stay free.

| Code | Title | Span | Message and fix |
| --- | --- | --- | --- |
| `E0215` | malformed class hook clause | the first wrong token | "expected 'get' or 'set' after '\|'", "expected ':'", "a class hook clause ends with ';'", "only '.override' may follow 'get' or 'set'", or "a class hook clause takes no tags". Help: `\| get: <expression>;` or `\| set: { ... };` |
| `E0216` | class hook outside a declared class | the `\|` | "an interface (module, enum, anonymous class) cannot declare class hooks". Help: declare the hooks on a named class |
| `E0217` | malformed startup block | the first wrong token | "expected '{' after 'static scope'", "a startup block takes no tags (no 'export')", or "a startup block has no ';' after its '}'", with a fix that removes the `;` |
| `E0218` | misplaced startup block | `static scope` | "a startup block is written at file or module level". Help: move it, or call a function from a file-level block |
| `E0470` | `return` in a startup block | the `return` or the `?` | "a startup block returns nothing and cannot be left early". Help: handle the result with `match`, or put the work in a function |
| `E0538` | duplicate class hook clause | the second clause, with a label at the first | "class 'C' already has a 'get' hook" |
| `E0539` | class hook replaces an inherited one without `.override` | the clause keyword, with a label at the inherited clause | "class 'D' inherits a 'set' hook from 'C'". Fix: insert `.override` |
| `E0540` | `.override` on a class hook that overrides nothing | `.override` | "no base of 'C' has a 'get' hook". Fix: remove `.override` |
| `E0541` | class hook on a class with synchronized methods | the clause, with a label at the `#Synchronized` | "a hook would read a 'C' outside its guard". Help: validate in the synchronized methods |
| `E0542` | class hook that does not yield its class | the expression, or the end of a block that can fall through | "a 'get' hook of 'C' yields a 'C', found 'T'" or "this path returns no value" |
| `E0543` | class hook that returns a new object | the `new` expression | "a subclass of 'C' would inherit this hook and receive a 'C'". Help: mark the class `#Final`, or return `instance`, `value`, `nil` or an existing object of the same class |
| `E0544` | class hook that may suspend | the clause, with a label at the operation or call | "a class hook cannot use the scheduler: 'send' may suspend" |
| `E0545` | hooked class storage without an initializer | the declaration's name | "'C' has a 'set' hook, so 'slot' needs an initializer". Fix: append `= nil`, marked as changing behavior, since the hook then runs |
| `E0546` | hooked class reference at a bodyless function | the parameter or result type | "'C' references carry a class policy that a host binding cannot keep". Help: pass an identifier or a plain data class |

Each code gets its page under `docs/diagnostics/`, a line in the index, and a failing example. Existing codes are reused where they already say the right thing: an immutable binding assigned (`value = other;` in a clause), an accessor clause on a member that cannot have one, and a tag's own code for a checked tag that a hook breaks.

## Edge cases

Accepted unless marked *rejected*.

Cases 1 to 55, about class hooks, were removed with them in 0.3.1.

**Startup blocks**

56. `static scope { }` empty, at file level and in a module: accepted.
57. Two blocks in one file, with globals between them: run in source order with the globals.
58. `static scope { ... };`: rejected, `E0217`, with the fix that removes `;`.
59. `static scope` followed by a line break and `{`, or by a comment and `{`: accepted; the formatter joins them.
60. `static scope (handle) { }`, `static scope;`, `static scope` at the end of the file: rejected, `E0217`; recovery skips to the matching `}` or the next `;`.
61. `export static scope { }` and `#Tag` above a block: rejected, `E0217`.
62. `static scope { }` in a function body, a class, an interface, a nested block, or a `module<T>`: rejected, `E0218`.
63. `static let scope = 1;` in a class, a local named `scope`, and the statement `scope { }` in a function: unchanged.
64. `return;` in a block: rejected, `E0470`. `return` inside a lambda written in the block: accepted, it returns from the lambda.
65. `break` or `continue` outside a loop in the block: today's error; inside a loop in the block: accepted.
66. `scope { }` or `spawn` directly in the block: rejected with today's `E0607` and `E0603`.
67. A binding in the block named like a file global: follows the block scoping of an ordinary block.
68. A block in an imported file whose members are never used: runs.
69. A file imported by two files, and a `.nir` module linked twice: its blocks run once.
70. Files that import each other: blocks run in the cycle's order, and a read of a global not yet initialized is the existing failure.
71. A block that traps: `main` does not run, and the exit status is the trap's.
72. A block in a library built with no entry point: `check` accepts it; `build` of an image still needs an entry.
73. `static scope {` with no closing brace: `E0203` as today, and the editor still lists the file's earlier symbols.

## Order of work

Each step is one commit on `m4-integration` with the targeted tests named. The full gate runs once, at the end.

| Step | Content | Targeted tests | Changes images |
| --- | --- | --- | --- |
| 1 | This note | doc checks | no |
| 2 | `static scope`: parser, lowering into the file body, `E0217`, `E0218`, `E0470`, formatter, outline, pages and examples | parser and UI fixtures for cases 56 to 74; a multi-file order program; `neura test` reset; a debug-adapter test with a breakpoint in a block | only programs that use it |
| 3 | Hook clause syntax and declarations: parser, `lowering_hooks.inc`, attributes, the NeuraIR minor, `E0215`, `E0216`, `E0538` to `E0543`, `E0545`, formatter and language server. A program with a clause is rejected at the end of lowering with "class hooks are not executable yet", so nothing unimplemented can run. | parser and UI fixtures for cases 1 to 31, 33 and 34; `.nir` round trip; an older-minor reader refusal | no |
| 4 | The audit of lowering's temporaries, `elaborate_class_hooks`, the derivation, the verifier rule, `Summary::hooks`, the IR optimizer rows, `E0544`, `E0546`. A hidden symbol the audit finds without a `$` name is not renamed, because a name can reach an image's optional metadata: it is added to a list of exempt symbol kinds in `class_hooks.cpp`, and new temporaries are created with `$` names. | IR tests of the event count for each row of the derivation table; one must-decline test per IR pass; the identity set's images compared | no |
| 5 | The NVR minor, `HookEnter` and `HookLeave` in the machine, loader, writer, assembler and decompiler, the trap reasons, tier 2 and tier 3 declines | assembler-level tests; a malformed-image test for each operation | no |
| 6 | The converter: two-word references, selection and dispatch, the commit exit, boxing at one-word boundaries, hook-bearing initializers; the step 3 rejection is removed; debugger display | the trace programs below in every execution mode, with `NEURA_TIER3_VERIFY=1` and `NEURA_TIER_CHECK=2`; the debugger zero-event test | programs with a clause |
| 7 | Language pages, the diagnostics pages, examples, changelog, status | doc checks, doc examples | no |
| 8 | Native tier 3 for hook functions, when the performance gate asks for it | tier-boundary and the hot-read benchmark | no |

## Gate and acceptance

- Every image of the identity set, the extended set and the examples is byte for byte the image built before the milestone, with the same steps and peak cells. No program there declares a hook or a startup block.
- A trace corpus with hand-derived expected output, in which each clause appends to a log: locals, fields, static fields, parameters and results, arrays and lists, tuples and enums, captures, destructuring, patterns, interfaces, base classes, `class`, generic specializations and variadics; typed and untyped nil; replacing an object of one class with another; inheritance and `.override`; a setter that traps and leaves the old value; `last`; a destroyed owner; initialization cycles. Bounded `any` joins the corpus with the matching milestone.
- The corpus gives the same log from source, from `.nir` and from a serialized image, optimized and not, in every execution mode of [the baseline](Release030.md#execution-modes), and with optional metadata stripped.
- Startup: multi-file order, an import cycle, a module linked twice, a trap before `main`, an unused module, a fresh run per test, a class first used in a block, and a debugger stop in a block.
- A hooked global written `= nil` runs its setter at startup and is not in the image's constants; a read before it fails as uninitialized.
- The debugger test of the debugger table passes with zero difference.
- The recursion and nesting traps, the result check and the cast rule each have a program, and a malformed image that leaves an event open or closes one twice is rejected by the loader or trapped.
- The performance gate of the baseline holds, and a benchmark of a hot hooked read is added to the recorded set with its steps.

The executable hook suite exercises 19 source-derived cases with fixed traces or traps. Source and serialized NeuraIR builds agree byte for byte under each metadata and optimization setting. Each image also round-trips through the assembler. The traces and resource counters agree across eight runtime configurations, including eager shadow execution with verification enabled. The debugger tests step into and out of a getter, inspect nil policy in fields and list elements, and inspect the previous value after a setter trap. Pausing and inspecting at every block preserves output, resource counts and the hook counter.

All 291 images in the preceding storage milestone's identity corpus rebuild byte for byte on the hook compiler, including the original generated programs. The expanded generator compiles seeds 1–40 and includes hook policies in 26 of them. Five hook-bearing seeds matched tier 0 across 25 modes in an unlimited-run check.

## Migration

No existing source changes meaning: no class has a hook, and `static scope` did not parse. For the migration guide:

- A class that gains a `set` hook makes every declaration of its type without an initializer an error (`E0545`); the guide shows `= nil` and what then runs at startup.
- A global or static of a hooked class written `= nil` is no longer set when the image loads. Code that read it early, during a class's own initialization or from an earlier file, now fails as uninitialized.
- A top-level statement that existed only to run startup work may move into `static scope`, which also gives it local bindings.
- Prebuilt `.nir` needs no rebuild for hooks. A module that declares one cannot be read by a 0.2 compiler.
- The count of fields and statics whose default a hook would admit ([the baseline's inventory](Release030.md#migration-inventory)) is the number of declarations a class would have to give initializers to if it adopted a `set` hook.

## Decisions taken without the owner

| Decision | Reason |
| --- | --- |
| Policy provenance is a second value word, present only for policy-carrying types | It reuses the value words of the storage milestone, uses no handle bits, and leaves programs without hooks unchanged. |
| Events are derived on the linked program and not stored in `.nir` | Whether a type has a hook depends on every class in the program, and a library must not need a rebuild when an importer adds a hooked subclass. |
| A compiler temporary is recognized by its `$` name, and no existing symbol is renamed | It changes no `.nir` or image bytes of existing programs, and a missed temporary shows as an extra event. |
| Reading `instance` in a method is not an event | The receiver was read where the call was written; an event per member access would make a class whose getter can yield nil unusable. |
| A captured binding is initialized and read with events | A capture is a binding of the lambda, and bindings have events. |
| Building or binding a whole tuple or enum has no event; projecting a component has one | Copying an aggregate must never validate again what it holds; only a source projection or binding does. |
| The recursion key is kind, policy and object identity, with nil as one identity per policy | It is deterministic and uses no address. It traps exactly the cases that would otherwise not terminate, and is stricter for nil. |
| The active-event stack holds 64 entries | A fixed bound, equal to the inline word limit, that no hand-written program reaches. |
| A hook cannot use the scheduler (`E0544`) | The guard then never has to survive a suspension; the stricter choice until that lifecycle is designed. |
| Hooks are rejected on classes with synchronized methods (`E0541`), on anonymous classes (`E0216`) and in bodyless signatures (`E0546`) | Each would bypass a guard, break structural identity, or lose the policy; rejection is the stricter choice. |
| A clause that returns `new` in a class that is not `#Final` is an error | It is the statically obvious case of a result of the wrong class. |
| Every declaration of a type with a `set` hook needs an initializer, not only static fields | An implicit nil would be an admission the source does not show. |
| The optimizer never removes, merges, hoists or inlines an event, even one whose clause is pure and total | An event is observable to a debugger and a trace; the rule is the stricter one and costs only programs that use hooks. |
| `static scope` is rejected in a generic declaration and takes no tags | A block per specialization would run more than once; tags have no meaning for it yet. |
| `;` after a startup block is an error with a fix | The form has none, and one spelling keeps formatted sources uniform. |
| NeuraIR and NVR take "the next free minor" instead of a number | Other milestones allocate versions at the same time; the format pages record the number when the step lands. |
| The implementation names the versions and identifiers as constants: NeuraIR minor `nir_hooks_minor` = 11, attributes `hook.get` 15, `hook.set` 16, `hook.of` 17 | Identifiers 12 to 14 are claimed by the calls milestone; the numbers are renumbered at merge by changing one constant each. |
| `module<T>` stays a syntax error (`E0202`) | Modules take no type parameters today, so `E0218` for a startup block in a generic module cannot be reached; a generic class gives `E0218`. |
| With a line comment between `static scope` and `{`, the formatter keeps the comment and the brace on the next line | Joining them would move the comment; a line break alone is joined. |
| A global or a local without an initializer stays `E0404` | Both already need an initializer, so `E0545` is reached by instance and static fields only. |
| `E0541` also rejects a `#Synchronized` method in a class that inherits a hook | The note forbids declaring a hook next to a guard; inheriting one would open the same hole, and rejection is the stricter choice. |
| An unfinished clause, `\| get:` with no expression, is `E0215` "a class hook clause needs an expression or a block after ':'" | Case 17 asks for `E0215`; the generic expression error would name the wrong rule. |
| The note for a misplaced hook is added to `E0518` (a clause after a method) and to a getter's type mismatch when the getter is `instance` | Those are the shapes of cases 12 and 13; other accessor errors keep their text. |
| `E0543` is checked after the clause's types, so `return new Other();` is `E0542` | A `new` of another class is a wrong type first. |
| Until step 6, a program with a clause is rejected where an image is produced, with the existing `E0801` (not supported by circuit conversion) | `neura check` and `neura emit-ir` must accept clauses for their tests; nothing unimplemented can run. |
| A hook function of a generic class is copied for each instance of the class by specialization, although it is a static function | Each specialization has its own policy; other statics of a generic class stay shared. |
| An event exists wherever the value's type is policy-carrying, whatever kinds of clause the classes assignable to it have | The converter selects the policy of every policy-carrying admission at the `HookAdmit`; an event with no clause of its kind runs nothing and is still kept in order. |
| `new C(x)` admits `x` to the constructor's parameter, although `Allocate` is in the row of operations without events of their own | The Events table says that passing an argument to a parameter of class type is one setter, and a constructor's parameter is one. |
| `remove_at` yields no element, so `RemoveAt` has no event from source, and `RepeatCollection` is built only for ranges of numbers | The rows stay in the pass for the operations' other uses; tests cover the source rows. |
| The audit of lowering's hidden symbols found every temporary already named with `$`. Three compiler-written places are exempt in `class_hooks.cpp` instead: the bodies of the root class's members (`other` of `equals`), the constructor of a closure layout (its `$capture<N>` parameters and stores, which the `MakeClosure` already admitted), and the initialization of a singleton's instance | None of them is a binding the program writes. |
| The body of an accessor adapter reads and writes its own field's storage without an event | `object.field` is one getter and `object.field = x` one setter, at the call (`HookAdmit` names the field for its previous value). |
| `#Pure` is checked again on the specialized, elaborated program only when the program declares a clause | A program without clauses is unchanged. |
| NVR minor `hooks_minor_version` = 8, state operations 33 (`hook-enter`) and 34 (`hook-leave`) | The next free values on this base; they are renumbered at merge. |
| A third trap kind, `invalid class hook operation` (status 132), for a `hook-leave` with no event of its frame open, a return with one open, and a scheduler exit with any open | The note asks a malformed image that leaves an event open or closes one twice to be rejected or trapped; the loader cannot see balance across blocks, so the machine traps. |
| `class hook recursion` has status 134 (like a failed cast), `class hook nesting limit exceeded` 139 (like the frame depth limit) | Each takes the status of the trap it resembles. |
| A poll may preempt a task inside a hook; its open events stay with its frames | The stack of events is per task, so another task's events never see them; only a scheduler operation inside an event is an error. |
| Tier 3 needs no change of its own: a function program whose block tier 2 declines has a `Leave`, which tier 3's inliner already refuses | The rule "not inlined" holds by construction. |


### Converter and image decisions

- A hidden function for an inherited clause is compiled for each concrete event policy that invokes it. Its body resolves static names in the declaring class. The compiled event carries its concrete class name as an optional constant argument to `hook-enter`, so a stripped image still reports the class on recursion.
- Frame slots commit both words on one exit. Fields, globals and aggregate elements use a consecutive state write in the same NVR minor as hooks. Existing one-word writes and strict reads keep their encoding. A previous-value read of an uninitialized field or global supplies a typed fallback. An ordinary read still traps. A present nil policy is an optional argument to `class-cast`. [NVR 1.8](../runtime/NVR.md#class-hooks-18)
- A setter that returns its previous `instance` can return a sibling that inherits the same clause. The converter checks its exact result class. The incoming `value`, the getter's `instance`, and literal nil are already known to satisfy that check.
- Twenty-two library `equals(other: class)` overrides across twenty files relinquish `#Pure`. A linked application's getter can write observable state when the override reads its argument. User-declared purity contracts are checked after elaboration. [Standard library](../lang/Stdlib.md)
- The hot-read cost fixture checks that repeated reads of the same object invoke its getter once per iteration. At 1,000 and 2,000 reads the compiled program uses 16,052 and 32,052 steps, with 190 peak heap cells at both sizes. The benchmark was removed with class hooks in 0.3.1.
