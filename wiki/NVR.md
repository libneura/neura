<!-- Generated from docs/runtime/NVR.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Neura Virtual Runtime image format

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

An NVR image is a binary executable for the [Neura Virtual Machine](NVM). The file extension is `.nvr`. The image is the output of `IRtoNeuronConversion` and serialization. Its executable records contain everything needed to evaluate the compiled program with a compatible NVM and its declared host services.

## Released versions

Neura 0.3.0 released NVR 1.0 through 1.9. Neura 0.3.1 added the versions 1.10 through 1.18 one feature at a time and released only 1.18. The definitions of 1.10 through 1.17 changed while 0.3.1 was developed, and only its development builds wrote images of them, so two images of the same intermediate version need not mean the same thing.

- A writer emits the lowest minor version that can represent the image when that version is 1.9 or earlier. It writes 1.18 for features of 1.10 through 1.18, 1.19 for function step limits, 1.20 for a scope step budget and 1.21 for a number in a text concatenation. It never writes 1.10 through 1.17. An image that needs nothing after 1.9 keeps the version and the bytes it had. The assembler's `nvr 1.N` line declares the lowest version the image is written as, so a listing that declares 1.10 through 1.17 is written as 1.18, and one with class hooks is refused.
- The loader accepts 1.0 through 1.9 and 1.18 through 1.21. It refuses an image of 1.10 through 1.17 at its header, before it reads anything else: `header: format version 1.12 was written by a development build of Neura 0.3.1 and is not supported; rebuild the image from source`. An image newer than 1.21 is refused with `header: format version 1.22 is not supported; this loader accepts 1.0 through 1.9, 1.18 through 1.21`. Every tool that reads an image loads it this way: `neura run`, `verify`, `inspect`, `disassemble`, `decompile`, the debugger, `neura build --native`, the server host and its workers, and the browser runtime.
- An image of 1.0 through 1.9 runs as 0.3.0 ran it, class hooks of 1.8 and 1.9 included. The sections [Version 1.10](#version-110) through [Version 1.17](#version-117) define parts of 1.18; none of them was released as a version of its own. Where a rule says that an image needs one of those versions, the image is written as 1.18, and a check such as "requires NVR 1.14" refuses the feature in an image of a released version before it.

## Encoding and compatibility

Version 1 uses fixed-width little-endian integers. Signed integers use two's-complement encoding. There is no implicit padding. `u8`, `u16`, `u32`, and `u64` denote unsigned integers of those widths. `i64` denotes a signed 64-bit integer. A `vector<T>` is a `u32` element count followed by that many consecutive records. `text` is a byte vector containing valid UTF-8. `bytes` is a byte vector with arbitrary contents. Record fields appear in the order listed.

A reference into a table is its zero-based `u32` index. `0xffffffff` marks absence only in fields declared optional. Graph wires, blocks, exits, fields, and frame slots have their own local index spaces. Table and local counts must leave the reserved index available. The format version governs binary encoding. The graph profile governs evaluation semantics. Host service versions govern the contracts for external operations. These version axes are independent.

### File header

| Field | Type | Value |
| --- | --- | --- |
| Magic | 4 bytes | ASCII `NEUR` |
| Major | u16 | 1 |
| Minor | u16 | 0 through 9, 18 or 19 ([Released versions](#released-versions)) |
| Graph profile | u32 | 1 for checked integer identity and ReLU graphs |
| Section count | u32 | Number of directory records |
| File size | u64 | Total size in bytes, including the header and directory |

The section directory immediately follows the header. Each directory record is `tag[4], flags:u32, offset:u64, size:u64`. Tags use four printable ASCII characters and compare bytewise. Offsets are absolute byte offsets. Bit zero of flags means the section is required for execution. Other flag bits are reserved and zero in version 1.0. Sections follow the directory in ascending tag order, without gaps or overlaps. The directory uses the same order and contains each tag at most once.

### Versions 1.0 through 1.9

Minor version 1 adds float and bfloat type kinds (tags 9 and 10), the read-version state operation (code 14), and trap reason 5. Minor version 2 adds an interface vector to each layout record, a nil object constant, a message-trap exit, and state operations 15 through 22. Minor version 3 adds the repeated collection allocation state operation (code 23). Minor version 4 adds the `CALB` callback table and the `NATV` embedded native library. Minor version 5 adds scheduler exits, polls, and the `TRNS` transferable-layout table. Minor version 6 adds the kernel state operation (code 24) and the `KERN` kernel table ([Kernels](#kernels-16)). Minor version 7 adds multi-word function results (a list of further result word types in every function record, and the return and call rules in [Multi-word results](#multi-word-results-17)) aggregate elements (the type kind 11 and the state operations 25 and 26, [Aggregate elements](#aggregate-elements-17)), storage regions (the state operations 27 through 32, [Storage regions](#storage-regions-17)), and the nil collection constant ([Types, constants, and storage](#types-constants-and-storage)). Minor version 8 adds the class hook operations 33 and 34 ([Class hooks](#class-hooks-18)). Minor version 9 adds the text concatenation operation 35 ([Text concatenation](#text-concatenation-19)). The graph profile remains 1.

### Version 1.10

Part of 1.18; 1.10 was never released on its own ([Released versions](#released-versions)). Minor version 10 adds the managed-list append-run operation 36 ([Managed list runs](#managed-list-runs-110)). The graph profile remains 1.

### Version 1.11

Part of 1.18; 1.11 was never released on its own ([Released versions](#released-versions)). Minor version 11 adds the private Cell-storage operation 37 and a trap reason for invalidated collection views. Array returns can forward an existing managed heap allocation without moving it into another activation region. [Managed pointer storage](#managed-pointer-storage-111)

### Version 1.12

Part of 1.18; 1.12 was never released on its own ([Released versions](#released-versions)). Minor version 12 adds the private object-storage operation 38 of shared pointers. [Shared pointer storage](#shared-pointer-storage-112)

### Version 1.13

Part of 1.18; 1.13 was never released on its own ([Released versions](#released-versions)). Minor version 13 adds the soft-pointer cell registration, operation 39. [Soft pointer cells](#soft-pointer-cells-113)

### Version 1.14

Part of 1.18; 1.14 was never released on its own ([Released versions](#released-versions)). Minor version 14 adds started host requests: the scheduler operations 26 through 30 and the select arm kind 4. [Started host requests](#started-host-requests-114)

### Version 1.15

Part of 1.18; 1.15 was never released on its own ([Released versions](#released-versions)). Minor version 15 adds trap reasons 7 and 8, the unwrap of an absent optional (`e as T` on `T?`, [Casts and optionals](Types#casts-and-optionals)). Reason 7 traps as a nil reference does, `nil class reference` with the status of that class; the compiler gives it to the unwrap of a one-word optional of a class or interface reference, the root `class` included. `any?` is not one word, since an `any` is a value with its type, and its unwrap is reason 8. Reason 8, `absent optional value`, ends the run with status 134 and is the unwrap of any other optional. Version 15 also defines the name `.$optional.tag` for the tag word of an instance of the library's `Optional` in the optional `NAME` section ([Names](#names)); it needs no further minor, because the names are provenance that no loader reads.

### Version 1.16

Part of 1.18; 1.16 was never released on its own ([Released versions](#released-versions)). Minor version 16 is the version without class hooks, which 0.3.1 removed. It adds nothing to the encoding. An image of 1.16 holds neither `hook-enter` (33) nor `hook-leave` (34) nor an extended reference state form of [Class hooks](#class-hooks-18); the loader refuses one with `class hooks were removed in NVR 1.16`, and the writer refuses to write one as 1.16. The numbers 33 and 34 and the argument counts of the extended forms are never reused. Images of 1.8 and 1.9, which 0.3.0 released, keep the operations and forms and run as before; an image with them is written as 1.8 or 1.9, never as a later version.

### Version 1.17

Part of 1.18; 1.17 was never released on its own ([Released versions](#released-versions)). Minor version 17 adds the optional `RECD` section of [record descriptors](#record-descriptors-117). A writer that writes the section writes the image as 1.18; in an image of 1.9 or less a section tagged `RECD` is opaque.

### Version 1.18

Minor version 18 marks the words that hold a `char` in the optional `NAME` section: their names end in `.$char` ([Names](#names)). Nothing that execution reads changes, and the loader accepts an image of an earlier version with such names, which a tool reads as plain `uint32` words. An image that needs only 0.3.0's features and has no marker keeps its version of 1.9 or earlier.

### Version 1.19

The `STEP` section carries [per-call step limits](NVM#per-call-step-limits) for functions. It holds a nonempty vector of `function:u32, steps:u64` pairs in strictly increasing function-index order. Each index names an existing function and each limit is positive. A function with no entry adds no limit. A writer omits the section if the image has no limits. In assembly the optional `max-steps N` clause comes just before `frame` on a function's header. The decompiler shows the budget even for a stripped image.


### Version 1.20

`scope-enter` may carry one `uint64` operand, a step budget ([Scheduler operations](#scheduler-operations-15)). The compiler writes it for an endpoint's `.MaxSteps` instead of a `STEP` entry, so an endpoint's calls keep function programs and native code. A writer emits 1.20 only when some `scope-enter` carries the operand. The assembler and decompiler show it as the exit's argument list; `neura inspect` reports the version.

### Version 1.21

An argument of `concat-text` may be an integer, which stands for its decimal text ([Text concatenation](#text-concatenation-19)). A writer emits 1.21 only when some `concat-text` has such an argument.

- A writer emits the lowest supported minor version whose features the image uses ([Released versions](#released-versions)). A writer that re-encodes a loaded image keeps at least the minor version the image declared.
- The loader accepts major version 1 with minor versions 0 through 9 and 18 through 21. A feature newer than the version declared by the image makes the image malformed.
- An unknown required section or graph profile produces an unsupported-image error. A recognized version can carry unknown optional sections. The loader keeps their bytes so that re-encoding the image reproduces them; execution ignores them. A known section must carry the required flag given in the table below. Executable sections never reference optional sections.

| Tag | Contents | Required |
| --- | --- | --- |
| `CALB` | Callback records (1.4); present only when the image has callbacks | Yes, when present |
| `CONS` | Constant records | Yes |
| `FUNC` | Function, frame, block, and exit records | Yes |
| `GETR` | Fields the program reads through a getter, for the debugger (checked by the loader; never read by execution) | Optional |
| `GLOB` | Global slot declarations | Yes |
| `RECD` | [Record descriptors](#record-descriptors-117) (1.17): the records of the image and the words that hold each; metadata that the loader checks | Optional |
| `GRPH` | Neuron graph records | Yes |
| `IMPT` | Host import declarations | Yes |
| `KERN` | Kernel records (1.6); present exactly when the image has a kernel exit | Yes, when present |
| `LAYO` | Object layout records | Yes |
| `LIFT` | Lifted forms of blocks, as hints for a faster tier (not interpreted by the loader; never trusted) | Optional |
| `META` | Entry function index as one `u32` | Yes |
| `NATV` | The embedded native library (1.4); present only when the image has C imports | Yes, when present |
| `NAME` | Source names for tools (provenance; not interpreted by the loader) | Optional |
| `NILP` | Non-nil receiver hints for field accesses and dispatch tag reads | Optional |
| `OPTN` | Whether each class, interface or `any` declaration may be nil, for tools (not interpreted by the loader; never read by execution) | Optional |
| `SMAP` | Source locations for function blocks | Optional |
| `STEP` | Function step limits (1.19) | Yes, when present |
| `TRNS` | Transferable layout indices (1.5) | Yes, when present: required for a scheduler exit or poll, and present exactly when the image has one |
| `TYPE` | Type records | Yes |

The listed sections other than `META` and `NATV` store vectors. A required table with zero entries still carries a zero count. Readers must consume every byte in each recognized section.

## Types, constants, and storage

A type record starts with `kind:u8`. Its remaining fields depend on that tag.

| Kind | Tag | Fields after tag | Graph lanes |
| --- | --- | --- | --- |
| Void | 0 | None | 0 |
| Boolean | 1 | None | 1 |
| Unsigned integer | 2 | `width:u8`, one of 8, 16, 32, 64 | Width |
| Signed integer | 3 | `width:u8`, one of 8, 16, 32, 64 | Width |
| UTF-8 text | 4 | None | 64 |
| Bytes | 5 | None | 64 |
| Object reference | 6 | `layout:u32` | 64 |
| Array reference | 7 | `element_type:u32` | 64 |
| List reference | 8 | `element_type:u32` | 64 |
| Float (1.1) | 9 | `width:u8`, one of 16, 32, 64: IEEE 754 binary16, binary32, binary64 | Width |
| BFloat (1.1) | 10 | `width:u8`, which is 16: an 8-bit exponent and a 7-bit fraction | 16 |
| Aggregate (1.7) | 11 | `layout:u32`: the layout that lists the component types | 0 (never a value) |

Void is valid as a result type and has no slot, constant, or value descriptor. Signedness and width are part of the type. Assignments and calls require structural type equality, or a declared object subtype where a base type is expected. Arrays and lists are invariant in their element type. Object subtyping follows parent and interface links. Profile 1 uses bit vectors at graph ports, including for opaque handles. A float value's lanes are its IEEE encoding, least significant bit first, so graphs compute float arithmetic bit by bit ([Numbers](Numbers)).

The image has no character type: the converter gives a NeuraIR `char` one unsigned 32-bit word, its code point. An `any` is a run of words whose first is a `uint32` tag that the converter writes as a constant: 0 for a reference or nil, 1 for `bool`, 2 to 5 for `int8` to `int64`, 6 to 9 for `uint8` to `uint64`, 10 to 13 for `float16`, `bfloat16`, `float32` and `float64`, 14 for `string`, and 15 for a `char` ([NeuraIR](NirFormat#revision-124-characters)), so that an `any` holding a `char` is told from one holding a `uint32` although both payloads are the same word. No tier interprets the tag; compiled code compares it, and the debugger names it. The tag 15 therefore takes no version of its own: an image whose only `char` reaches an `any`, and whose `NAME` section marks no word, declares the version it would declare with a `uint32` there and runs unchanged on a runtime older than `char`.

A constant record contains `type:u32, payload:bytes`. A Boolean payload contains one byte, zero or one. An integer or float payload contains exactly its declared width in bits divided by eight, little-endian. Every float bit pattern, including any NaN, is a valid payload. Text and bytes use their literal contents and are immutable. In 1.2, an empty payload for an object type denotes nil. In 1.7, a one-byte payload of `01` for a fieldless object layout denotes a static object. It consumes one static region cell at startup. The compiler uses it for noncapturing callable descriptors. In 1.7, an empty payload for an array or list type denotes the nil collection: a slot, field, global or component may hold it, and an operation that reads its elements, length or version traps as for any handle that names no entry. A payload enum's word that the enum's variant does not use holds it ([Backend](Backend#tuples-and-enums-are-words)). Unlike a nil object, it may not be decoded from graph lanes, where any reference but an object reference must name a live entry; the compiler only copies it, through slots, constants and state operations. Nonzero object handles and collection handles are runtime values.

A layout record contains `parent:u32 optional, field_types:vector<u32>`. Version 1.2 appends `interfaces:vector<u32>` to every layout record. Each interface link is a unique fieldless layout other than the parent. The union of both link kinds is acyclic. The field vector includes the parent's fields as a prefix with identical types and indices. The layout index is its runtime type tag. A global record contains `type:u32, initializer:u32 optional`. An initializer names a matching constant. A global without one begins uninitialized. Compiler-generated entry blocks perform nonconstant program initialization before invoking application logic.

NVM assigns reference handles in a deterministic order, starting with materialized reference constants in table order, then each launch argument's text in order, then the argument array, and then allocations in execution order. Zero is reserved for absence and never allocated. In 1.2 an object-typed descriptor may transport zero as nil. Operations that dereference it trap, except the explicit type test and cast described below. The runner never reuses a destroyed handle and traps if its handle space is exhausted.

## Graphs, functions, and exits

A graph record contains `input_lanes:u32, nodes:vector<Node>, outputs:vector<u32>`. Input wires have indices zero through `input_lanes - 1`. Node outputs follow the input wires in node order. Each node contains `activation:u8, bias:i64, edges:vector<Edge>`. Activation 0 is identity and 1 is ReLU. Each edge is `source:u32, weight:i64`. Edges are sorted by source index and have unique sources. A node can refer only to earlier wires. The output vector lists wire indices in logical output-lane order and can repeat a wire.

A function record contains `parameter_count:u32, result_type:u32, more_results:vector<u32>, frame_types:vector<u32>, blocks:vector<Block>`; `more_results` (1.7) is absent from the record of an image that declares an earlier version, and a 1.7 image carries it in every record, empty for a function that returns at most one word. The first parameter-count frame slots hold parameters in declaration order. Block zero is the function entry. The image's entry function takes one UTF-8 text array and returns a signed 32-bit integer.

A value descriptor contains `kind:u8, type:u32, index:u32`. Kind 0 reads frame slot `index`. Kind 1 reads constant `index`. Kind 2 decodes a value starting at logical output lane `index`, using the declared type's width. The descriptor type must match the source slot or constant type for kinds 0 and 1. Consumers validate the decoded form and check reference handles as needed. A reference decoded from lanes must name a live handle whose runtime type is compatible with the descriptor type, or the run traps; a dispatch block uses this check to pass a receiver at the parameter type of the selected function.

A block record contains `graph:u32, inputs:vector<Value>, selector_start:u32, exits:vector<Exit>`. The inputs are concatenated in list order to fill the graph's input lanes. Only frame slots and constants may supply graph inputs. A block has at least one exit. With one exit, `selector_start` is zero and the runtime selects exit zero directly. Otherwise, it decodes an unsigned exit index starting at `selector_start`, using the minimum number of bits needed to represent the highest exit index.

An exit begins with `kind:u8, assignments:vector<Assignment>`. An assignment is `destination_slot:u32, value:Value`. Each destination appears at most once. All values and action arguments resolve against the same pre-transition state.

| Exit | Tag | Fields after assignments |
| --- | --- | --- |
| Continue | 0 | `resume_block:u32` |
| Call | 1 | `function:u32, arguments:vector<Value>, result_slot:u32 optional, resume_block:u32` |
| Return | 2 | One `Value` for each result word: none for a void function, one for a function with an empty `more_results`, and `1 + more_results` for one that has result words ([Multi-word results](#multi-word-results-17)) |
| State operation | 3 | `operation:u8, immediate:u32, arguments:vector<Value>, result_slot:u32 optional, resume_block:u32` |
| Host call | 4 | `import:u32, arguments:vector<Value>, success_slot:u32 optional, success_block:u32, error_slot:u32 optional, error_block:u32` |
| Trap | 5 | `reason:u32` |
| Message trap (1.2) | 6 | `arguments:vector<Value>`, exactly one text value, implicit reason 3 |
| Scheduler operation (1.5) | 7 | `operation:u8, target:u32, arguments:vector<Value>, result_slot:u32 optional, resume_block:u32` |

Resume blocks belong to the current function. For every exit that produces a result (a call, a state operation, a scheduler operation, and both continuations of a host call), a void result requires an absent slot, and a nonvoid result requires a slot to which the result is assignable. Return values and arguments must be assignable to their declared types. A trap exit has no assignments. Reason codes 1 through 4 designate source arithmetic failure, source bounds failure, explicit program failure, and invalid dispatch. Reason 5 (1.1) designates a list modified during for-each. Other codes require a format revision. Loader and runtime faults have separate diagnostics.

## Scheduler operations (1.5)

Tasks, scopes, channels, timers, guards, and isolated parallel items are NVM scheduler state, reached through one exit kind, like the heap is reached through state operations. Neuron graphs still compute every arithmetic result, comparison, and branch decision, including which exit follows an operation's outcome. The scheduler is not a host service: it has no import and needs no capability, and the run is determined by the image, the inputs, the limits, and the host completion trace. The language rules that produce these operations are in [Concurrency](Concurrency).

### The exit record and the poll bit

A scheduler exit has tag 7. After its assignments it holds `operation:u8, target:u32, arguments:vector<Value>, result_slot:u32 optional, resume_block:u32`. The resume block belongs to the current function. As for every exit, the assignments and the arguments resolve against the same pre-transition state, and the result is written to the slot after the operation completes, before the resume block starts. An operation that parks the task completes later, when the scheduler wakes it.

Bit 7 (`0x80`) of the tag byte of a Continue or Call exit marks a **poll**, giving the tag bytes 128 and 129 with the usual record fields. Any other exit kind rejects the bit. A poll adds no block. It counts one language operation toward the running task's quantum after the exit's transition: when the continue is taken, or when the callee's frame is pushed. When the task has counted `--task-quantum` polls (default 1,024) since it was last scheduled, and another task is runnable, it moves to the back of the runnable queue; with nothing else runnable the count restarts and the task continues. The compiler puts a poll on every call and every loop back edge of a program that spawns, so a count is per language operation and does not depend on how conversion shaped the blocks.

### Operations

The assembly names are the spellings `disassemble` writes and `assemble` reads. A result slot marked *optional* may be absent; for every other operation a void result requires an absent slot and any other result requires a slot of the type shown.

| Code | Assembly name | Target | Arguments | Result slot |
| --- | --- | --- | --- | --- |
| 0 | `scope-enter` | Zero | Optional `uint64` step budget | Optional `uint64`: the new scope's identity, for a `Scope` handle |
| 1 | `scope-exit` | Zero | None | Absent |
| 2 | `spawn` | Function index | One value per parameter of the target, each of a transferable type | Optional `uint64`: the task's identity. Absent: the task has no handle and the scheduler releases it when it finishes |
| 3 | `join` | Zero | `uint64` task identity | The child's result; absent exactly when the child's result is void |
| 4 | `is-finished` | Zero | `uint64` task identity | `bool` |
| 5 | `scope-cancel` | Zero | `uint64` scope identity | Absent |
| 6 | `scope-is-cancelled` | Zero | `uint64` scope identity | `bool` |
| 7 | `scope-set-deadline` | Zero | `uint64` scope identity, `int64` deadline | Absent |
| 8 | `scope-deadline` | Zero | `uint64` scope identity | `int64` |
| 9 | `task-cancelled` | Zero | None | `bool` |
| 10 | `task-deadline` | Zero | None | `int64` |
| 11 | `take` | Zero | None | Required, of the type of the value taken |
| 12 | `channel-open` | Type index of the channel's element type | An object reference to open as the channel, `int64` capacity | Absent |
| 13 | `channel-send` | Zero | The channel, a transferable value | `uint32` outcome |
| 14 | `channel-receive` | Zero | The channel | `uint32` outcome |
| 15 | `channel-try-send` | Zero | The channel, a transferable value | `uint32` outcome |
| 16 | `channel-try-receive` | Zero | The channel | `uint32` outcome |
| 17 | `channel-close` | Zero | The channel | Absent |
| 18 | `timer-open` | Zero | An object reference to open as the timer, `int64` deadline | Absent |
| 19 | `timer-wait` | Zero | The timer | `uint32` outcome |
| 20 | `select` | Flags: 0, or 1 when a default arm follows the listed arms | The arms (see below) | `uint64`: the arm in the low 32 bits, its outcome in the high 32 |
| 21 | `guard-open` | Zero | An object reference to open as the guard, the guarded value (any type) | Absent |
| 22 | `guard-enter` | Zero | The guard | Required, of a type that accepts the guarded value |
| 23 | `guard-exit` | Zero | The guard | Absent |
| 24 | `parallel-start` | Function index of the item | The item's single argument, `int64` step limit, `int64` heap-cell limit | `uint64`: the item's identity |
| 25 | `parallel-finish` | Zero | A list of `uint64` item identities, optionally a region token (1.7) | An array of the items' results |
| 26 (1.14) | `request-start` | Import index | One value per parameter of the import | `uint64`: the request's handle |
| 27 (1.14) | `request-wait` | Zero | `uint64` handle | `uint64`: 0, or 1 and an error code in the high 32 bits |
| 28 (1.14) | `request-take` | Type index of the success value | `uint64` handle | Of the target type; absent when it is void |
| 29 (1.14) | `request-cancel` | Zero | `uint64` handle | Absent |
| 30 (1.14) | `request-drop` | Zero | `uint64` handle | Absent |

A deadline and a timer's time are readings of the monotonic clock in nanoseconds, and `int64` maximum (`9223372036854775807`) means no deadline. A channel, timer, or guard is an ordinary object that the scheduler opens: the object keeps its layout and fields, and the scheduler attaches a record to its handle, which is released when the object is collected or freed. A scope, task, or item identity is an unsigned 64-bit number with no distinct static type.

**What each operation does.**

- An optional step count on `scope-enter` limits the whole execution until that scope closes. The effective ceiling is the minimum of the run limit and each open scope's entry step plus its budget, including work by other tasks. Exceeding it traps with `StepLimit`. The compiler emits this operand for [endpoint budgets](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md#tags). The operand needs [version 1.20](#version-120); a loader refuses it in an image that declares an earlier version, and older loaders reject the extra argument. It is separate from the [per-call limits](#version-119) of `STEP`: a function's per-call budget counts only its own task's frame stack and is neither reset nor raised by a scope budget, and a scope budget is neither reset nor raised by a call. Each traps at its own limit.
- `scope-enter` starts a scope owned by the running function frame. `scope-exit` waits until every task spawned in the scope since its `scope-enter`, and every descendant of those tasks, has finished; the task is parked while any is live. A function must not return with a scope open.
- `spawn` creates a task that starts at the target function with the arguments, and appends it to the runnable queue. The parent continues. The task belongs to the innermost open scope of the frame, and its cancellation context is that scope joined with the context the parent inherited.
- `join` returns the child's result, parking the parent until the child has finished; joining again returns the same value. `is-finished` never waits.
- `scope-cancel` requests cancellation of the scope's tasks and their descendants, and is idempotent. A request wakes each parked `channel-send`, `channel-receive`, `timer-wait`, and `select` of those tasks with outcome 2; it never interrupts a running task and never cancels a `join`. `task-cancelled` reports whether the running task's context is cancelled. `scope-deadline` and `task-deadline` return the earlier of the scope's own deadline and the ones it inherited, or the maximum when there is none. `scope-set-deadline` replaces the scope's own deadline; when the monotonic clock reaches it the scheduler cancels the scope.
- `channel-open` registers the object as a channel of the element type with the capacity (0 is a rendezvous). A send completes when a receiver is parked, or when the buffer has room; otherwise `channel-send` parks the task and `channel-try-send` returns outcome 3. A receive takes the oldest buffered value, then the value of the longest-parked sender; otherwise `channel-receive` parks and `channel-try-receive` returns outcome 4. When a receive completes with outcome 0, the value waits for the running task, and the next `take` exit with a slot of an assignable type produces it exactly once. `channel-close` is idempotent: a later send reports outcome 1, buffered values are still received, a receive on an empty closed channel reports outcome 1, and senders parked at the close wake with outcome 1 and their values are dropped.
- `timer-open` and `timer-wait` work the same way for a one-shot timer: `timer-wait` returns outcome 0 once the timer has fired and parks until then.
- `guard-open` stores a value under exclusive access. `guard-enter` gives the value to one task at a time and parks later tasks first come, first served, and `guard-exit` passes it to the next. That wait is not cancellable.
- `select` commits exactly one arm (below).
- `parallel-start` and `parallel-finish` run an item to completion in its own state, with its own heap and no scheduler, under the given limits (the step and heap limits are each clamped to what the run has left when the item starts, and an item that uses up a clamped budget ends the run with the run's own step-limit or heap-limit trap at the join; an image that never exceeds the run's limits behaves as before, so the format version does not change), and `parallel-finish` returns the results in the order of the list, publishing the lowest-index trap if an item trapped.
- `request-start`, `request-wait`, `request-take`, `request-cancel` and `request-drop` start a host request without parking the task, wait for it, take its answer, ask to cancel it, and give it up ([Started host requests](#started-host-requests-114)).

**Outcome codes.** An operation that can park or find nothing to do returns a `uint32`:

| Code | Name | Returned by |
| --- | --- | --- |
| 0 | Done | A send, receive, or timer wait that completed; the arm of a join or default that committed |
| 1 | Closed | A send or receive on a closed channel (a receive only once the buffer is empty) |
| 2 | Cancelled | A parked send, receive, timer wait, or select arm that cancellation woke, or one that would park when the context is already cancelled |
| 3 | Full | `channel-try-send` on a channel with no room and no parked receiver |
| 4 | Empty | `channel-try-receive` on a channel with nothing buffered and no parked sender |

**Select arms.** The `arguments` of a select are its arms in source order. Each arm begins with a `uint32` constant (a Constant value, not a slot) that names its kind, followed by the operands of that kind:

| Kind | Name | Operands |
| --- | --- | --- |
| 0 | Receive | The channel |
| 1 | Send | The channel, a transferable value |
| 2 | Join | A `uint64` task identity |
| 3 | Timer | The timer |
| 4 (1.14) | Request | A `uint64` handle of a started host request |

The scheduler scans the arms cyclically starting at the arm numbered `selects mod n`, where `selects` is the number of selects the running task has committed and `n` the number of listed arms, and commits the first arm that is ready: a receive that finds a value or a closed channel, a send that completes or finds the channel closed, a join of a finished task, a timer that has fired, or a request whose answer has been delivered, or whose handle is 0. If none is ready and the flag is 1, the default arm commits with index `n`. If none is ready and the task's context is cancelled, the first arm in scan order that is neither a join nor a request commits with outcome 2. Otherwise the task parks on every arm and the first operation to complete for it commits; a request arm commits with outcome 0 when its answer is delivered. A committed receive or join leaves its value for a `take`; a committed request arm leaves its answer in the request for `request-wait` and `request-take`. A commit counts toward `selects` whichever arm it was.

### What the loader checks and what the scheduler checks

The loader checks every scheduler exit before the image runs. The scheduler checks what only the run can know.

| Operation | Loader (static) | Scheduler (run time) |
| --- | --- | --- |
| Every operation | The operation code is below 31, and below 26 in an image before 1.14; the target is zero unless the operation is `spawn`, `channel-open`, `select`, `parallel-start`, `request-start`, or `request-take`; the number of arguments; the types of arguments and of the result slot; the resume block exists | A violation of the contract below is an *invalid task operation*, status 132 |
| `scope-enter` | At most one `uint64` argument. An optional slot has type `uint64` | The heap budget accepts the scope's cell |
| `scope-exit` | No arguments, no slot | The running frame has an open scope; a function returns with none open |
| `spawn` | The function exists; one argument per parameter, each assignable to its parameter; every argument and parameter type is transferable; the slot, if present, is `uint64` | The frame has an open scope; the live task count is below `--max-tasks` (else the task limit, 137); every object reachable through written fields of an argument has a marked layout; the heap budget accepts the task record and its frame |
| `join` | One `uint64` argument; a slot that exists, if present | The identity is a live child of the running task (not zero, not released, not another task's); the slot is absent exactly when the child's result is void, and otherwise accepts it |
| `is-finished` | One `uint64` argument; a `bool` slot | The identity is a live child of the running task |
| `scope-cancel`, `scope-is-cancelled`, `scope-set-deadline`, `scope-deadline` | The arguments and slot types shown | The scope identity names an open scope that the running task owns |
| `task-cancelled`, `task-deadline` | No arguments; the slot type shown | None |
| `take` | No arguments; a slot that exists | A received or joined value is waiting and its type is assignable to the slot's |
| `channel-open` | The target is a transferable, non-void type index; an object argument and an `int64` capacity | The object is not already a channel, timer, or guard; the capacity is not negative; the heap budget accepts the channel's record |
| `channel-send`, `channel-try-send` | An object and a transferable value; a `uint32` slot | The object is an open channel; the value's type is assignable to the channel's element type; every object reachable through written fields has a marked layout; a buffered value stays within `--max-queued-messages` (else 137) and the heap budget |
| `channel-receive`, `channel-try-receive`, `channel-close` | An object argument; a `uint32` slot, except for close | The object is an open channel |
| `timer-open` | An object and an `int64`; no slot | The object is not already a scheduler object; the heap budget accepts the record |
| `timer-wait` | An object; a `uint32` slot | The object is an open timer |
| `select` | The flag is 0 or 1; every arm begins with a `uint32` constant below 5 (below 4 before 1.14) and has the operands of its kind; at least one arm; a `uint64` slot | Before any arm commits: each channel is open, each sent value is assignable and marked, each joined task is a live child, each timer is open, each non-zero request handle names a started request of the running task |
| `guard-open` | An object and a value of any type; no slot | The object is not already a scheduler object; the heap budget accepts the record |
| `guard-enter` | An object; a slot that exists | The object is an open guard; the slot accepts the guarded value; the task does not already hold the guard, else the program trap `invalid state: guard already held` (reason 3, status 134) |
| `guard-exit` | An object; no slot | The running task holds the guard |
| `parallel-start` | The function exists and takes one parameter; the argument is assignable to it; the argument and the function's result are transferable and the result is not void; two `int64` limits; a `uint64` slot | Both limits are positive; every object reachable from the argument has a marked layout and is not a channel, timer, or guard; the heap budget accepts the item. An item that issues a host request is an invalid task operation |
| `parallel-finish` | One list of `uint64` and an optional region token (1.7); an array slot | Each identity names an item started and not yet finished; each result is assignable to the array's element type; an item's trap is the run's trap, with the item's index |
| `request-start` | The target is an import index (`request-start: invalid import` otherwise); one argument per parameter, each assignable to it; the import's error type is `uint32`; a `uint64` slot | `--max-pending-requests` (else the pending request limit, 137), then the heap budget for the record's 8 cells |
| `request-wait` | One `uint64` argument; a `uint64` slot | A non-zero handle names a started request of the running task; a delivered answer is valid |
| `request-take` | One `uint64` argument; the target is a type index; a slot that accepts the target type, absent exactly when it is void | The handle names a started request of the running task; the target is the import's success type; the answer was delivered, is valid and is a success; the conversion of the answer fits the heap limit |
| `request-cancel`, `request-drop` | One `uint64` argument; no slot | A non-zero handle names a started request of the running task |

Runtime violations of the first kind trap with the diagnostic `invalid task operation: ` and a reason, and exit with status 132. The diagnostics that name a task or spawn chain add it in parentheses. The limits use their own kinds: `task limit exceeded`, `queued message limit exceeded`, and `pending request limit exceeded`, each with status 137, and each checked before any state changes.

### Started host requests (1.14)

A started host request is an overlapping host request whose task does not park. The task collects the answer later, or selects on it beside channels and timers ([Concurrency, section 10.4](Concurrency#104-host-io)).

- **`request-start`** issues the host request of its target import with the arguments, as a host exit does, and writes the request's **handle**, its sequence number plus 1, to the result slot. The task continues. When the service overlaps, the request is pending until the driver delivers its answer at a scheduling point. When it does not, as in a run with no overlapping services, it is answered before the task continues. The run checks `--max-pending-requests` and then the record's 8 heap cells before anything changes.
- **The record.** The scheduler keeps the request, by sequence number, from its start until it is released. A delivery stores the provider's answer in it as host data, unconverted, so a delivery cannot fault whatever its task is doing, and wakes the task if it waits for the request.
- **Release.** A record is released at exactly these points: a `request-take` of a success; a `request-wait` that reports an error, whether it finds the answer delivered or is woken by it; a `request-drop`; and the end of its task. Afterwards the handle names no request. A select arm that commits on an error does not release it; the wait that follows does.
- **Answers that cannot be observed.** A process exit answering a started request ends the run with its status at its delivery, exactly where the plain path would end it (a valid `neura.process.exit` answer); it is the service's effect, not a value. Any other exit, and an error value wider than the import's `uint32` error type, marks the record invalid at delivery, without a fault. The first `request-wait`, select commit or `request-take` that observes it traps as an ill-typed host completion (`invalid process exit completion` or `numeric completion exceeds its width`) in the owning task at that operation; a task parked in the wait or the select traps when it next runs, at the waiting operation. A `request-drop` or the end of the task releases such a record without observing it.
- **`request-wait`** of a delivered request returns 0 for a success, or `1 | code << 32` for an error with its `uint32` code, and releases an error's record. Of a pending one, it parks the task until the answer is delivered. Handle 0 names no request: its wait returns 0.
- **`request-take`** converts the stored success value to the target type, writes it to the slot, and releases the record. A fault in the conversion, such as the heap limit, is a trap of the running task at the take. The take traps as an invalid task operation when the request has not been delivered (`started host request taken before it completed`), when the target is not the import's success type (`started host request taken as another type`), and when the answer is an error not yet released by a wait (`started host request taken after it failed`).
- **`request-cancel`** of a pending request whose service is cancellable sends one cancel request to the driver; otherwise, and for handle 0, it does nothing. It never parks.
- **`request-drop`** gives the request up: a delivered answer is released now; a pending request is sent a cancel request if its service is cancellable, and its answer is dropped when it arrives, as at the end of the task. Handle 0 does nothing. It never parks. A dropped request still counts toward `--max-pending-requests` while it is in flight.
- **Several arms on one request.** In a parked select, the delivery commits the first of several request arms on one handle, as the first of several timer or receive arms on one object commits.
- **Ownership.** A handle is a `uint64` that can reach another task. Every operation and the select's validation check that it names a record of the running task: otherwise the run traps with `invalid task operation: a started host request belongs to the task that started it`, or with `invalid task operation: not a started host request` for a handle that no start returned, a request that was not started, and one already released. Each is status 132.
- **Cancellation and the end of a task.** When a task's context is cancelled, each of its started requests that is pending and cancellable is cancelled, in sequence order, whatever the task is doing. When a task finishes, its pending started requests are cancelled the same way and its delivered ones are dropped; a pending one's answer is dropped when it arrives. None of this depends on the collector.
- **Accounting.** A started request counts toward `--max-pending-requests` and costs 8 heap cells from its start until it is released (taken, waited for as an error, dropped, or ended with its task; a dropped one counts while it is in flight). Its answer is outside the heap until the take converts it, and the answers held at once are bounded by `--max-held-answer-cells` ([NVM](NVM#determinism-limits-and-observability)).
- **Held answers.** At delivery a success answer is counted in the cells its take would charge (one per entry plus one per field, element or byte). An answer that would bring the held total past `--max-held-answer-cells` (default: `--max-heap-cells`) is not held: its host data is dropped at once and the record is marked. The first `request-wait`, select commit or `request-take` that observes the mark traps `HeapLimit` (`held host answers exceed N cells`) in the owning task, as for an answer that cannot be observed, and while a marked record is unreleased every `request-start` traps `HeapLimit` before anything changes. A drop or the end of the task releases a marked record without a trap.
- **Versions.** The writer selects 1.14 for an image that uses one of these operations or a request select arm, and the loader and the assembler reject the operations and the arm kind in an image declaring an earlier version. The trace of a run that starts a request is version 4 ([NVM](NVM#traces-of-images-with-tasks)).

The compiler emits them for `Std.Concurrent.Pending` ([Concurrency](Concurrency#61-waiting-for-a-host-request-in-a-select)): a call of a starting host binding (NeuraIR 1.20) is `request-start`, `Pending.wait()` is `request-wait` then `request-take` (of `void` for a service that answers no value), `cancel()` is `request-cancel`, `abandon()` and `close()` are `request-drop`, and a `select` arm `p.wait()` is arm kind 4.

### Transferable layouts

The required `TRNS` section stores a `vector<u32>` of strictly ascending layout indices. It may be empty. The section is present exactly when the image has tasks: the loader requires it for a scheduler exit or a poll, and the writer declares at least version 1.5 whenever it writes the table (1.6 when the image also calls a kernel). A marked layout has a marked parent, if it has one, and every one of its fields has a transferable type. Booleans, integers, floating-point types, text, and bytes are transferable. An object type is transferable only when its layout is marked. Arrays and lists are never transferable, and neither is void. The compiler marks the layouts of transferable classes, payload enums, and tuples, closed under parents.

At a spawn, a send, a select send arm, and a parallel item, the scheduler checks the actual layout of every object reachable from the transferred value through written fields: each must be marked, or the operation is an invalid task operation. A field that has not been written is skipped; reading it later traps as an uninitialized field, as it would without tasks. A runtime may end the search at a reference whose static type already proves the result: the image never frees an object early, uses no region, retained storage or soft-pointer cell, and every layout that derives from the static type, and from the types of their object fields in turn, is marked. An image with a `TRNS` section, a scheduler exit, or a poll cannot carry `CALB`, `NATV`, or `neura.ffi.*` imports. An optional raw `TRNS` tag in a pre-1.5 image stays opaque.

### Assembly and decompilation

The assembly form of an exit is `exit scheduler NAME target T arguments [ VALUE... ] result SLOT|- resume B assign [ ... ]`, where `NAME` is the assembly name of the table above. A poll is written between the exit kind and its fields:

```text
exit scheduler scope-enter target 0 arguments [ ] result - resume 1 assign [ ]
exit call poll target 2 arguments [ constant:0:44 constant:2:31 ] result 2 resume 2 assign [ ]
exit scheduler spawn target 4 arguments [ slot:13:4 ] result 5 resume 6 assign [ ]
exit scheduler scope-exit target 0 arguments [ ] result - resume 15 assign [ ]
```

The `TRNS` table is written as `transferable-layouts [ 0 1 2 ]` after the last function. The assembler rejects a poll on any exit but continue and call, and a scheduler exit or poll in an image that declares a version before 1.5. Assembling the disassembly of a valid image reproduces its bytes.

`neura decompile` labels every scheduler operation and every poll `[decoded]`, because the exit record names it and nothing is inferred. It pairs a `scope-enter` with its `scope-exit` when every path to the exit agrees on the open scopes, and marks the pair `[reconstructed: scope bN.eM]`; otherwise it shows `[scope pair unresolved]`. A block whose graph computes nothing is `[decoded]`; a block that has a scheduler exit and a graph that computes values is shown as its circuit, because the effect of the exit is outside the graph model ([Decompiler](Decompiler#tasks-and-scheduler-operations)).

## State operations

The state-operation exit provides checked storage primitives. Its immediate is zero when the table does not assign it a meaning. Reference operands must be live and compatible with the operation. Collection indices and lengths are unsigned 64-bit values at this boundary. A lowering of a signed index must check negative inputs before converting them.

| Code | Operation | Immediate | Arguments | Result |
| --- | --- | --- | --- | --- |
| 0 | Allocate object | Layout ID | None | Reference of the allocated layout |
| 1 | Read type tag | Zero | Object reference | Unsigned 32-bit layout ID |
| 2 | Read field | Field index in the operand's static layout | Object reference | Field value |
| 3 | Write field | Field index in the operand's static layout | Object reference, field value | Void |
| 4 | Free object | Zero | Object reference | Void |
| 5 | Read global | Global index | None | Global value |
| 6 | Write global | Global index | Global value | Void |
| 7 | Allocate collection | Array or list type ID | Initial elements in order | Reference of the given type |
| 8 | Read length | Zero | Array, list, text, or bytes reference | Unsigned 64-bit count |
| 9 | Read element | Zero | Array, list, text, or bytes reference, index | Element value, or unsigned 8-bit byte for text and bytes |
| 10 | Write element | Zero | Array or list reference, index, element value | Void |
| 11 | Append element | Zero | List reference, element value | Void |
| 12 | Remove element | Zero | List reference, index | Void |
| 13 | Construct text or bytes | Text or bytes type ID | Array or list of unsigned 8-bit values | Immutable copy of the selected type |
| 14 (1.1) | Read version | Zero | List reference | Unsigned 64-bit structural version |
| 15 (1.2) | Slice text | Zero | Text, start and end byte offsets | UTF-8 text for the checked half-open range |
| 16 (1.2) | Decode UTF-8 | Layout ID with exactly a Boolean and a text field | Array or list of unsigned 8-bit values | Reference to a pair of validity and decoded text |
| 17 (1.2) | Compare text | Zero | Two text references | Bytewise equality as a Boolean |
| 18 (1.2) | Class hash | Zero | Live object reference | Unsigned 32-bit identity hash |
| 19 (1.2) | Class text | Zero | Live object reference, qualified class name as text | Name and identity number separated by `#` |
| 20 (1.2) | Class test | Target layout ID | Object reference | Boolean, false for nil |
| 21 (1.2) | Class cast | Target layout ID | Object reference | Same handle at the target type, preserving nil |
| 22 (1.2) | Scalar text | Zero | Boolean, integer or float, optionally an unsigned 32-bit ordinal followed by text variants | Deterministically formatted text or the variant name |
| 23 (1.3) | Allocate repeated collection | Array or list type ID | Unsigned 64-bit length and one assignable element | New collection with that length and value in every slot |
| 24 (1.6) | Kernel | `KERN` index | One value per parameter of the kernel record, each assignable to it | The record's result type ([Kernels](#kernels-16)) |
| 25 (1.7) | Read component | Component index | Reference to an array or list of aggregates, element index | The component's value ([Aggregate elements](#aggregate-elements-17)) |
| 26 (1.7) | Write component | Component index | Reference to an array or list of aggregates, element index, component value | Void |
| 27 (1.7) | Enter region | Zero | None | `uint64`: the new region's token ([Storage regions](#storage-regions-17)) |
| 28 (1.7) | Release region | Zero | A region token | Void |
| 29 (1.7) | Allocate object in a region | Layout ID | A region token | New object of that layout, owned by the region |
| 30 (1.7) | Allocate collection in a region | Array or list type ID | A region token, then the elements as operation 7 takes them | New collection, owned by the region |
| 31 (1.7) | Allocate repeated collection in a region | Array or list type ID | A region token, then the arguments of operation 23 | New collection, owned by the region |
| 32 (1.7) | Move to region | Move mode, 0 or 1 | An object, array or list reference, and a region token | Void |
| 33 (1.8) | Hook enter | 0 for a get, 1 for a set | A `uint32` policy word, a class reference | Void ([Class hooks](#class-hooks-18)) |
| 34 (1.8) | Hook leave | Zero | None | Void |
| 35 (1.9) | Concatenate text | Zero | Two or more text references | New text holding the arguments' bytes in order ([Text concatenation](#text-concatenation-19)) |
| 36 (1.10) | Append run | Run kind, 0 through 4 | List, `int32` index, `int32` exclusive end, element words, and a source in byte runs | `int32` index before the loop increment ([Managed list runs](#managed-list-runs-110)) |
| 37 (1.11) | Retain Cell storage | Zero | One object reference | An independent handle of the operand type ([Managed pointer storage](#managed-pointer-storage-111)) |
| 38 (1.12) | Retain object storage | Zero | One object reference | An independent handle of the operand type ([Shared pointer storage](#shared-pointer-storage-112)) |
| 39 (1.13) | Register soft cell | Zero | One object reference | The operand ([Soft pointer cells](#soft-pointer-cells-113)) |

Text operations address UTF-8 bytes at the VM boundary. Constructing text checks UTF-8 validity before publishing the result. Operation 13 accepts a byte list, which can grow as text is assembled. Language text indexing can have its own rules implemented above these byte operations. Arrays have fixed length after allocation. List removal shifts later elements left. Every list carries a structural version that starts at zero when the list is allocated and grows by one, modulo 2^64, with each successful append or removal; writing an element does not change it. A for-each loop compares versions to detect modification. Reads and writes check indices and types before accessing storage. Allocation and growth check size arithmetic and run limits before committing. Operation 23 checks the requested length against storage and heap limits before allocating. Freeing an object invalidates its handle after language cleanup has completed.

### Multi-word results (1.7)

A function returns one word of type `result_type` and, in a 1.7 image, further words of the types in `more_results`, in order. The words are what the flattening of tuples and payload enums into several typed one-word slots needs: the compiler gives a function that returns a tuple or a payload enum one result word for each of its words ([Backend](Backend#tuples-and-enums-are-words)). A function with result words has a nonvoid `result_type`, and no type in the list is void. The writer emits 1.7 exactly when some function has result words, so an image without them keeps its earlier version and its bytes; a loader checks the usual rule that an image uses no feature newer than the version it declares.

- A Return exit of such a function carries one value per word, `1 + more_results` in all, each assignable to its word's type. The encoding is the values in order, with no count: the loader knows the count from the function.
- A Call exit to such a function writes the words to consecutive slots of the caller's frame, word `i` to slot `result_slot + i`. The slots exist, and each accepts its word's type. An absent result slot discards every word; for a function with at most one word the slot rules are the ones above, and a nonvoid result still requires a slot. Each written slot is initialized.
- The loader rejects with an *invalid image* a function with result words that is the entry function, the target of a spawn, a parallel item, or a callback, because a task or a callback result crosses a boundary that carries one word (a task's `join` and a parallel item's result are transferable single values).
- The NVM copies the words in the reference path, and tiers 2 and 3 run a return of several words and a call to such a function themselves ([NVM](NVM#execution-tiers)), with the same results, step count, and peak heap cells. Tier 3 hands at most 64 words over in one return; a function that returns more is left to the program interpreter.
- The assembly text lists the words after the result type, `function F parameters N result T more [ T... ] frame [ ... ]`, and only for a function that has them. A `more` list in text that declares a version before 1.7 is an assembler error. `neura decompile` writes the signature as `-> (T0, T1, ...)`, a return as `return v0, v1, ...`, and a call that has result words as `s2, s3, s4 := call ...`.

### Aggregate elements (1.7)

An aggregate type (kind 11) is a fixed run of typed words, the flattened form of a tuple or payload enum. Its record names a layout; the layout has no parent and no interface, and its field types are the component types, each a scalar or a reference type (never void and never another aggregate), at least two and at most 64. An aggregate is valid only as the element type of an array or list type; the loader rejects it, with an *invalid image*, as the type of a frame slot, a parameter, a result word, a global, a layout field of any other layout, a constant, an import or kernel signature, or a graph value, and rejects an object type that names an aggregate's layout. It has no graph lanes. The compiler emits an aggregate as the element type of an array or list of tuples or payload enums of two or more words ([Backend](Backend#tuples-and-enums-are-words)). A component may be an array or list of the aggregate itself, as for an enum with a payload `List<Node>` of its own type: the element chain then passes through the aggregate's layout, which is not a cycle of element types. The writer emits 1.7 exactly when some type is an aggregate or some state exit is operation 25 or 26, so an image without them keeps its earlier version and its bytes.

A collection of `k`-component aggregates stores `k` words per element, one after the other and element by element, every word at eight-byte storage: a store never narrows a word, and the words of a float or a small integer keep the bits a frame slot holds. The entry holds `length * k` words; `length` (state operation 8) is the number of elements, the words divided by `k`, and indices count elements.

- `read-component` and `write-component` address one word of one element: the first argument is the collection, the second the element index (`uint64`), the immediate the component, below `k`. Reading yields a value of the component's type; writing takes a value assignable to it and yields nothing. The checks and traps are those of `read-element` and `write-element`: a handle that names no collection of that type traps as it does there, and an index that is not below the length traps with `index out of bounds: index I for length L`, where `L` counts elements. Writing a component does not change the list's version.
- `allocate-collection` takes the flattened words of all elements in order: the argument count is a multiple of `k` (zero is an empty collection), and argument `i` is assignable to component `i mod k`. `repeat-collection` takes the length and then the `k` words of one element, which every element copies. `append-element` takes the list and the `k` words of the element, and adds them as one change: the list's version grows by one. `remove-element` takes the list and an element index and removes that element's `k` words, and the version grows by one. `read-length` and `read-version` are as before.
- `read-element` and `write-element` on such a collection are rejected by the loader, as are the operations that need single words: constructing or decoding text, a kernel argument, and the result array of a parallel map. A collection of aggregates is a reference like any other; it is not transferable (no collection is), an aggregate itself is not a transferable type and so cannot be a channel's element type, and no host import, callback or kernel takes one.
- The garbage collector traces the reference components of every element, by the position of each reference-typed component in the aggregate's layout. A text, object or collection held only by a component of an element stays alive.
- Heap accounting charges one cell per word ([NVM](NVM#garbage-collection)): a collection of `n` elements of `k` components costs `1 + n * k` cells, and an append or removal adds or returns `k` cells.
- Tiers 2 and 3 run a component operation and every state operation on a collection of aggregates themselves ([NVM](NVM#execution-tiers)): a component read or write and the length and version reads inside the region or program, tier 3 as heap accesses with the bounds check against the length in elements, and the allocations, appends and removals as helpers that run the reference operation. The results, step count, and peak heap cells are tier 0's.
- The assembly text spells the type `type N aggregate L` and the operations `read-component` and `write-component`; text that declares a version before 1.7 and uses either is an assembler error. `neura decompile` writes the aggregate as `(T0, T1, ...)`, a read as `c[i].cK`, a write as `c[i].cK = v`, and an append or a repeat with all of an element's words.

### Storage regions (1.7)

A region owns entries in the runtime's existing entry format: objects, arrays and lists (aggregate collections included), so every access to a field or element, in every tier, is the access to a heap entry. What differs is who frees it and what it costs: the collector never sweeps a region entry, the region frees it, and its cells are stack cells, not heap cells. The compiler does not emit regions yet; the format and the runtime carry them first ([design](https://github.com/libneura/neura/blob/main/docs/design/Storage030.md#regions)).

- **Tokens.** `enter-region` (27) opens a region of the running task and yields its token, a `uint64` from a counter that never repeats within a run. Regions nest: a region opened after another, in the same task, is inside it, and a frame's regions end with the frame. A token is valid in the task that opened it, while the region is open, and in any frame of that task that was handed it, as a parameter or otherwise. The token has no type of its own. The loader requires every token operand to be `uint64`, and the result slot of `enter-region` to be `uint64`; it follows the slots that `enter-region` writes in a function, and the slots they are assigned to, and rejects them as an operand of any scheduler exit, so a token is not a task argument, a channel value or a select operand. A token that reaches another task by another way (a global, say) names no region there, and using it traps.
- **Release.** `release-region` (28) frees every entry the region owns, in creation order, and closes the region together with any region opened after it in the same frame, innermost first. Only the frame that entered a region releases it: another frame's release traps. Handles are never reused: afterwards every access to a released entry finds no entry and traps `released storage accessed`, in every tier. The runtime also releases a region the image leaves open: when its frame is popped by a return, when the run ends in a trap or a completion, and when its task finishes. Every exit therefore frees what it leaves; an image that releases explicitly only frees it earlier.
- **Allocation.** Operations 29, 30 and 31 are `allocate-object`, `allocate-collection` and `repeat-collection` with the token as the first argument, and the entry belongs to that token's region. An `append-element` on a region list grows it in place and the list stays in its region. A region allocation never collects: it counts stack cells only.
- **Move.** `move-to-region` (32) moves the entry, and every entry reachable from it through fields and elements that the entry's region also owns, to the region of the token, which must be the entry's region or a region that encloses it (opened before it) in the running task. The cells stay the same. This is how a fresh array is returned to the caller's region before the callee's frame is popped. A move of an entry that no open region of the task owns (a heap entry, say), or to a region that is not open in the task or does not enclose the entry's, traps `invalid region operation`.
- **Owned array results.** A `move-to-region` with immediate 1 transfers a result array to the caller's region whose token the caller passed as a hidden argument. It preserves each reachable backing array that the returning frame owns, even if different blocks allocated those arrays. Repeated aliases and inactive nil words require no move. Immediate 0 takes the original single-region form.
- **Static storage.** An allocation may use the reserved token `2^64 - 1` for execution-lifetime storage. It is shared by the execution's frames, released at execution teardown and charged against the stack-cell limit. An owned array return may name this region as its destination.
- **Parallel results.** An NVR 1.7 `parallel-finish` scheduler exit may supply a second argument, a `uint64` token. The result array belongs to that region. Its one-argument form keeps the heap allocation used by earlier images.
- **Cells.** A region entry costs `1 + fields` or `1 + words` cells like a heap entry, and appends and removals change the count as they do there. They are counted as stack cells, with their own peak (`peak stack cells`) and their own limit, `--max-stack-cells` (default 2^24, `RunLimits::max_stack_cells`), which traps `stack limit exceeded` before the allocation or growth that would pass it. They do not count toward `--max-heap-cells`.
- **Collector.** Region entries are roots: the collector marks every entry of every open region of every task and traces the references it holds, so the objects a region entry alone refers to survive a collection, and it never sweeps a region entry. A heap entry that refers to a region entry keeps nothing alive but the references that entry holds.
- **Traps.** The kinds are `stack limit exceeded` (exit status 139 like the frame depth limit), `released storage accessed` (139), and `invalid region operation` (132): a token that names no open region of the running task (never one, released, or another task's), a release by a frame that did not enter the region, a move as above, and `free-object` of a region entry. **The run-time lookup is the rule for a token.** The loader rejects a token that is a task, channel or select operand only where it follows the token through slots; a token kept in an object's field or carried in a graph lane is not followed, and the task that reads it back traps `invalid region operation` unless it holds that region. In a trace file they are `stack-limit`, `released-storage` and `invalid-region`. A trap releases every region of every task, so no stack cell is left, unless the debugger asked to keep them for inspection.
- **Tiers.** Tiers 2 and 3 run these operations in function programs as helpers that run the reference operation, and a program's return releases what the frame left open ([NVM](NVM#storage-regions)); a function that has one of them is never inlined, and machine code never pops its frame in place. A region of tier 2 ends at one of them, which tier 1 runs. A block that only reads or writes a region entry runs in every tier; a native lookup of a released handle fails and the block runs again at tier 1, which traps as tier 0 does. A native append to a region list takes the reference path, where it counts stack cells.
- **Writer and assembler.** The writer emits 1.7 exactly when some state exit is operation 27 through 32 (or an earlier 1.7 feature is used), so every image without them keeps its version and bytes. The assembly text spells the operations `enter-region`, `release-region`, `region-object`, `region-collection`, `region-repeat` and `move-to-region`; text that declares a version before 1.7 and uses one is an assembler error. `neura decompile` writes `enter_region()`, `release_region(t)`, `new L1 in t`, `T [a, b] in t`, `T repeat(n, v) in t` and `move e to t`.

### Class hooks (1.8)

Class hooks were removed in 0.3.1, and the compiler no longer writes these operations or forms; an image of [1.16](#version-116) or later cannot hold them. The runtime still executes them in images of 1.8 to 1.15, as this section describes: 0.3.0 released up to 1.9; 1.10 to 1.15 are versions of unreleased 0.3.1 builds, still read today. A class hook clause (docs/design/Hooks030.md) is compiled into a hidden function that runs `hook-enter` (33) first and `hook-leave` (34) last. Each task keeps a stack of the events open in it, oldest first; an entry is the kind (the immediate: 0 for a get, 1 for a set), the policy word (the layout identifier of the class whose clause runs, plus 1, or 0 for none) and the reference (the object's handle, or nil). The operations change nothing else, so a program whose hooks only return their argument has the results of one without hooks.

- **Enter.** `hook-enter` traps `class hook recursion: get of C` (or `set of C`, with `C` from the optional constant name operand, otherwise from the image's names, or `layout N` when both are absent) when an open event of the task has the same kind, policy word and reference: handles are never reused, so the same entry names the same object. It traps `class hook nesting limit exceeded` when 64 events are open. Otherwise it opens the event and records the frame that opened it.
- **Leave.** `hook-leave` closes the newest event, which the same frame must have opened; otherwise it traps `invalid class hook operation`. A frame that returns while an event it opened is open, and a scheduler exit while any event is open, trap the same way: an event never spans a scheduler operation, which the 0.3.0 compiler guaranteed with `E0544`. A task that a poll preempts inside a hook keeps its open events with its frames, and finds them again when it resumes. A trap or the end of the run closes every event.
- **Traps.** `class hook recursion` has exit status 134, `class hook nesting limit exceeded` 139 like the frame depth limit, and `invalid class hook operation` 132. In a trace file they are `hook-recursion`, `hook-limit` and `invalid-hook`.
- **Loader.** `hook-enter` takes a `uint32` policy, an object reference, and optionally a constant of type `text` naming the concrete policy for the recursion diagnostic. Its immediate is 0 or 1; `hook-leave` takes nothing and has a zero immediate; neither has a result slot. Whether every enter has its leave is checked when the image runs, as above.
- **Tiers.** Tiers 2 and 3 decline every block that has one of the operations, and the returns of a function that has `hook-enter`, which run on tier 1 or the interpreter; a function program with such a block is not inlined by tier 3 ([NVM](NVM#execution-tiers)). The inline returns of tiers 2 and 3 fall back to the reference path when an event of the frame is open.
- **Writer and assembler.** The writer selects 1.8 for operations 33 and 34, and refuses them at 1.16 or later, and for the extended state forms below. Earlier forms retain their existing encoding. The assembly text spells the operations `hook-enter` and `hook-leave`; text that declares a version before 1.8 and uses one is an assembler error. `neura decompile` writes `hook_enter(get, w /* policy C */, r)` and `hook_leave()`, naming the class of a constant policy word when the image has names.

A class reference that carries policy occupies two words wherever it is stored. The first is the usual typed object handle. The second is an unsigned 32-bit word, zero for a live object or a plain nil, otherwise the nil's policy layout identifier plus one. The following forms use the existing state operation numbers and argument vector in NVR 1.8.

| Operation | Additional arguments | Behavior |
| --- | --- | --- |
| `read-field`, `read-global` | One optional fallback assignable to the field or global word | Return the fallback when that word is uninitialized. A destroyed or invalid receiver still traps. Without the fallback an uninitialized read traps. |
| `write-field`, `write-global`, `write-component` | One or more consecutive value words starting at the immediate | The loader checks the complete run against the layout, global table or element shape. The machine evaluates all arguments and validates the place before committing every word and its initialized state in one state exit. |
| `class-cast` | One optional `uint32` nil policy after the handle | A live handle uses its object layout. A nil carrying a nonzero policy succeeds only if that policy names a layout assignable to the target. An incompatible policy traps as an invalid cast. |

The optional NAME section gives an aggregate used for a collection of policy-carrying class references the layout name `$reference`. A debugger checks the two field types and renders the stored handle and nil policy as one element. Execution uses the aggregate layout and its fields.

Ordinary reads of hooked storage are strict. Only the hidden previous-value read for an admission supplies a fallback. This lets a first assignment pass nil to its setter without making an uninitialized source read legal. Tiers 2 and 3 leave blocks with these extended forms to the interpreter. [Class hooks and startup blocks](https://github.com/libneura/neura/blob/main/docs/design/Hooks030.md)

### Text concatenation (1.9)

`concat-text` (35) is the runtime form of a string join (string `+`, and the string chain `a .. b .. c` that 0.3.1 retires, [String chains](CoreLanguage#string-chains)). Its arguments are two or more text references, evaluated before the exit runs; its result is a new text whose bytes are the arguments' bytes in order, with no separator and no normalization. From 1.21 an argument may also be a signed or unsigned integer. It stands for the text `scalar-text` makes of it: its decimal digits, after a `-` when it is negative.

- **One allocation.** The machine sums the argument lengths first and traps `text exceeds the int32 byte length limit` (invalid text) when the total exceeds the text length limit. It then checks the handle limit and reserves the cells of one text entry of the total length, with every text argument rooted, so a collection that the reservation causes cannot free an operand. Only then does it read the arguments' bytes and copy each once into its place in the new entry, which it publishes on success. A heap budget that the entry exceeds traps with resource exhaustion as any allocation does, and stores nothing. No intermediate text or byte collection is built: *k* arguments of *B* bytes in total cost one allocation and *B* copied bytes. An integer's digits count toward the total like any bytes, and no text of their own is made or charged.
- **Compiler.** In an optimized build an operand of a join that is the built-in `to_string` of an integer passes the integer itself: only the join uses that text. The integers and texts are evaluated in written order as before. The standard library's own code, a format pattern that the compiler writes out field by field, a build with `--no-optimize` and the debugger's build make the text first. So only a program that itself joins an integer, with `+` or an interpolated string, needs 1.21. The same source therefore allocates less in an optimized build; an image compiled earlier runs as it did.
- **Loader.** The immediate is zero, there are at least two arguments, each of kind text or, from 1.21, an integer, and the result slot has a text type. An image that declares a version before 1.9 and uses the operation, or one before 1.21 with an integer argument, is malformed.
- **Tiers.** Tier 2 runs it through the state-operation helper, tier 3 as a `FastOp` ([Tier 3's text operations](NVM)), and an exit with more arguments than a tier-2 operation holds (255) runs on tier 1.
- **Writer and assembler.** The writer selects 1.9 only for an image with the operation, and 1.21 only for one with an integer argument, so every other image keeps its version and bytes. The assembly text spells it `concat-text`; text that declares a version before 1.9 and uses it, or before 1.21 with an integer argument, is an assembler error. `neura decompile` writes `concat_text(a, b, ...)`.

### Managed list runs (1.10)

Minor version 10 adds state operation 36, `append-run`, with the same state exit record and graph profile 1. The first argument is a list. The next two are the `int32` loop index and exclusive end. In the repeat form (0) the remaining arguments are one element's words, assignable to the element type or its components as in `append-element`. The byte forms take a `uint8` list, an already evaluated `uint8` byte as their fourth argument, and a source as their fifth. Kind 1 reads a `uint8` list. Kinds 2, 3, and 4 read text. Kind 2 handles one byte per iteration, kind 3 also accounts for a backing-list field read, and kind 4 handles a group of four bytes and starts on its final append. All forms require an `int32` result slot. The result is the last iteration's index, which the loop's continuation increments before the next test.

The index and the end must be the loop's own, because a batch skips iterations of that loop. The loader checks the shape the converter emits:

- The index is a slot, and it is the result slot. A different index is rejected with "append-run index is not the slot that receives its result".
- The end is another slot.
- The exit resumes at the latch. The latch's first exit continues to the loop's head, assigns the index, and does not assign the end.
- The head's inputs are exactly the index and end slots.
- The head's first exit (the body) reaches the run's block in at most 16 first exits, all continues or state operations. None of them writes either slot.

Any other end is rejected with "append-run end is not its loop's bound". The kind must match the body, because it fixes the steps a batch charges per iteration, which are the loop's blocks. A repeat (0) has no body, so 3 blocks. A byte or text range (1 and 2) reads the byte it appends from the source just before the run, so 4 blocks. Kind 3 reads the builder's field first, so 5 blocks. Kind 4 appends three bytes of its group before the run's, so 10 blocks. A mismatch is rejected with "append-run kind does not match its loop". The loader does not check the arithmetic of the graphs: the head's test and the latch's increment. Without this check, a batch could append iterations the loop never makes, so a run could differ from the same run taken element by element (under a block observer, a scheduler or a fleet).

The runtime can charge only consecutive additional iterations whose checks and heap growth can all succeed. Otherwise the operation appends the supplied element and returns the given index, with the usual `append-element` semantics. [Managed list runs in the NVM](NVM#managed-list-runs)

The writer selects 1.10 for an image using `append-run`. The loader and assembler reject it in an image declaring an earlier version. Images without it keep their earlier version and bytes. The decompiler shows `append_repeat(...)`, `append_byte_range(...)`, `append_text_range(...)`, `append_text_field_range(...)`, and `append_text_quad_range(...)` for the five forms.

### Managed pointer storage (1.11)

`retain-cell-storage` takes one live heap object. Given an original handle, it creates a fresh private storage handle every time. Given a storage handle, it returns that handle. So the handles it consumes depend only on the retains a program makes, never on whether a collection has already reclaimed an earlier storage handle. NeuraIR verifies that only the trusted pointer implementation applies this operation to a cell. The original handle and its storage handles name the same data, so ordinary field operations see the same value. Garbage collection traces each handle independently and reclaims the storage after the last disappears. Freeing the original object invalidates its handle and leaves a retained storage handle live.

Trap reason 6 reports an index-out-of-bounds trap with detail `stale ListPointer view`. For managed arrays, a return's move-to-region operation leaves the allocation and its aliases on the managed heap. In 1.11 the `TRNS` transferable layout vector is followed by a counted list of pairs `cell_layout:u32, box_layout:u32`, sorted by unique Cell layout. A missing box uses `0xffffffff`. The pairs certify a private retained storage field in a transferable pointer layout. At runtime the field must be nil or name a retained storage handle. The scheduler checks the values it reaches. In the boxed primitive case it checks the payload and ignores the box's internal borrow-owner field. Since `ConstPointer` became task-local (0.3.1), the compiler writes no pairs. The loader and the scheduler still accept them, so an image written earlier keeps its `ConstPointer` transfers when it runs. Recompiling its source reports E0602 at each one.



### Shared pointer storage (1.12)

`retain-object-storage` takes one live class instance, the target of a `SharedPointer`, and returns a private storage handle to it, as `retain-cell-storage` does for a Cell: a fresh handle for an original handle, and the same handle for a storage handle. The original handle and the storage handle name the same data. `free-object` on a storage handle traps with `invalid reference handle: pointer-owned storage is released by collection`, so `destroy` through a handle that a shared pointer gave out cannot invalidate its target. The operation traps on a region entry and on a scheduler object, as `retain-cell-storage` does. The writer selects 1.12 for an image that uses it, and the loader and assembler reject it in an image declaring an earlier version.

### Soft pointer cells (1.13)

`register-soft-cell` takes the cell that holds a `SoftPointer` target and returns it. The cell is an object with exactly three fields: field 0 (the target) of an object type, which holds nil (a class or an interface, or the one word of an optional of either), and fields 1 (`armed`) and 2 (`present`) of type `bool`. The loader refuses the operation when the operand's layout is not of that shape, and NeuraIR refuses a `.nir` whose registered cell class is not ([NeuraIR format](NirFormat)). The runtime does not rely on the loader alone: the operation checks the object it is given, so an object of a derived layout, which has more fields, or any cell of another shape traps with `invalid reference handle`, before it is registered, and a region entry traps with `invalid region`. Eviction therefore only ever writes nil into an object reference. The runtime keeps the registered cells in registration order. The registry is not a root: when a collection reclaims a cell, its registration goes with it. When a request does not fit in `--max-heap-cells` after the collection it caused, the runtime clears every registered cell whose `armed` field is true, in registration order: field 0 becomes nil, and fields 1 and 2 become false. If it cleared any cell, it collects again, and it traps with HeapLimit only if the request still does not fit ([NVM](NVM#garbage-collection)). The writes are the runtime's, as a collection is, and run at the same request in every tier. The writer selects 1.13 for an image that uses the operation, and the loader and assembler reject it in an image declaring an earlier version.

### Kernels (1.6)

A kernel state operation calls a built-in C kernel of the runtime ([Kernels](Kernels)). Its immediate is an index into the required `KERN` section, a vector of records `name:text, abi_version:u32, parameter_types:vector<u32>, result_type:u32`: the kernel's name and ABI version, and the signature that the image's kernel exits use, in image types. The pair of name and ABI version is unique. The section is present exactly when the image has a kernel exit, and only in a 1.6 image; before 1.6 an optional `KERN` tag is opaque. The writer emits 1.6 only for an image with a kernel exit, so an image without one keeps its earlier version and bytes.

The loader checks each record against the kernel table compiled into the runtime. A name or ABI version the table lacks, or a kernel the runtime cannot bind, makes the image *unsupported*: it is well formed, but this runtime cannot run it, as for an unknown required section or format version. A signature other than the one the kernel's parameter and result kinds give ([Binding a kernel](Kernels#binding-a-kernel)) makes the image *invalid*. For each kernel exit the loader checks that the immediate names a record, that the exit has one argument per parameter, each assignable to the parameter's type, and that the result slot is absent for a void result and otherwise accepts the result type.

A kernel exit is a state operation, not a host request: it names no import and needs no capability, and the NVM runs it as [NVM](NVM#kernel-calls) describes. The assembly form of the table is one line per record after the imports, `kernel I "NAME" version V parameters [ T... ] result T`, and the exit is `exit state kernel immediate I arguments [ ... ] result S resume B assign [ ... ]`. The assembler rejects either in an image that declares a version before 1.6. `neura decompile` shows a kernel exit as `kernel "NAME" vV(arguments) [opaque kernel]`: the record names the operation, and what it computes is not in the circuit ([Decompiler](Decompiler)).

## Imports and optional source maps

An import record contains `name:text, interface_version:u32, parameter_types:vector<u32>, success_type:u32, error_type:u32`. The tuple of name and interface version is unique within an image. Import names are matched byte for byte. A runner rejects a missing import, an unavailable capability, or a signature mismatch before entry. The standard stdout import is defined in the [NVM specification](NVM#host-calls-and-standard-output).

A callback record contains `name:text, interface_version:u32, function:u32`. A callback is a function the runner may call while a host request is in progress, named like an import; [NVM](NVM#callbacks) defines the protocol. The tuple of name and version is unique, the function exists and is not the entry function, and its parameters and result use host data. `CALB` is required for execution when present: a runner that does not know it rejects the image instead of running without its callbacks.

The `NATV` section contains `triple:text, object:bytes, symbols:vector<text>`: the target triple the shared object was linked for, the object's bytes, and the symbols the image's C imports use, unique and in ascending byte order. A runner loads the object only when the program first asks for the embedded library, and only on a matching target; on any other target that request fails and the rest of the image runs. The object is native code: the decompiler shows it as an opaque region with its triple, size, and symbols ([Foreign interop](ForeignInterop)).

A source map record contains `function:u32, block:u32, path:text, line:u32, column:u32`. Lines and columns start at one. Entries are sorted by function and block and are unique for each block. Paths are display labels. NVM does not open them. Source maps can be omitted without affecting execution. `neura build` gives no entry to the blocks of a value type's generated `equals`, `hash_code` and `to_string`, which have no source line of their own. The image the debugger builds for `neura debug` differs from it in its blocks and positions. It starts a block after each statement, which takes its position from what it runs, and so gives none to a block that runs no source operation of its own: the block after the last statement of a block, which releases the block's storage region when control falls off its end and jumps onward, and the join after an `if` or the arms of a `match`. The locked copy of a synchronized method starts without the declaration's position, so its blocks take their positions from its body. The constructors of a function value's generated class and of its signature base get no entry: their blocks carry the line of the lambda or `spawn` that makes the value. A do-while loop runs its body first and tests its condition in a block of its own, at the condition's position, instead of testing a flag and the condition at the loop's head. The image `neura build` writes keeps the earlier form: its blocks that end a block statement have the statement's position.

### Names

The optional `NAME` section gives tools the source names of image entities. It is provenance only: a runtime ignores it, the loader keeps it as raw bytes without interpreting it, and no tool may infer behavior from it. `neura build` writes it together with the source map and `--no-source-map` omits both. It contains a `u32` count and that many records `kind:u8, index:u32, sub:u32, name:text`:

| Kind | Entity | `index` | `sub` |
| --- | --- | --- | --- |
| 0 | Function | Function | Zero |
| 1 | Layout | Layout | Zero |
| 2 | Field | Layout | Field index |
| 3 | Global | Global | Zero |
| 4 | Frame slot | Function | Slot |

Names are qualified source names, such as `Objects.Counter.bump`, or descriptions of generated functions, such as `Counter.init` and `string +`. The name of a field, global or slot word follows its binding's name with the word's place: `.0` for a tuple element, `.$any.tag`, `.bits`, `.text` and `.reference` for the words of an `any`, and, from 1.18, `.$char` after a word that holds a `char`, so that the debugger and the decompiler show the `uint32` as the character, and `.$chars` after a word that holds an array or list whose elements, nested or not, are `char`, or `.$chars@0,2` when they are tuples whose words 0 and 2 are. In an image that declares an earlier version, such a name is an ordinary name.

A value of several words is named by its first word and then by suffixes on the same name (`pair.0`, `pair.1`; for an enum `x.tag` and `x.Some.0`). Two suffixes mark a value whose words a debugger should show as one: `.$any.tag` on the first word of an `any` ([Backend](Backend)), and `.$optional.tag` on the tag word of an instance of the library's `Optional` enum, whose payload words are then named `.Some.0` and the rest of the payload's own suffixes after it. Where an optional holds an optional or an `any`, each layer carries its own marker (`x.Some.0.$optional.tag`). A `char` payload keeps its `.$char` after the payload's suffixes, under every layer (`x.Some.0.$char`, `x.Some.0.Some.0.$char`); a pooled word of an enum is marked only when every variant that uses it holds a `char` there. The marker is decided by the compiler's own record of the enum, not by a name, so a user enum keeps `.tag`. These are names, which a loader never reads: an image written without them or with older names runs and re-encodes identically, an older debugger shows the words under the names it finds, and the image's executable sections are the same bytes with or without the markers. They add no format version of their own; `.$optional` belongs to the definition of version 15.

Every record must name an entity of the image: `index` is below the image's count of functions, layouts or globals, a field's `sub` is below its layout's field count, a slot's `sub` is below its function's frame size, and `sub` is zero for the other kinds. A section with a record that does not, or that is truncated, has trailing bytes or an unknown kind, is unreadable as a whole, and tools show no names. The loader does not check the section, so the image loads and runs the same either way.
### Record descriptors (1.17)

A [record](Types#records) is stored as the words of its components, in frame slots, fields, globals and collection elements, so nothing else in an image says which words form one record. The `RECD` section does. It is metadata: nothing executes from it, and an image runs the same without it, its output, traps, step count and peak heap cells alike, at every tier. `neura build` writes it whenever the program holds a record anywhere, with or without `--no-source-map` (which omits only debugging data, while this section is checked by the loader), and an image built from `.nir` has the same bytes as one built from source. The section needs 1.17, so a writer that writes it writes the image as 1.18 ([Released versions](#released-versions)); an image of 1.18 without the section loads and runs. In an image of 1.9 or less a section tagged `RECD` is an unknown optional section, kept as opaque bytes, so such images load and run as before.

All integers are little-endian; a text is `length:u32` and that many UTF-8 bytes, and a word list is `count:u32` and that many `u32` word indices. The section contains `version:u32` (1), `records:u32`, and the records; then `placements:u32` and the placements.

- A record is `name:text`, `components:u32`, and per component `name:text`, `kind:u8` and its contents: kind 0 is words, `count:u32` and that many type indexes; kind 1 is a record held inline, `record:u32`; kind 2 is a `T?` of a record, `tag:u32`, the type of its tag word, then `record:u32` and a word list: the position, among the component's own words, of the tag word and then of each of the record's words in the record's order. A component names only an earlier record, so no record holds itself.
- A placement is `place:u8` (0 frame slots of a function, 1 fields of a layout, 2 elements of a collection, 3 globals), `owner:u32` (the function, the layout, the element type, or 0 for globals), `record:u32`, `optional:u8` (1 when the place holds a `T?` of the record) and a word list: the index of each word of the place that holds the record, in the record's order, after the index of the tag word for a `T?`. Placements are in ascending order of place, owner and word list.

A record is identified by its index in the section, which is what a component or a placement names. Its name is a label for display, the name the source gives the record without its module, so two records may have one name, as `P` and `Inner.P` do; the decompiler shows each with its index.

The words of a record are its components' words in order. A kind 0 or kind 1 component's words are in the component's order; a `T?` of a record, as a kind 2 component or an optional placement, has its tag word and its record's words wherever its word list says, because the pooling of [payload words](#types-constants-and-storage) puts a record whose components repeat a word type apart out of component order. `neura build` describes the frame slots of each local and parameter, each class field, each global and the elements of each collection whose type is a record or a `T?` of one, except a record element of one word: its element type is the word's own type, which a collection of that word type shares, so a placement on it would describe both. A record held inside a tuple or inside the payload of an enum other than `T?` is described only as that value's words.

The loader reads a 1.17 image's section, when it has one, after the validator and refuses the image as invalid, naming the reason, when:

- a word index of a placement or of a kind 2 component is past its slot, field, element or component (`a record word index is past its slot, field or element`);
- a word list names one word twice (`a record's word list names one word twice`);
- a word list's length is not that of its record's words, with the tag word for a `T?` (`a record's word list differs in length from its record`);
- placements are not in ascending order (`record placements are out of order`);
- two placements of one place and owner name one word (`two record placements name one word`);
- a component's type differs from the type of the word it describes (`a component's type differs from its word's type`);
- an element placement names an object type (`a record descriptor is on a class-reference word`): a record is held inline, never behind a reference;
- an optional placement or a kind 2 component has a tag word that is not `uint32` (`an optional record has no tag word`);
- a record's or a component's name is not UTF-8 (`a record or component name is not UTF-8`);
- a record has no components (`has no components`): the language has no record without one;
- a record names two components alike (`has two components named`);
- a placement or a component names a function, layout, type or record the image lacks (`a record descriptor names a type the image lacks`).

The loader checks the descriptors against the image's types, not against the values the words hold at run time. In particular it does not refuse a record whose words could hold what the language never puts there, such as nil in a class component the record's type says is never absent, or a tag word other than 0 or 1 in a `T?`: an image carries no proof of which values a word holds, and the loader does no data flow, so no such check could be sound. Each word keeps the run-time checks of its own type: a nil reference traps where the program uses it.

Nothing range-checks the tag word of a `T?`, at load or at run time. For a tag other than 0 or 1 the result of each construct is deterministic and the same at every tier, and safety does not depend on the tag: each construct reads the tag and the record's words as values of their own types, so such a tag only chooses among the construct's own paths. The constructs do not agree on whether such a tag is present, because each tests the tag its own way:

| Construct | What it tests the tag against | A tag of 7 |
| --- | --- | --- |
| Presence test (`== nil`, `!= nil`), `??`, `?.`, unwrap, `==` with a value, `hash_code`, `to_string` | 0, the ordinal of `None` | present |
| Equality of a record, tuple or collection that holds a `T?` | none: the two tag words are compared with each other | differs from a present 1 and from an absent 0 |
| `match`: a `nil` arm, and a `Some(p)` arm | the `nil` arm against 0, the `Some` arm against 1, each arm in written order | no arm: a `match` without `_` traps with reason 3 (`no match arm matches the value`), whichever arm is first |
| `match` with a record pattern, `R(c, n)` or `R { n }`, or a binding `p: R` | 0: the arm is taken when the tag is not 0 | present: that arm |
| `match` with `_` | as above, then `_` | the `_` arm |
| Derived JSON encoder, which matches each optional component with a `Some` arm and then a `None` arm | 1, then 0 | no arm: the encoding traps with reason 3 |

A `match` tests its arms in written order and checks the last one too ([Match](Types#match)): a `nil` arm tests the tag against 0, a `Some(p)` arm against 1, and a record pattern or a typed binding takes a tag that is not 0. So a tag that is neither 0 nor 1 takes the first record pattern or typed binding, and otherwise no arm unless one is `_`. A tag that reads as present reads the record's words as they are. Over the words of the absent form, which are a nil class word, the empty text word and a zero list word, each component keeps the run-time check of its own type: using the class word traps as a nil class reference, the text word reads as the empty text, and using the list word traps as an invalid reference handle. A program's own code writes only 0 or 1: every `T?` value is made by a construction in the image. No host answer or host callback carries one, as a host binding takes and gives only host data (scalars, text, and arrays, lists and tuples of them), which is also all that a foreign call through `Std.DynamicForeign` exchanges; a parallel item's argument and result, a value written by reflection and a value decoded from JSON carry the words such a construction wrote.

A section whose bytes do not parse makes the image malformed. The decompiler shows each record and each placement as read from the section, marked `[descriptors]` ([Decompiler](Decompiler#reconstruction-form)); without the section it shows the words alone. Execution reads no descriptor: `typeof`, a record's default `to_string`, derived codecs and reflection compile the names they need into constants ([Project](Project)).


### Getter reads

The optional `GETR` section tells the debugger which fields the program reads through a getter, so that a watch expression, which never calls a getter, refuses such a field instead of showing its storage ([Tooling](Tooling#editor-tooling)). It is needed because the image keeps a getter only when the program calls it. `neura build` writes the section together with `NAME`, only when the program has such a field, and `--no-source-map` omits it, so an image built without debugging data, or for a program without getters, has the same bytes as before the section existed. It raises no format version, and a loader that does not know it keeps it as an unknown optional section, so an older runtime runs the image and an older debugger shows the stored value as before.

All integers are little-endian. The section contains `version:u32` (1), `count:u32`, and that many records `layout:u32, field:u32` in strictly ascending order: a layout and the index of the first word of one of its fields, own or inherited. A field that a subclass inherits is listed again under the subclass's layout. The loader checks a version-1 section after the layouts: the count must be nonzero and within the load limit, the records must fit the section exactly and be strictly ascending, and each must name a layout of the image and a field index below its field count. A section that fails any of these checks, or that sets the required flag, makes the image malformed, so `neura inspect-image`, `neura run` and the debugger refuse it. A section of another version is kept as opaque bytes and read by no tool. Execution never reads the section, so removing it changes nothing but what the debugger refuses.

### Nullability

The optional `OPTN` section tells tools whether a parameter, result, field or global whose source type is a class, interface or `any` type may be nil: `C?` may, `C` never is ([Types](Types)). The image's types do not carry this. An object type is one reference whatever its source type, `nil` is a value of every object type, and type equality, the loader and the validator ignore nullability. An image is therefore not checked for presence: a nil in a position its source type says is never absent traps at its first use as a reference, at every tier, and no compiler pass assumes a reference present from its declared type alone, since the nil proof that removes tests and gives receiver hints reasons only from the tests, stores and allocations of the code itself. The section is metadata for tools: `neura inspect-image` lists it and `neura decompile` prints `L5?` or `L5` from it ([Decompiler](Decompiler#nullability)). `neura build` writes it together with `NAME`, only when the program has such a declaration, and `--no-source-map` omits it. It raises no format version. The loader keeps it as an unknown optional section without reading it, and execution never reads it, so an image without the section, or with a malformed one, runs the same.

All integers are little-endian. The section contains `version:u32` (1), `count:u32`, and that many records `kind:u8, index:u32, sub:u32, nil:u8` in strictly ascending order of `(kind, index, sub)`. `nil` is 1 when the declaration may be nil and 0 when it never is.

| Kind | Declaration | `index` | `sub` |
| --- | --- | --- | --- |
| 0 | Parameter, including a method's receiver, which is never nil | Function | Frame slot of its first word |
| 1 | Result | Function | Zero |
| 2 | Field, own or inherited | Layout | Index of its first word |
| 3 | Global, including a static | Global | Zero |

A declaration of any other type has no record, and a generated function's result has none. A value of several words, an `any` or an optional that is not one word such as `C??`, has its record on its first word, which need not be a reference. A tool reads a version-1 section only after checking every record: the section must fit exactly, each kind and `nil` must be known, each record must name an entity of the image (a function, layout or global below the image's count, a parameter slot below the function's parameter count, a field word below the layout's field count, and zero `sub` for a result or a global), and the records must be strictly ascending. `neura inspect-image` and `neura decompile` refuse an image whose section fails a check, naming the failing record; `neura run` runs it. A section of another version is read by no tool, as if absent.

### Lift hints

The optional `LIFT` section records, for blocks whose graphs have neurons, the typed operations the converter built each graph from ([Execution tiers](NVM#execution-tiers)). It is a hint, never evidence. The loader keeps it as raw bytes without interpreting it, the section raises no format version, and a loader that does not know it skips it. A runtime that uses it proves every hinted form exactly as it proves a form it found itself: regenerating the block from the form must reproduce the block and its graph, and an overflow analysis of the graph must show that reference evaluation cannot overflow and that every output lane is 0 or 1. A hint that does not describe its block's circuit, whether wrong, stale, or malicious, is rejected and never runs. The block then stays on the reference evaluator, unless the runtime's own search finds a form that passes both proofs. The proof relates the form to the circuit; the translation of a proven form into native operations is the runtime's own, and tests check it against the reference evaluator ([Execution tiers](NVM#execution-tiers)). Execution never depends on the section, the decompiler does not read it, and `neura build --no-lift-hints` omits it; so does `neura build --native --no-lift-hints` of an image already built.

All integers are little-endian. The section contains `version:u32` (1), `form_count:u32`, that many forms, `entry_count:u32`, and that many entries `function:u32, block:u32, form:u32` in strictly ascending (function, block) order, where `form` indexes the forms. Blocks with identical forms share one. A form is:

```text
node_count:u32, node[node_count]
flags:u8                      bit 0: shared; bit 1: has a condition; other bits zero
schedule_count:u32, node:u32[schedule_count]
value_count:u32, (lane:u32, node:u32)[value_count]
condition:u32, exit_when_true:u32      only when flag bit 1 is set
dispatch_count:u32, (exit:u32, layout_count:u32, layout:u32[layout_count])[dispatch_count]
```

Each node is `kind:u8, type:u32` followed by its fields: kind 0, a block input, `input:u32` (its position in the block's input list); kind 1, an immediate, `bits:u64` (its slot encoding); kind 2, a unary operation, `op:u8, operand:u32`; kind 3, a binary operation, `op:u8, left:u32, right:u32`; kind 4, a conversion to `type`, `operand:u32`. An operand names an earlier node, so a form is acyclic, and nesting is at most 256 deep. Operator codes 0 through 24 are `!`, `~`, `index`, `neg`, `+`, `+~`, `-`, `*`, `/`, `%`, `==`, `!=`, `<`, `<=`, `>`, `>=`, `&&`, `||`, `&`, `|`, `^`, `<<`, `>>`, `-~`, and `hash`, with the meanings of [Numbers](Numbers) for the operand types; `index` widens a signed or unsigned integer to `uint64` after checking that it is not negative, and `+~` and `-~` add and subtract integers without an overflow check, keeping the result modulo 2^width, as the converter's generated hash loops do. `hash` is the `uint32` value hash of a Boolean, integer, or float operand that `hash_code` returns: a Boolean hashes to 1231 when true and 1237 when false; a float has any NaN replaced by its format's canonical quiet NaN first; a 64-bit value is folded to the exclusive or of its two halves; and a narrower value is extended to 32 bits, with its sign when it is a signed integer. Codes 23 and 24 were added after Neura 0.2.0, whose runtime reads a section that uses either as malformed and ignores it whole, as the next paragraph says; such an image runs there with every block on the reference evaluator or found by search.

Operator code 25, `equals`, takes two floats of the same format and returns a Boolean. It compares the bits after replacing each NaN by the canonical quiet NaN of that format. All NaNs compare equal and the two signed zeros compare unequal. Code 10 (`==`) keeps IEEE comparison. Older runtimes ignore the entire optional `LIFT` section when they encounter code 25 and can still execute the graphs.

A value names the first output lane an exit reads and the node that computes it, in the order the block computes them. In a shared form, a node stands for one computation however often it is used, and the schedule lists the operations in the order the block performs them, including any whose only effect is a check, which fixes the order in which checks fail. The condition chooses between a block's two normal exits: `exit_when_true` is the one taken when it holds. A dispatch form instead lists, for each call exit of a virtual dispatch block, the layouts that select it. A section of another version, or one with any malformed byte (a count beyond the bytes left, an operand that is not an earlier node, an unknown kind or operator, a duplicate lane or exit, entries out of order, or trailing bytes), is ignored whole; an entry that names a function or block outside the image is dropped.

### Non-nil receiver hints

`NILP` holds a nonempty vector of `function:u32, block:u32, exit:u32` triples in strictly ascending order. Each triple names a `ReadTag`, `ReadField`, or `WriteField` state exit with an object receiver in an image of version 1.2 or later. Assembly spells the hint `non-nil-receiver` after the state operation. The section has no effect on the required format version.

The reference interpreter, Tier 2, and Tier 3 may use the hint to omit the separate nil test. Each still performs the heap lookup and replays the original fault path on failure, which distinguishes a nil receiver from an invalid or released handle. Reference type and field initialization checks still apply. The loader drops the entire hint section when any record or the section encoding is malformed, or when its record count exceeds the load limit. Before version 1.2 an optional section with this tag is preserved as opaque data. A runtime can ignore the section without changing execution, and an incorrect hint cannot turn a nil access into a successful one. `--no-nil-check-elision` omits the section.

## Writer and loader requirements

The writer emits a stable section order and assigns table indices deterministically for identical build inputs, options, and target versions. It derives layout, function, and block order from deterministic lowering order. It writes no timestamps, padding bytes, or host addresses. Executable sections carry no build-machine paths. Debug paths use an explicit build policy. Unknown data, unsupported source operations, and values outside format limits produce a build error.

The loader bounds counts and byte ranges before allocating or decoding. It rejects truncated records, invalid enum tags, invalid UTF-8, duplicate directory tags, overflowing offset arithmetic, graph cycles, bad references, and ill-typed input and exit bindings. It validates layouts and inherited prefixes, continuation targets, the entry signature, and the shape of every state operation. Runtime checks cover data-dependent failures such as an invalid exit selector, uninitialized values, overflow during graph evaluation, bounds errors, and invalid handles. Invalid images fail before any host import is invoked.

A conformance suite includes executable byte fixtures and rejected images, including truncations and incompatible profiles. The graph evaluator's tests cover output encoding and checked arithmetic. Execution tests cover both branches of conditional effects, call and return continuations, independent object instances, and captured stdout. Determinism tests compare repeated image builds and repeated execution against the same host trace.
