<!-- Generated from docs/Backend.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Neuron conversion and execution

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

This page describes the implemented back half of the toolchain: `IRtoNeuronConversion`, the NVR writer and loader, and the Neura Virtual Machine. [NVM](NVM) and [NVR](NVR) define the contracts. This page records how the implementation meets them, the decisions it takes where the language is still open, and what the tests establish.

## Pipeline

```text
hello.nra --lower--------+
                         +--> verify --> specialize --> optimize --> convert --> encode --> load (self-check) --> hello.nvr
hello.nir --read_nir-----+

hello.nvr --> load --> bind imports --> Execution
```

`neura build` takes either route into the same function, `backend::build`, so both routes produce identical bytes from identical NeuraIR. Specialization ([generics](#generics)) runs on verified IR and is always applied. `--no-optimize` replaces optimization with a second verification. Before writing the image, the build loads the encoded bytes through the full validating loader, so the converter or writer cannot publish an image that the runtime rejects. The output is written to a temporary file and renamed, so a failed build leaves no output file and an existing one as it was. A device or FIFO at the output path is written into instead, a socket is refused, and each stays what it is. A symbolic link there is replaced, never followed, with one exception on Linux: a link whose own target is `/proc/self/fd/N`, such as `/dev/stdout`, and `/dev/fd/N` name a descriptor that the command already holds, and the output is written into that descriptor at its position.

| Directory | Library | Contents |
| --- | --- | --- |
| `src/neura-ir/nir_format.*` | `neura_compiler` | The `.nir` reader and writer. [NeuraIR file format](NirFormat) specifies the encoding. |
| `src/neura-ir/specialize.*` | `neura_compiler` | Generic specialization. |
| `src/neura-ir/float.*` | `neura_compiler` | Float formats and exact decimal literal conversion. |
| `src/circuit/circuit.*` | `neura_circuit` | Neuron circuits for bits and fixed-width integers. |
| `src/circuit/float_circuit.*`, `float_format.hpp` | `neura_circuit` | Neuron circuits for IEEE floating point in any exponent and fraction width, and the format description they share with the compiler. |
| `src/circuit/block_synth.*` | `neura_circuit` | Block assembly: inputs, checks, pending assignments, exits, and the selector. The converter and the decompiler share it. |
| `src/backend/converter.*` | `neura_compiler` | `IRtoNeuronConversion` and the build pipeline shared by both routes. |
| `src/nvr/` | `neura_nvr` | The image model, the writer, and the validating loader. |
| `src/nvm/` | `neura_nvm` | Execution, graph devices and layered tables, fleets, host services, the console sink, and host traces. |
| `src/gpu/` | `neura_gpu` | Optional Vulkan graph evaluator with a dynamically loaded Vulkan loader. |
| `src/runner/` | `neura_runner` | Shared host setup, trace handling, and run diagnostics. |
| `src/launcher/` | `neura_launcher`, `neura_launcher_static` | CPU launchers and the executable container. |
| `src/lift/` | `neura_lift` | Lifted blocks ([NVM](NVM#execution-tiers)): the typed expressions behind a block's graph, the structural search that finds them, the structural and overflow proofs, and the lowering to native 64-bit operations. Tier 1 of the runtime. |
| `src/decompiler/` | `neura_decompiler` | Assembly, the reconstruction form, and the evidence it reports ([Decompiler](Decompiler)). Lifting itself is in `neura_lift`. |

`neura_circuit` links only `neura_nvr` and `neura_compiler` links it, so the circuit library builds without the rest of the compiler. `neura_lift` links only `neura_circuit`, so a runtime can link it without compiler code; `neura_decompiler` links it. `neura_nvm` links only `neura_nvr`, so a runtime-only distribution needs no compiler code. The `neura` executable links both and provides `neura run`.

## Supported NeuraIR

Conversion lowers an operation only where the language defines its result. Where a result depends on data, such as overflow, the graph checks the operands and takes a trap exit when the result is undefined.

| NeuraIR | Lowering |
| --- | --- |
| `boolean`, `integer` literals | Constant lanes folded into neuron biases, or constant-pool entries when an exit needs the value. |
| `string` literal | A UTF-8 text constant. |
| `nil`, class identity, type tests and casts | A zero reference constant, lane comparison for reference identity, and typed layout checks in NVM. |
| `load`, `store`, `initialize` of locals and parameters | Typed frame slots. Assignments become parallel slot assignments on the block's exits. |
| `load`, `store` of module globals | `ReadGlobal` and `WriteGlobal` state operations. |
| `unary !`, `binary == !=` on `bool` | Graph gadgets. |
| `unary -`, `binary + - * / %` on `int8` to `uint64` | Checked integer circuits with trap exits for overflow, a zero divisor, and `MIN / -1`. |
| `unary ~`, `binary & ^ \| << >>` on integers | Per-lane Boolean circuits and fixed-width shift circuits with a trap exit for out-of-range counts. |
| `float` literals, `unary -`, `binary + - * /` on the four float formats | Float circuits; negation only flips the sign lane. |
| Comparisons on integers, floats, enums, and `bool` | Graph circuits. |
| `convert` | Integer range checks, float rounding, and truncation circuits, with trap exits where [Numbers](Numbers#conversions) specifies them. |
| `length` | `ReadLength`, then a checked narrowing of the `uint64` count to `int32`. |
| `collection_version`, `fail` | `ReadVersion` and a reason-5 `Trap` exit, for for-each loops. |
| `binary +` on `string` | A call to a generated concatenation function. |
| `char` values | One `uint32` word: a literal is its code point, comparisons and the hash are those of `uint32`, `convert` to `uint32` reuses the lanes, and `to_string` calls a generated function (provenance `char to_string`) that writes the scalar's one to four UTF-8 bytes. Lowering emits the check of `uint32` to `char` before the `convert`. |
| `short_circuit` | One graph neuron when the right operand is pure and total. Otherwise the left operand selects a block that evaluates the right operand or a block that skips it. |
| `comparison_chain` | Initialize the hidden subject slot once, then lower the comparisons and lazy connectors using the ordinary comparison and short-circuit rules. |
| `branch`, `loop`, `break`, `continue`, `block`, `return` | Blocks connected by `Continue` exits that the graph selects, and `Return` exits. A loop's latch gets its own block, which `continue` reaches. |
| `call` | A `Call` exit. Module functions are specialized for their module. |
| `virtual_call` on a module | Resolved statically: the most derived implementation in the concrete module, specialized for that module. |
| `virtual_call` on an object | `ReadTag`, then a dispatch block whose graph compares the tag with each instantiated class that can reach the call site. |
| Interface dispatch | The same receiver and tag as class dispatch. Layout links identify interface supertypes. A concrete method wins over a default, and inherited defaults follow the specificity rules. |
| `external_call` to a declared host binding | A versioned `Host` exit whose typed continuations construct the declared success or error variant. |
| Value members, text primitives, and float bit access | Scalar comparisons and hashes use graph circuits. Text uses checked state operations, including the `neura.hash.string` kernel for `string.hash_code()`. Structural aggregates use generated typed functions. Raw float reinterpretation reuses the input lanes. |
| `trap_message` | A reason-3 message trap carrying one text value. |
| `allocate`, `base_initialize` | `AllocateObject`, then a generated constructor function. |
| `field` | `ReadField` and `WriteField` with the field's index in its declaring class's layout. |
| `collection`, `index`, `append`, `remove_at` | `AllocateCollection`, `ReadElement`, `WriteElement`, `AppendElement`, and `RemoveElement`. |
| `destroy` | `ReadTag`, dispatch to a generated destructor for the runtime class, then `FreeObject`. |
| `discard` | Evaluates the operand, including its checks, and drops the value. |
| `task_scope` | A `scope-enter` scheduler exit (its slot receives the scope identity when the scope has a handle), the body, and a `scope-exit` exit where control falls off the end. `return`, `break`, and `continue` inside the body first evaluate their value and then emit the [exit work](#exit-work) of each block they leave, which for a scope is a `scope-exit`. |
| `cleanup`, `pending` | No block of their own: a `cleanup` registers its lists as [exit work](#exit-work) of its block, and `pending` reads or assigns the slots that hold the value a return carries. |
| `yield` | A `WriteField` of its index into the generator's resume field and a `Return` exit of `true`; the block after it is a target of the resume chain at the start of `$resume` ([exit work](#exit-work)). |
| `spawn` | A `spawn` scheduler exit that targets the `$invoke` method of the function value's capture layout and passes that object. Its slot receives the task identity, and is absent for a spawn statement. |
| `scheduler_call` | One scheduler exit whose operation code comes from the call's text (`join`, `scope.cancel`, `channel.send`, `select`, ...), with its operands evaluated left to right and spilled to slots; `channel.open` passes its element type as the target, `parallel.start` the item's `$invoke`, and `select` its default flag. `transfer.check` is checked at compile time and emits nothing. |
| The `poll` flag on `call`, `virtual_call`, call-closure, and `loop` | The poll bit of the call or continue exit that makes the call or takes the back edge, including the call exits of a dispatch block. It adds no block. |

The build stops with a source diagnostic, before any output is written, for:

- Programs without a unique entry implementation from `Std.Program.Entry`.
- A module call that resolves to an interface function without a body.
- Generic specialization that does not terminate ([Polymorphism](Polymorphism#type-arguments-and-specialization)).

## Tasks

An image with tasks is NVR 1.5. The converter marks the image concurrent when it emits a scheduler exit or a poll, and then writes the `TRNS` table: the layouts of transferable classes (`Std.Concurrent` handles, capture layouts, and function signature layouts whose closures are all transferable), and of the tuples and payload enums that cross a boundary boxed ([tuples and enums are words](#tuples-and-enums-are-words)), closed under parents. Task bodies are ordinary functions: a spawned task starts in the `$invoke` method of a generated capture layout, whose fields hold the callee value, receiver, and arguments the parent evaluated. A block that only polls and continues is kept, because the poll is an effect of its exit. Because the poll rides on the exit, the number of polls a task counts follows the language operations and is the same for optimized and unoptimized builds. The runtime part (queues, quantum, limits, statuses 137, 132, and 134) is in [NVR](NVR#scheduler-operations-15) and [Concurrency](Concurrency#10-runtime). The evidence is `backend-concurrency`, which builds every concurrent fixture with the real pipeline, optimized and not, runs it on the NVM, and requires the same host requests, exit status or trap class, and schedule as an independent evaluator extended with the same scheduler, a repeat on a clean state, and the same result for each member of a fleet.

## Exit work

`FunctionCompiler` keeps one stack of the exit work of the blocks it is inside ([the lifetime design](https://github.com/libneura/neura/blob/main/docs/design/Lifetime030.md#exit-order), `src/backend/cleanup_stack.hpp` and `cleanup_stack.inc`). Each lexical block pushes a region entry, which holds the token of the region it allocates in ([Storage](https://github.com/libneura/neura/blob/main/docs/design/Storage030.md)) when it needs one; the body of a `scope` adds a task scope entry above it, so the block enters its region before `scope-enter`; and a `cleanup` statement pushes an entry when it is reached. Every exit emits the work of the entries it leaves, innermost first: falling off the end of a block the entries the block pushed, `break` and `continue` those above the loop's depth, and `return` all of them. A cleanup entry emits its list, its return list on a return; a task scope its `scope-exit`; a region entry its `release-region`. So one block's exit runs its deferred calls and closes, then waits for its tasks, then releases its region, and a deferred call can still read the block's arrays. While a list is emitted the stack holds only the entries below it, so a `return` inside the list leaves the enclosing blocks alone, and the stack is restored for the other paths. Each exit emits the lists again, so the code of a list is repeated once per exit edge. A `return` first moves any array it returns into the caller's region; with a cleanup open it then evaluates its value into fresh slots, which `pending` reads and assigns, and returns them after the work, and otherwise it emits what it emitted before the stack, so an image that uses neither cleanups nor generators keeps its bytes.

A generator's `$resume` starts with a chain of comparisons on its resume index, each with its lift hint, that jumps to the block after each `yield`. A `yield` stores its index, releases the regions of the blocks around it and returns `true`; the block after it enters those regions again into the same token slots, since the chain jumps past the blocks' own `enter-region`.

A generator's `$resume` method carries `generator.resume`, which names the field of its resume index. The converter starts the method with one block that reads the index, then a chain of comparisons with 1 to *n* in ascending order, each branching to the block after that `yield`; an index of 0 falls through to the body. A `yield` writes its index and returns `true`. The state is an ordinary object, so tier 2 and tier 3 see ordinary functions, calls and field operations.

## Generics

Specialization (`src/neura-ir/specialize.cpp`) runs on verified IR in both build routes. Each concrete application of a generic class, interface, enum, function, or method gets one copy, keyed by declaration and canonical arguments. A copy retains its declaration's span and substitutes types in members, fields, interface edges, variant payloads, and bodies. The rewriter remaps variant and member references to their instances. A structural callable becomes a signature layout with an invoke method, and each closure's capture layout implements that method. After specialization the reachable program has concrete types. The verifier rechecks bounds because a `.nir` file reaches the backend without lowering.

## Loops

A post-test loop with a trailing condition uses a private first-iteration flag. Its first trip through the loop head bypasses the condition. The body clears the flag so that fallthrough and `continue` test the condition before another iteration. An unconditional `do` loop uses the existing constant-true loop.

A three-part `for` lowers to a block holding the initializer and a NeuraIR loop whose latch region holds the step. The converter gives the latch its own block: the body's end and every `continue` jump to it, and it jumps to the loop head. A for-each lowers to hidden locals for the collection, its version (for a list), and an `int32` index, and a `while (true)` loop whose body checks the version, compares the index with the length, binds the element, advances the index, and then runs the user's statements. `continue` therefore re-enters the check and the advance, and `break` and `return` leave without them. NVM keeps each list's version and `ReadVersion` reads it. When the for-each source is a range literal, lowering builds no collection and enters no region. With a written step, or 64-bit elements, it emits the bounds, step and length computation of range construction (the same operations and failures), then a loop over an `int32` index that binds the current value, advances the index, and adds the step only while another element remains. With the default step and elements of at most 32 bits, it computes the length as an `int64` difference and converts it to `int32` (the same failure), and loops while the current value is below the stop (`..`), or while a flag set from `current < stop` holds (`..=`), so the value never passes the last element.

## Initialization

The image's entry is a generated start function. It runs each initialization statement in the [documented order](Modules#initialization), writing globals with `WriteGlobal`, then calls `main` with the arguments and maps the `Std.Program.ExitCode` it returns to the process status: one block per payload-free variant compares the tag with that variant's ordinal and returns its fixed status (`Ok` 0, `Failure` 1, then `SeriousFailure` through `FileSizeExceeded`), and `Status(n)` returns `n` after two blocks check `n < 0` and then `n > 255`, each a comparison with one constant, and trap with `invalid argument: exit status` otherwise. Literal initializers stay image constants, so their globals are initialized at load. Under `neura test`, each test gets a start function that runs the same initialization, calls the test, and returns 0. Files that import each other form a cycle that starts once the files it imports from outside have run.

## Semantic decisions

These choices follow the existing contracts where they apply. Where the language leaves a rule open, the backend takes the narrowest choice that agrees with every value a later language decision could define. A program that never reaches an open case does not depend on the choice.

| Area | Language status | Backend behavior |
| --- | --- | --- |
| Integer overflow | [Specified](Numbers) | `+`, `-`, `*`, and unary `-` trap with reason 1 when the exact result is outside the type. Nothing wraps or saturates. |
| Division | Specified | `/` truncates toward zero and `%` takes the dividend's sign. A zero divisor and `MIN / -1` trap with reason 1; `MIN % -1` is 0. |
| Floating point | Specified | IEEE 754 with ties-to-even rounding, subnormals, and no traps. Every NaN result is the canonical quiet NaN. The optimizer does not fold float arithmetic. |
| Conversions | Specified | Checked: out-of-range integer results and float-to-integer conversions of NaN, infinities, and out-of-range values trap with reason 1. |
| Negative index | Bounds error | A signed index is checked for a negative value in the graph, which traps with reason 2 before the value is converted to the `uint64` index of the state operation. NVM reports an index at or beyond the length as a bounds fault. |
| Entry point | [Specified](Modules) | The unique function that implements `Std.Program.Entry.main`. The entry maps `Ok`, `Failure`, and checked `Status(int)` to a process status. The built-in `SysIo` entry is retired. |
| Module receivers | Dispatch by override chain | Static. A module function is converted once for each concrete module through which it is called. Inside it, calls and global accesses on the module receiver resolve in that module's chain. |
| Module globals | Storage is open | One storage location per declared global. An inherited global that is not overridden is the same storage through the base and the derived module. An override has its own storage. The IR reference evaluator uses the same rule. |
| Initialization order | [Specified](Modules#initialization) | Literal initializers become NVR global initializers. Other initializers and top-level statements run in a generated start function, files after their imports and each file in source order. A read before initialization is an NVM fault. Optimization keeps the root form of every global initializer, so `2 * 3` is not folded into a literal that would change when its global is set. |
| Enums | [Specified](Types#enums) | Fieldless enums use `uint32` ordinals. A payload enum is a `uint32` ordinal tag and its payload words, pooled by type, stored inline ([tuples and enums are words](#tuples-and-enums-are-words)). The legacy exit enum uses `int32`. |
| Construction | [Specified](ObjectLifecycle#construction) | The base constructor runs, then this class's field initializers, then the rest of the declared `init`. Fields without an initializer start uninitialized; reading one before a store traps. |
| Destruction | [Specified](ObjectLifecycle#destruction) | Cleanup dispatches on the runtime class and runs each `deinit` from the most derived class toward the bases. Then the object is freed. A later use of the handle traps. |
| Console write failure | [Specified](Stdlib-Design#111-stdio) | `Console.print_line` traps with reason 3 and `console write failed`; `try_print_line` and the other console forms return an `Io` error. |
| Assertions | [Specified](Testing) | A failed `Std.Test` assertion is a message trap (reason 3) whose message the test runner reports. |
| For-each modification | [Specified](CoreLanguage#loops) | A changed list version traps with reason 5 at the `for` statement. |
| Short-circuit operands | Specified | The right operand is speculated in the graph only when the optimizer's `pure_and_total` predicate holds: it cannot fail, change state, or request an effect. Otherwise it gets a block of its own, reached only when the left operand does not decide the result. |

## Circuits

A graph value is a vector of bit lanes, least significant first, with two's-complement encoding for signed integers. During construction a signal is an affine combination of wires, `c + Σ wᵢ·xᵢ`. Linear combinations cost no neurons; only the ReLU and identity neurons that consume them are stored. Every gadget takes inputs known to be 0 or 1 and uses at most two neurons:

| Gadget | Neurons | Construction |
| --- | --- | --- |
| `a ∧ b` | 1 | `relu(a + b - 1)` |
| `a ∨ b` | 1 | `1 - relu(1 - a - b)` |
| `¬a`, `a ⊕ b` | 0, 1 | `1 - a`; `a + b - 2·(a ∧ b)` |
| `s ? x : y` | 2 | `(s ∧ x) + (¬s ∧ y)` |
| `[v ≥ k]` for integer `v` | 2 | `relu(v - k + 1) - relu(v - k)` |
| all, any of n bits | 1 | `relu(Σ - n + 1)`, `1 - relu(1 - Σ)` |

Constant lanes fold through every gadget, so `x + 1` and `x == 42` need no neurons for their constant operand. Every wire holds 0 or 1, except a multiplier's column sums, which stay below 128 for 64-bit operands. In the 64-bit circuits, weights and biases are at most 64 in magnitude and a neuron reads at most 128 wires. Every weighted sum is therefore below 2²⁰, far inside the checked signed 64-bit range of graph profile 1, whatever the inputs. The circuit tests also confirm that no neuron overflows on any input they evaluate.

Arithmetic uses these gadgets:

- Addition and subtraction use a ripple-carry adder: two ReLU neurons per bit for the carry, plus an identity neuron when the sum bit's terms are compacted. Signed overflow is `carry into the top bit ⊕ carry out`. Unsigned overflow is the carry out, or the borrow for subtraction.
- `a < b` is the borrow of `a - b`. It needs the carry chain only, with the sign bits inverted for signed order. Equality uses one neuron per bit pair plus one conjunction.
- Multiplication sums partial products by column. One identity neuron sums each column, and thresholds split the sum into the result bit and an integer carry. Overflow is any partial product at or above the type's width, or a carry out of the top column. Signed multiplication multiplies magnitudes and checks the result against `2^(w-1) - 1`, or against `2^(w-1)` for a negative result.
- Division uses restoring division, one quotient bit per column; the remainder comes out of the same circuit. Signed division divides magnitudes and applies the result's sign; the remainder takes the dividend's sign.
- Integer conversions extend or truncate lanes and check that every dropped lane equals the sign the target needs.
- Integer shifts use one mux stage per power of two below the word width. The left shift fills with zeros, and the right shift fills with zeros or the sign bit. Any set lane above the count lanes used by the stages selects a reason-1 trap.

Float circuits (`src/circuit/float_circuit.cpp`) are written once for any exponent and fraction width and instantiated for the four formats. An operand is unpacked into sign, exponent, and significand with an explicit leading bit, and flags for NaN, infinity, and zero. Addition aligns the smaller operand with a barrel shifter that keeps a sticky bit, adds or subtracts with three extra lanes (guard, round, sticky), and normalizes. Multiplication forms the full product of the significands with the column multiplier. Division normalizes both significands and runs restoring division for `fraction + 3` quotient bits, with the remainder as sticky. Every operation and conversion ends in one shared round-and-pack step: a leading-zero normalization limited by the exponent, a right shift into the subnormal range, round to nearest even, and overflow to infinity. Special cases select the canonical NaN, an infinity, or a signed zero last.

Measured cost of one signed operation on two variable operands, in neurons and edges:

| Operation | int8 | int32 | int64 |
| --- | --- | --- | --- |
| `a + b`, `a - b` | 25 / 109 | 97 / 445 | 193 / 893 |
| `a * b` | 174 / 635 | 1,226 / 4,791 | 3,610 / 14,087 |
| `a / b` | 376 / 1,522 | 5,344 / 22,954 | 20,928 / 90,954 |
| `a < b` | 17 / 58 | 65 / 250 | 129 / 506 |
| `a == b` | 10 / 40 | 34 / 160 | 66 / 320 |

Float operations on two variable operands, in neurons and edges:

| Operation | float16 | bfloat16 | float32 | float64 |
| --- | --- | --- | --- | --- |
| `a + b` | 755 / 2,595 | 732 / 2,598 | 1,536 / 5,330 | 3,287 / 11,293 |
| `a * b` | 958 / 3,161 | 731 / 2,440 | 2,558 / 8,838 | 7,591 / 26,945 |
| `a / b` | 1,455 / 5,846 | 1,124 / 4,384 | 4,689 / 20,403 | 17,994 / 83,128 |
| `a < b` | 78 / 295 | 78 / 301 | 142 / 589 | 270 / 1,171 |
| `a == b` | 31 / 136 | 31 / 142 | 47 / 254 | 79 / 484 |
| `int32 as` the format | 857 / 2,583 | 832 / 2,589 | 880 / 2,710 | 1,200 / 3,547 |
| the format `as int32` | 314 / 1,191 | 301 / 1,212 | 493 / 2,108 | 898 / 3,429 |

Signed `%` costs about as much as `/`: 363 / 1,490 neurons and edges for `int8`, 5,307 / 22,874 for `int32`, and 20,859 / 90,810 for `int64`.

Integer `*`, `/`, and `%` and float arithmetic between two variables get a block of their own whose graph reads only the two operands. Every site with the same operation and type then shares one graph record. Graphs are deduplicated by content in general. An operand computed in the graph before such an operation is first assigned to a temporary slot, because the isolated operation ends the block. [`docs/Project.md`](Project#example-from-source-to-circuit) gives `left && right` on two Boolean parameters as an example. It converts to a block whose graph is that single neuron, `relu(left + right - 1)`, and the conversion tests check the neuron and its truth table.

## Blocks, frames, and exits

A block's graph computes every pure operation of a straight-line region, the selector, and its checks. The block ends at the first effect, call, state operation, or control-flow decision. Statements record slot assignments as pending and do not write them. Every non-trap exit commits them in parallel, so a later read in the same block uses the computed lanes, and a swap through a temporary is correct. A graph value that must outlive its block is assigned to a temporary slot by that block's exits. So is the value of a variable that waits while a later operand is evaluated, when that operand stores to the variable, as `f(v, g(v++))` does: the exits of the block commit the new `v`, and `f` receives the value it had.

A block that evaluates nothing and only continues to another block, such as the header of `while (true)` or the join after an `if`, would cost a step and do no work. After every function is converted, exits that resume at such a block resume at the end of its chain instead, and the bypassed blocks are dropped with the other unreachable blocks; a chain that cycles, such as an empty endless loop, is kept. This removed 2 to 16 percent of the steps of the standard library benchmarks (`tests/benchmarks`).

Checks are kept in evaluation order. The first failing check selects a trap exit with its reason, and each normal exit's indicator also requires that no check failed. The selector is the sum of the indicators of the exits whose index has that bit set, so exactly one exit is selected and every selector lane is 0 or 1.

Each source-map entry gives a block's first failing check, else the operation that ends it, else its first statement. A trap diagnostic therefore points at the expression that failed. Paths of program files are relative to the deepest directory that contains every program file (a module generated for a C import is labeled `<c-import>/` and its file name, such as `<c-import>/stdlib.h.Stdlib.nra`, never its header's directories), and standard library files are labeled by their path below the library root (`std/core/optional.nra`), so images carry no build-machine directories. Labels of generated C-import modules are not unique when two imported headers share a base name and module name. `--no-source-map` omits the optional `SMAP` section without changing any other byte.

Classes become layouts whose inherited fields form a prefix. A method takes its receiver as parameter 0, typed with its declaring class. A dispatch block passes the receiver handle through 64 graph lanes, so each `Call` exit can pass it at the parameter type of its target. NVM checks the handle against that type when it decodes the lanes, which serves as a checked downcast. Dispatch targets are computed after every reachable function is converted, from the classes the program actually allocates. A tag that matches none of them selects a trap with reason 4.

## Tuples and enums are words

A tuple is not an object. IRtoNeuronConversion stores a tuple-typed NeuraIR value as its **value words**: its elements' words in order, a nested tuple flattened in place, each word one NVR value of a type the collector and every tier already know (`(int, (bool, string))` is the three words `int32`, `bool` and `text`). Nothing is allocated for a tuple, and copying one copies words: it calls nothing, and a reference word keeps the identity of the object it names ([design](https://github.com/libneura/neura/blob/main/docs/design/Storage030.md#inline-tuples-and-payload-enums)).

| Position | Representation |
| --- | --- |
| Frame slot: local, parameter, temporary | One slot for each word, consecutive; a parameter that is a tuple is that many parameters. A deferred `last` tuple local is that many uninitialized slots, so reading any word before the first store traps as before. |
| Construction and projection | `(a, b)` evaluates its elements left to right and keeps their words; `t[i]` selects the words of element `i`. Over a local it is a slot read with no step, and over a field, element or global it reads only the words it needs. An effect in a base is still evaluated once, in order. |
| Result | NVR 1.7 result words ([multi-word results](NVR#multi-word-results-17)): the first word is `result_type` and the rest are `more_results`; a call writes them to consecutive slots, and every override and `$invoke` of a signature returns the same words. |
| Class field, module global, closure capture | One field or global for each word, consecutive. A capture is a field of the closure's layout, so a closure that captures a tuple copies its words. |
| Array or list element | A tuple of two or more words is an aggregate element ([aggregate elements](NVR#aggregate-elements-17)): its words are stored inline, one operation (`read-component`, `write-component`) reaches one word, and `allocate-collection`, `repeat-collection`, `append-element` and `remove-element` take all of an element's words. A tuple of one word is that word. `length` counts elements. |
| Payload enum | Its words, below: a tuple payload is flattened among them, and a payload enum holds another's words, not a reference to it. |
| Value members | `equals`, `hash_code` and `to_string` of a tuple are functions of its words that recurse over the tuple's element types, so a nested tuple keeps its text and its hash seeding and each float word is normalized as before. Their results are those of the boxed tuple. |
| Variadic arguments | A tuple packed into an untyped `...` becomes its text (`to_string`), as before; an element of a typed `...` of tuples is an element like any other. |

An `any` uses four consecutive words. They hold its fixed `uint32` tag, its `uint64` scalar encoding, a text handle and a root-class reference. Packing clears each inactive reference, keeps the live handle of an active string or object, and allocates no wrapper. Optional `NAME` metadata gives the tag the suffix `.$any.tag` so a debugger can distinguish the carrier from ordinary fields. Execution uses the typed words in mapped and stripped images. These words count toward the same 64-word inline limit as tuple and enum words. [Matching representation](https://github.com/libneura/neura/blob/main/docs/design/Matching030.md#representation)

The value members of a payload enum use its tag and the active variant’s typed word positions. Equality first compares the tags, then stops at the first unequal payload. Hashing starts at ordinal plus one. Text emits the variant name and its payloads in declaration order. Source and NeuraIR supply named-field labels to the converter, which emits them as text constants. Stripped images produce the same text. [Records](https://github.com/libneura/neura/blob/main/docs/design/Records030.md#value-members)

**A payload enum is words too.** Its first word is a `uint32` tag, the variant's ordinal. Its payload words follow, pooled by NVR type: each type the variants use, in the order they first use it, gets as many words as the variant that needs the most words of that type, and each variant uses the first words of each type in its payload order, after flattening a payload that is a tuple or an enum. `Optional<int>` is two words, the tag and an `int32`. `Std.Core.Error` is seven: the tag, a `uint32` for the kind of `Io` and of `Parse`, two `text` words that `Io` uses for its message and path and every other variant for its message, an `int32` offset, the `ErrorDetail` of `Custom` and the `ErrorLink` of `Context`. `Result<int>` is eight, because `Ok`'s `int32` and `Err`'s offset share a word. An array or list whose element is an inline value of two or more words is pooled by its element type rather than by its NVR type, because that element's aggregate can hold a collection of itself, as the regular expression parser's `Node` holds `List<Node>`. A word that the variant does not use holds zero, nil, the empty text (a text word always names a live entry), or the nil collection, an array or list constant with no payload that NVR 1.7 allows for this ([NVR](NVR#types-constants-and-storage)). A fieldless enum stays one `uint32` word. The layout is `ValueLayouts` (`src/neura-ir/value_layout.cpp`), which the limit check and the converter share. Optional `NAME` metadata names the tag word of an instance of the library's `Optional` (decided by the compiler's record of that enum's instances, never by a name) `.$optional.tag`, with the payload words `.Some.0` under the value's name, so a debugger shows `T?` as one value; a user enum, whatever its name or variants, keeps `.tag`. A one-word `C?` is the reference itself and has no marker.

| Operation | Representation |
| --- | --- |
| Construction | `E.V(a, b)` evaluates its payloads in written order, even when named payloads are reordered, and gives the tag and each payload's words at their positions, and zero, nil, empty text or the nil collection elsewhere. Nothing is allocated, except a box for each recursive payload (below). |
| `match` | A match evaluates its subject once into a local, as before, so a subject in a field, element or global is read whole, one state exit for each word. The tag is then the local's first word and a payload binding its words, slot reads with no step. |
| Everywhere else | As a tuple, in the table above: slots, parameters, results, fields, globals, captures, aggregate elements, nested in tuples and enums, and boxed at the one-word boundaries below. |
| Value members | A payload enum has none, as before ([Types](Types#enums)). |

**A class reference is one word.** The converter emits no class hook operations and no policy word: class hooks were removed in 0.3.1 ([Types](Types#class-hooks)). An image built by 0.3.0 that holds them still runs, and a debugger reads its two-word references as before ([NVR](NVR#class-hooks-18)).

**The words have names.** With a source map, the converter's `NAME` section names a tuple's words `name.0`, `name.1.0`, and so on, and an enum's `name.tag` and `name.Variant.0`, where a pooled word lists every payload that uses it: the `int32` word of a `Result<int>` named `r` is `r.Ok.0|Err.0.Parse.1|Encoding.0`, `Ok`'s value and the offset of the error's `Parse` and `Encoding` variants. The debugger shows these names, and a boxed enum's layout is named after the enum, with the same names for its fields.

**A recursive payload is boxed.** After specialization, `recursive_payloads` (`src/neura-ir/containment.cpp`) names every payload whose type holds its own enum by value, directly or through tuples and other enums: exactly the payloads that start an edge inside their enum's strongly connected group of the containment graph. Boxing all of them and no other leaves no cycle, and the set depends only on the graph, not on symbol order, so a program built from source and one built from `.nir` modules get the same layouts. `ValueLayouts` stores such a payload as one box word, pooled with the boxes of the same payload type, so `Sum((E, E))` and `Product((E, E))` share one. The box is an object whose layout has one field for each value word of the payload type: for an enum payload, the enum's box layout of the table below, and for a tuple payload, a flat layout of the tuple's words, named after the tuple. Construction evaluates the payloads in written order, then allocates each box in payload declaration order and writes its fields, with every word waiting in a slot; a projection reads the box word and then only the fields it needs, and the value members `equals`, `hash_code` and `to_string` read the box's fields where they would read the inline words. A word that the variant does not use is nil. No other operation writes a box, so copies share boxes without any observable aliasing. A box is an ordinary heap allocation, charged as every allocation is, and its layout is in `TRNS` when the payload type is transferable. A program without a recursive enum gets the layouts and the image it got before 0.3.1. `E0448` is no longer reported; the layout code treats a cycle that boxing left as an internal error. The storage check treats a boxed payload as a heap field, so an array in one is [E0451](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0451.md) at the construction.

**A tuple or enum has at most 64 value words.** A shape of more is [E0449](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0449.md), which names the shape and its size. `check_inline_limit` (`src/neura-ir/inline_limit.cpp`) reports it on the specialized IR before optimization, so each instance of a generic type is checked on its own, and the converter reports it again for any tuple it meets, for conversion routes that do not run the check. The limit is the largest aggregate NVR 1.7 allows.

**One-word boundaries keep the boxed tuple.** Where the runtime carries one word, the compiler boxes a tuple into its heap layout (one field for each element, a nested tuple or enum a box of its own) before the operation and unboxes it after. A payload enum's box has one field for each of its words. The box is an ordinary heap allocation, charged as every allocation is, and the layouts of these boxes are the tuple and enum layouts of the `TRNS` table. No host call, callback or kernel takes or returns an enum, so an enum is boxed only at the scheduler's boundaries: a task's result, a channel message, a select's send and join arms, a guard's state and a parallel item.

| Boundary | What is boxed |
| --- | --- |
| Spawn | The task's result: a spawned `$invoke` that returns a tuple is called through a *boundary function* that calls it and returns the box, because a task or a callback cannot return several words. The spawn argument is the closure object, whose captures are fields. |
| Join, `take`, guard enter | The result is the box, unboxed after the operation. |
| Channel send, `try_send`, select send arm; guard open | The value is boxed first. A channel's element type is the boxed tuple. |
| Parallel item | The same boundary function boxes the item's result. `parallel.finish` yields an array of boxes, which a compiler-generated function copies into the aggregate array the program uses. |
| Host call | A tuple argument is boxed, and a tuple payload of the result is unboxed into the fields of the result enum. |
| Host callback | A function that takes or returns a tuple is called through a boundary function that unboxes its parameters and boxes its result. |
| Kernel | The outcome tuple a kernel returns is the box the runtime allocates, unboxed after the call. |
| `string.from_utf8` | The pair of validity and text is the object the runtime allocates, unboxed after the call. |

No source construct creates an object constant of a tuple type (a constant initializer is a literal), so a tuple has no constant boundary. A collection of tuples cannot be an argument or a result of a host call; the compiler does not convert it, and no standard library binding has one.

Images that use a tuple or a payload enum change. A function that returns one, or a program with an array of them, makes the image NVR 1.7. Every program's `main` returns `Std.Program.ExitCode`, whose `Status(int)` makes it a payload enum of two words, so every program image is NVR 1.7; the start function reads the status from those words instead of from an object. An image of NVR 1.6 or earlier still runs as before. Tiers 2 and 3 run several-word returns and calls and component reads and writes themselves ([execution tiers](NVM#execution-tiers)). Steps and `peak_heap_cells` of a program that uses tuples drop where a tuple used to be allocated and was only passed or read, and rise where a whole tuple is read from a field, global or element, which now costs one state exit for each word; boxing at a boundary costs an allocation and a read for each field.

## Region-backed values

Conversion receives checked, specialized storage facts. A lexical block that creates arrays, local borrow boxes, or nonescaping closure environments enters an NVR region. Its exits release the region after any task-scope join. Functions that return owned array words receive a destination region token in an extra frame slot, and the converter emits a move before releasing the callee's regions.

A primitive borrow of an object field uses a box with a reference to the containing object. The converter checks the owner's liveness before each access through the box. Local and static boxes carry a nil owner and use their storage region's lifetime. The collector follows the stored owner handle from a live box. A record borrow of an array or list element or of a record's component is a box in the caller's region that holds a view instead of the record: the collection and the index (and a list's version, taken at the borrow), or the box of the record that holds the component and the component's path. A mode word in each record box selects the view; every access through an `&R` parameter or a `mut` receiver of such a record reads it, and an access through a list's view compares the version first and fails with trap reason 5 when it changed. Reference materialization expands these accesses into ordinary field, element, version and fail operations, so no tier has a borrow-specific path.

A noncapturing callable uses a fieldless static object constant. Explicit `new func` and `new bound` use ordinary heap objects. All environments share the ordinary virtual dispatch interface.

## Format decisions

Each of these decisions holds in both the writer and the loader and is recorded in [NVR](NVR) where it changes or narrows the format text:

- **`ConstructText` input.** It accepts an array or a list of `uint8`. `AllocateCollection` takes its elements as exit arguments, so an array always has a length fixed at compile time. A list is the only way to build text whose length is known only at run time, which string concatenation needs.
- **Section order.** Sections are ordered by bytewise tag order: `CONS FUNC GLOB GRPH IMPT LAYO META SMAP TYPE`. The table in NVR lists `TYPE` before `SMAP`, but the text requires ascending order, and ascending order wins.
- **Section tags and flags.** Tags must be printable ASCII. A known section must carry exactly its documented required flag; a mismatch is a malformed image.
- **Result slots.** The rule for results applies to every exit with a result: calls, state operations, and both host continuations. A void result requires an absent slot, and any other result requires a slot of a compatible type. A discarded result still gets a temporary slot.
- **References in lanes.** A reference decoded from lanes must name a live handle whose runtime type is compatible with the descriptor type. Otherwise the run traps.
- **Handle order.** Handles are assigned to text and bytes constants in table order, then to each launch argument's text in order, then to the argument array, then to allocations in execution order.
- **Graph inputs.** A constant can supply graph inputs. A text constant supplies its 64-bit handle.
- **Minimal versions.** The writer emits NVR 1.0 unless the image uses a 1.1 feature: a float type, `ReadVersion`, or trap reason 5. Images of programs that use none of them are 1.0.
- **Optional sections.** The loader keeps unknown optional sections as raw bytes and the writer writes them back in tag order, so decoding and re-encoding any valid image reproduces its bytes. With the source map, the compiler writes the optional `NAME` section for tools.
- **Lift hints.** While it builds a block, the converter records the typed operation each graph value computes over the block's inputs: every arithmetic, bitwise, shift, comparison, Boolean, conversion, float, and index operation it converts, in the order it builds them, and the condition of a branch or short-circuit exit. It records the same for the operations it adds itself: the checked narrowing of a length to `int32`; in the functions it generates for concatenation and value members, the index tests and unchecked advances of their loops, the length and element equality tests, the value hash of a Boolean, integer, or float element or value, and each hash step `(h << 5) -~ h +~ v`; and the nil tests before a value member is dispatched on an object. A block whose values and condition are all described, and whose regeneration from the recorded form reproduces the emitted block and graph, gets an entry in the optional `LIFT` section ([NVR](NVR#lift-hints)); dispatch blocks record the layouts each call exit is taken for. For a float's `equals`, regeneration canonicalizes both NaNs before comparing the bits. The lifted code compares the bits directly and also accepts two NaNs of any sign or payload. A block with an undescribed operation can still be lifted by search. The section is 0.2% to 4% of the benchmark images (`tests/benchmarks`, `tests/bench-wall`), raises no format version, and `--no-lift-hints` omits it without changing any other byte. The runtime never trusts it ([Execution tiers](NVM#execution-tiers)).

The loader validates every rule in NVR's "Writer and loader requirements" before execution. Each count is bounded by the bytes that remain, using the smallest encoding of one element, and by `LoadLimits`, before storage is reserved.

## Running an image

`neura run image.nvr -- args...` loads the image, binds `neura.console.write_line` to standard output and the test assertions to services that record failures, and runs it. The process status is the entry function's `int32` result; POSIX keeps its low 8 bits. A trap prints a diagnostic and exits with the status `nvm::exit_status` assigns its class: 136 for arithmetic, 139 for bounds, uninitialized reads, nil, and frame depth, 134 for message traps, iteration changes, and failed casts, 132 for invalid dispatch and malformed graphs, 137 for heap and handle exhaustion, and 152 for the step limit. A load, bind, or usage error exits with status 1. `--max-steps`, `--max-frames`, and `--max-heap-cells` set run limits. The defaults are 100,000,000 steps, 10,000 frames, and 2²⁶ heap cells. A heap cell is one heap entry, object field, collection element, or text byte.

The embedding API is `nvm::Execution`. `advance()` runs until the run completes, traps, or issues a host request. `complete()` supplies the response to a pending request, so a host can suspend the run between them. `nvm::run` drives a run with bound services synchronously. `nvm::bind` matches imports to an `nvm::HostRegistry` by name, version, and signature. Console output goes through an injectable `nvm::ConsoleSink`. `nvm::StringSink` captures exact bytes and can be given a capacity to simulate a failed or partial write. Traps report a kind, such as a program trap with its reason, a bounds fault, an invalid handle, or a limit, along with the function and block, and the source location when the image has a source map.

The NVM library defaults to the reference evaluator. `nvm::Execution`, `nvm::run`, `nvm::record`, `nvm::replay`, and `nvm::Fleet` use a graph device only when the caller supplies one. Declined jobs use the reference evaluator. With no usable device, CLI auto and always modes fall back to the reference evaluator without a diagnostic unless `--require-gpu` is set. In that case startup fails before entry. `nvm::Fleet` advances independent executions of one validated image and offers each round as a batch to an optional device. `nvm::run_fleet` drives host requests and callbacks in member order. `neura run --each` takes argument lists from a file. The CLI supports automatic placement, an explicit Vulkan mode, and CPU-only evaluation. Its `--stats` report includes placement and fallback information. [NVM fleets](NVM#fleets) [Tooling](Tooling#run-an-image-over-argument-lists)

A packaged executable starts the CPU runner with its recorded limits and capabilities. The default launcher provides native interop under its recorded capability. The static launcher supplies Unsupported for those imports, and the packager rejects images that use them. [Native executables](Standalone)

## Tests and the limits of the evidence

The [release checklist](Release) maps each feature to its tests and states which checks are exhaustive, sampled, or structural. In summary:

| CTest | Evidence |
| --- | --- |
| `backend-circuits` | Integer circuits, including `%` and conversions between every pair of formats, are evaluated by NVM's checked graph evaluator: exhaustively over 8-bit operands (and every 8- and 16-bit source value for conversions), on boundary and pseudo-random operands for wider types. |
| `backend-floats` | Float circuits against two independent references: exhaustively over every pair of the 6- and 8-lane formats e3m2 and e4m3 against a brute-force exact rational reference and a hardware double reference; exhaustively over every float16 and bfloat16 value for negation, conversions to and from wider formats and integers; on special and pseudo-random operands for float16, bfloat16, float32, and float64 arithmetic and comparisons against hardware float and double; literal conversion against `strtod` and `strtof`. |
| `backend-format` | Hand-assembled 1.0 and 1.1 images decode to their models and the writer reproduces their bytes; malformed images, version mismatches, and 1.1 features in 1.0 images are rejected. |
| `backend-vm` | Execution semantics of NVM. |
| `backend-layered` | Packed graph tables, exact CPU model evaluation over the integer circuit domains, and traps and results across the image corpus. |
| `backend-fleet` | Step transitions and member-order equivalence across the image corpus, fleet state and limits, and all 65,536 pairs for one 8-bit function. |
| `backend-each` | Argument-list parsing, CLI diagnostics, and serial output, statistics, and status. |
| `backend-placement` | Cost model fits, deterministic gate accounting, placement, timing correction, and fleet equivalence with fixed models. |
| `gpu-device` | Vulkan graph outputs over the integer circuit domains, mixed and split batches, buffer growth, and calibration. |
| `gpu-cli` | CPU and Vulkan runs, tests, fleets, and trace replay compared through the CLI. |
| `backend-concurrency` | The scope fixtures (scopes, `spawn`, `join`, `is_finished`) from source to the NVM against an independent evaluator with the same scheduler: effects, status, and schedule, optimized and not, under several quanta and task limits; repeated runs; fleets; hand-assembled task images and their rejection. Channels, cancellation, timers, guards, overlapping host requests, and concurrent record and replay are tested on the NVM directly. `concurrency-frontend`, `concurrency-programs`, `concurrency-io`, `concurrency-schedules`, and `concurrency-parallel` check the source forms, the build routes, host I/O on the loopback interface, the test modes, and the parallel map through the CLI. |
| `backend-nir-1` to `backend-nir-12` | `.nir` round trips, deterministic encoding, both build routes give identical images, corrupt files are rejected. |
| `backend-boundary` | Every member of the public standard library that gives a program a value of a library-internal type (a field, result, variant payload, inherited member or callback argument), or takes one back that a program can hold, is on the test's list with its reason; a fixture module checks that each kind is found. |
| `backend-conversion` | Compiled functions against the IR reference evaluator: integer, structure, and float fixtures, exhaustively over 8-bit domains where the parameters allow and on sampled float operands; whole-program stdout and initialization order against the evaluator. |
| `backend-generics` | Instance caching, determinism, the specialization limits, and specialized functions against the evaluator exhaustively over 8-bit inputs. |
| `backend-cli` | End-to-end builds and runs, reproducibility, isolated execution, every runnable example and driver, trap programs, unsupported builds, the test runner, and option errors. |
| `backend-install` | The installed toolchain builds and runs Hello World from a directory without sources. |
| `native-build`, `native-run`, `native-container` | Byte-preserving packaging, differential execution, and malformed container rejection. |
| `native-policy`, `native-replay` | Recorded grants and limits, environment overrides, sealing, and cross-runner traces. |
| `native-install`, `native-c-import` | Relocated launchers, static execution in a root with only the executable and procfs, and C-import target checks. |
| `decompiler-*` | See [Decompiler](Decompiler#evidence). |
| `lift-proof` | The structural proof accepts a regenerated block and rejects a graph with one weight or bias changed, forged hints (another operation, an unchecked addition, a missing input, operands of different widths, a missing value), and every one-weight edit of the recognized blocks of a compiled program. |
| `lift-overflow` | The interval proof on constructed graphs: a bias, a product, and a running partial sum that overflow are rejected, and a sum reaching the maximum is accepted. The 0/1 lane arguments: exclusive equality tests, trap indicators, and a ripple-carry sum lane are proven bits, and overlapping or independent indicators are not. |
| `lift-execute` | Each operation of the lift vocabulary, built as the converter builds it, lowered and compared with the reference evaluator lane by lane: every input for operands of up to 16 lanes (all 8-bit integer operations), otherwise boundary values crossed and seeded random values. Operations that must not lower (16-bit float arithmetic, conversions to 16-bit formats) are refused. Shared forms whose schedule holds checks of two reasons, or operations whose value is discarded, take the reference's exit. |
| `lift-corpus` | Every block of the example, backend, benchmark, and twelve standard library programs that lifts is compared with the reference on the same kinds of inputs, and each benchmark runs with a device that compares every executed lifted block with the reference. Prints coverage by blocks and by executed steps, and the rejection reasons. |

These are observed agreements over the stated domains; the exhaustive checks are exhaustive only over the stated domains, and nothing here is a proof beyond them. The IR evaluator models objects, collections, floats, and initialization independently of the converter, but it shares the language rules as written in these pages, so a misreading common to both would not be caught. MSVC builds have not been verified.

## Example status

[Feature status](Status#examples) lists every example. All runnable examples run, and every library example has a driver in `tests/backend/examples/` that builds and runs it.
