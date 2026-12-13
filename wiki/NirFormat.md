<!-- Generated from docs/NirFormat.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# NeuraIR file format

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

A `.nir` file holds a NeuraIR program as lowered, before optimization. `neura emit-ir <file.nra>... -o <file.nir>` writes one, and `neura build <file.nir> -o <file.nvr>` builds from it with the same verification, optimization, and conversion as a build from source. Source can also [import modules from it](Modules#prebuilt-neurair-modules). The reader and writer are in [`src/neura-ir/nir_format.cpp`](https://github.com/libneura/neura/blob/main/src/neura-ir/nir_format.cpp).

The file records every field of the in-memory program: symbols with their kinds, names, owners, inheritance and override links, types, parameters, generics, bounds, flags, and attributes, plus every body with its regions, operands, symbol references, literal text, type arguments, and source spans. A file that is written and then read yields a program equal to the original in every field. As a result, a build from `.nir` produces the same image bytes as a build from source. An optional type `T?` is the library's enum `Optional<T>` in a `.nir` file, whatever its payload: the one-word form of an optional class, interface or `class` reference, with `nil` for the absent value, is chosen at specialization, after the file is read, so a module built from `.nir` and one built from source get the same layout. The human-readable listing printed by `neura emit-ir` without `-o` is a separate interface.

Regenerate prebuilt NeuraIR with the current SDK when moving to the ownership rules in 0.3.0. An earlier artifact may embed application or standard library bodies that retain an activation array, return a frame borrow, or construct an escaping environment implicitly. The current compiler checks those bodies during linkage and specialization. Executable NVR images retain their versioned runtime semantics.

The `MakeClosure` operation's existing text field records explicit construction. An empty string denotes a bare lambda or named function value. `$bound` denotes a bare bound method, `$new_func` and `$new_bound` denote explicit ownership, `$task_closure` denotes the compiler's task wrapper, and `$iterator` denotes a bare generator expression (NeuraIR 1.14, [Revision 1.14](#revision-114-cleanup-and-generators)), whose escape with captures is `E0479`; `new iterator` is `$new_func`. Specialized storage analysis uses the same form as lowering and derives lexical lifetimes from the body.

## Released versions

Neura 0.3.0 released NeuraIR 1.0 through 1.15. Neura 0.3.1 added the revisions 1.16 through 1.24 one feature at a time. Of those versions, only 1.24 is supported. Revision 1.25 adds [module interfaces](#revision-125-module-interfaces) and the law extensions below, revision 1.26 adds [compile-time evaluation](#revision-126-compile-time-evaluation), and revision 1.27 adds [full-stack applications](#revision-127-full-stack-applications). The definitions of 1.16 through 1.23 changed while 0.3.1 was developed, and only its development builds wrote files of them, so two files of the same intermediate version need not mean the same thing.

- A writer emits the earliest version that can encode the program when that version is 1.15 or earlier, 1.24 for features through 1.24, 1.25 when a feature of 1.25 needs it and 1.26 when a feature of 1.26 does. It never writes 1.16 through 1.23. A program that needs nothing after 1.15 keeps the version and the bytes it had.
- A reader accepts 1.0 through 1.15, 1.24, 1.25, 1.26 and 1.27. It refuses a file of 1.16 through 1.23 by its version, before it reads anything else: `NeuraIR format 1.20 was written by a development build of Neura 0.3.1 and is not supported; rebuild the artifact from source`. A file newer than 1.27 is refused with `NeuraIR format 1.28 is not supported; this reader accepts 1.0 through 1.15, 1.24, 1.25, 1.26 and 1.27`. Linking a prebuilt module reports either as E0706.
- The sections [Revision 1.16](#revision-116-laws) through [Revision 1.23](#revision-123-value-records) define parts of 1.24; none of them was released as a version of its own. Where a section says that a file needs one of those revisions, the file is written as 1.24, and a gate of the form "requires NeuraIR format 1.20" refuses the construct in a file of a released version before it.

## Encoding

All minor versions use the conventions of [NVR](NVR#encoding-and-compatibility). Integers are fixed-width and little-endian. Records have no padding, and a `vector<T>` is a `u32` count followed by its elements. `text` is a byte vector. A symbol reference is a `u32` index into the symbol table, and `0xffffffff` marks an absent reference where the field is optional.

| Field | Type | Contents |
| --- | --- | --- |
| Magic | 4 bytes | ASCII `NEIR` |
| Major | u16 | 1 |
| Minor | u16 | 0 through 15, 24 or 25 ([Released versions](#released-versions)) |
| Files | vector<text> | Source paths used by spans, in order of first use: symbols first (each symbol's span, then the spans in its attributes), then bodies depth first |
| Symbols | vector<Symbol> | The symbol table in symbol-index order |
| Bodies | vector<Body> | Bodies in program order |
| Static constants | vector<StaticConstant> | Present starting with 1.6 |
| Laws | tagged vector<Law> | Optional from 1.16 after the native library and optional named payload table |
| Nil summaries | tagged declarations and results | Only in 1.16 to 1.21, after the law table, if present, which the reader refuses; malformed in 1.24 ([retired](#revision-122-no-class-hooks)) |
| Non-nil uses | tagged vector<NonNilUse> | Only in 1.16 to 1.21, after the other tables, which the reader refuses; malformed in 1.24 |

The reader accepts versions 1.0 through 1.15, 1.24, 1.25, 1.26 and 1.27 ([Released versions](#released-versions)). In a file older than 1.21, a class, interface or `any` type is read as its optional ([Revision 1.21](#revision-121-never-absent-types)). The writer emits the earliest version that can encode the program, or 1.24 when that version is after 1.15 and before 1.25. Version 1.1 adds loop latches and operation tags 31–33. Version 1.2 adds tuple types, enum payloads, aggregate and selection operations, comparison chains, and bitwise spellings on existing unary and binary nodes. Version 1.3 adds structural function types, generic enum applications, interfaces and intersection bounds, library and host bindings, nil references and class operations, universal value members, and text, float bit access, and message-trap operations. Version 1.4 adds repeated collection allocation, class static scopes and qualified static field access, and statements before a scoped value's result. Version 1.5 adds guarded static initialization using the existing operations. Version 1.6 preserves source linkage signatures and prepared static constants. Version 1.7 adds primitive reference layouts and operation tag 60. Version 1.8 adds host callbacks: a library function with a body and a host binding is a callback that the runtime calls back (NVR `CALB`). It also adds a trailing native library record after the static constants: a `u8` presence flag, then the target triple as text, the shared object as a byte count and bytes, and the symbol names as a counted list of text. A build copies the record into the image's `NATV` section. The reader rejects features newer than the file's declared version. Version 1.9 adds the task operations and the poll bit ([Revision 1.9](#revision-19-tasks)). Version 1.10 adds symbol attributes and deferred initialization ([Revision 1.10](#revision-110-symbol-attributes-and-deferred-initialization)). Version 1.11 adds the class hook attributes ([Revision 1.11](#revision-111-class-hooks)). Version 1.12 adds scoped returns and bounded `any` ([Revision 1.12](#revision-112-matching)). Version 1.13 adds static conformance calls ([Revision 1.13](#revision-113-conformance-calls)). Version 1.14 adds the cleanup, pending and yield operations and the attribute `generator.resume` ([Revision 1.14](#revision-114-cleanup-and-generators)). Version 1.15 adds the 0.3.0 expression operations ([Revision 1.15](#revision-115-expression-operations)). Version 1.16 adds [laws, reference nil summaries, and narrowing facts](#revision-116-laws). Version 1.17 adds the [pointer storage operation and managed view failures](#revision-117-managed-pointer-storage). Version 1.18 adds the [shared pointer object storage operation](#revision-118-shared-pointer-storage). Version 1.19 adds the [soft pointer cell registration](#revision-119-soft-pointer-cells). Version 1.20 adds [starting host bindings and the started-request scheduler calls](#revision-120-started-host-requests). Version 1.21 makes class, interface and `any` types [never absent](#revision-121-never-absent-types). Version 1.22 is the version without [class hooks](#revision-122-no-class-hooks) and without the nil tables of 1.16. Version 1.23 adds [value records](#revision-123-value-records). Version 1.24 adds the [type kind `char`](#revision-124-characters). Version 1.25 adds [module interfaces](#revision-125-module-interfaces). Version 1.26 adds [compile-time evaluation](#revision-126-compile-time-evaluation). Version 1.27 adds [full-stack applications](#revision-127-full-stack-applications). Neura 0.3.1 retires the user-defined object cast without a new version: it writes no new field, and the reader refuses a symbol whose linkage sets the retired bit 2, with the reason to rebuild the library from source ([Records](#records)). A conversion is a `Convertible<T>` conformance, which existing fields carry: each alternative of a class's `convert` is an overload branch whose `overrides` reference leads, through the base alternatives it overrides, to the requirement of `Std.Core.Convertible`.

### Records

| Record | Fields in order |
| --- | --- |
| Span | `file:u32` (index into Files, or `0xffffffff` for no file), `line:u64`, `column:u64`, `offset:u64`, `length:u64` |
| Type | `kind:u8`, `name:text`, `symbol:u32` optional, `arguments:vector<Type>` |
| Symbol | `kind:u8`, `name:text`, `span:Span`, `owner:u32` optional, `base:u32` optional, `overrides:u32` optional, `type:Type`, `parameters:vector<u32>`, `generics:vector<u32>`, `has_bound:u8`, `bound:Type` (present only when `has_bound` is 1), `flags:u8`, `payload_types:vector<Type>` (present when flag bit 4 is set) |
| Node | `op:u8`, `type:Type`, `span:Span`, `symbol:u32` optional, `text:text`, `operands:vector<Node>`, `body:vector<Node>`, `alternative:vector<Node>`, `type_arguments:vector<Type>` |
| Body | `owner:u32`, `instructions:vector<Node>` |
| StaticConstant | `field:u32`, `value:Node` |

Symbol flags are bit 0 exported, bit 1 constant, bit 2 external, and bit 3 has a body. Starting with 1.2, bit 4 indicates a nonempty vector of payload types in declaration order. Only variant symbols may declare payload types. Version 1.3 adds bit 5 for a host binding, bit 6 for a library file identity, and bit 7 for interface links or additional bounds. When set, these bits add fields after the optional payload vector, in flag order:

- Host binding: service name as `text`, then version as `u32`. From 1.20, bit 31 of the version word marks a starting binding, and its success type follows as a `Type` ([Revision 1.20](#revision-120-started-host-requests)).
- Library file identity: nonempty library-relative path as `text`.
- Interfaces and additional bounds: two `vector<Type>` fields, in that order. The first holds implemented or extended interface applications. The second holds the bounds after the first `bound` field. At least one vector is nonempty.

In 1.6, each symbol ends with a `u8` linkage flag after the other optional fields. Bits 0–1 encode fixed arity (0), typed variadic (1), or untyped variadic (2). Bit 2 marked a user-defined object cast (`let.as`) until 0.3.1, which retired the declaration; a reader refuses a symbol that sets it, so a library that declares one is rebuilt from source, where a conversion is a `Convertible<T>` conformance. Bit 3 marks an overload branch and adds a required symbol reference to the first branch. Bit 4 marks a singleton class and adds a required reference to its value. References follow in bit order. In 1.10, bit 5 marks a nonempty attribute vector after the references ([Revision 1.10](#revision-110-symbol-attributes-and-deferred-initialization)). A prepared static constant records the typed value available at compile time without running its class's initializer.

Earlier artifacts still build directly. When imported into new source, a variadic function from an older project artifact exposes its packed array signature. Rebuild the library to restore variadic calls or expose a static constant whose value was erased during older lowering.

The synthetic `$static` module is a class or interface's static scope.
It owns shared global fields, receiver-free functions, and nested type
declarations independently of the enclosing class's generic parameters.
A static field load or store may carry an object qualifier as an operand
of its `load` node. The qualifier evaluates before the field access and
the value is discarded.

In 1.5, a private, receiver-free `$static_init` function in the static
scope sets a per-type flag before calling dependency initializers and
storing the type's field values. This function may store to static constants
owned by the same scope. Earlier NIR files retain their encoded startup
order when built. A static field of an optional type without an initializer
is not stored there: the static scope's own body keeps its `initialize` with
the `None` of its type, and the converter gives the field's image globals
that value as constants, so the field is absent from load and never waits
for `$static_init`. A field written `= nil` is stored by `$static_init` as
any other initializer is.

The tags follow the declaration order of the enumerations in [`src/neura-ir/ir.hpp`](https://github.com/libneura/neura/blob/main/src/neura-ir/ir.hpp):

| Enumeration | Tags |
| --- | --- |
| Type kind | 0 void, 1 bool, 2 string, 3 integer, 4 float, 5 array, 6 list, 7 object, 8 type parameter, 9 module, 10 enum, 11 callable, 12 tuple (1.2), 13 any (1.12), 14 char (1.24), 15 record (1.23), 16 table (1.25), 17 module handle (1.25) |
| Symbol kind | 0 file, 1 module, 2 class, 3 alias, 4 import, 5 field, 6 function, 7 parameter, 8 local, 9 global, 10 type parameter, 11 enum, 12 variant, 13 interface (1.3), 14 law (1.16) |
| Operation | 0 initialize, 1 store, 2 load, 3 reference, 4 receiver, 5 field, 6 index, 7 collection, 8 integer, 9 float, 10 string, 11 boolean, 12 unary, 13 binary, 14 short circuit, 15 call, 16 virtual call, 17 external call, 18 base initialize, 19 allocate, 20 length, 21 append, 22 remove at, 23 return, 24 block, 25 branch, 26 loop, 27 break, 28 continue, 29 destroy, 30 discard. In 1.1, 31 convert, 32 collection version, 33 fail. In 1.2, 34 tuple, 35 project, 36 enum construct, 37 enum tag, 38 enum project, 39 comparison chain, 40 scoped value, 41 select value. In 1.3, 42 make closure, 43 call closure, 44 text length, 45 text byte at, 46 text slice, 47 text from UTF-8, 48 text equal, 49 reinterpret float, 50 trap message, 51 nil, 52 class hash, 53 class text, 54 class is, 55 class cast, 56 value equals, 57 value hash, 58 value text. In 1.4, 59 repeat collection. In 1.7, 60 reference place. In 1.9, 61 task scope, 62 spawn, 63 scheduler call. Ordinals 64 and 65 are retired: they were the in-memory class hook events, no file holds them, and the reader refuses them. In 1.12, 66 any pack, 67 any tag, 68 any unpack. In 1.13, 69 conformance call. In 1.14, 70 cleanup, 71 pending, 72 yield. In 1.15, 73 concat text, 74 type of. Ordinal 75 is reserved for the in-memory `reflect` operation, which exists only inside specialization ([reflection](https://github.com/libneura/neura/blob/main/docs/design/Reflect030.md#lowering)) and is never written. In 1.17, 76 retain Cell storage. In 1.18, 77 retain object storage. In 1.19, 78 register soft cell. |

Adding an operation, symbol kind, or type kind changes these tables and requires a new format version. Region order is evaluation order. A short-circuit node keeps its right operand in `body`. A branch keeps its arms in `body` and `alternative`. A loop keeps its condition as its operand, its statements in `body`, and, in 1.1, its latch in `alternative`: statements that run after the body and on `continue`, before the condition. A convert node changes its operand to the node's type. A collection-version node reads a list's structural version as `uint64`. A fail statement ends the run with the failure its text names; the value `iteration` is a list modified during for-each. Version 1.17 also permits `view-bounds` and `stale-list-view` in the trusted pointer library. The value `absent-optional` is the unwrap of an absent optional (`e as T` on `T?`); its one type argument is the optional type, and the failure is `absent optional value`. Specialization, which makes an optional of a class or interface reference one word, rewrites its unwrap's text to `absent-reference`, the failure of a nil reference, so the reason is chosen in NeuraIR and the converter only emits it. It also tests every other read of the present reference of such an optional, the projection of its `Some`, against `nil`, and fails with `absent-reference` there: nothing an artifact holds, a projection that no test guards included, puts `nil` into a value of a class or interface type. The unwrap, whose own test is the statement right before its projection on the same local, keeps that one test. Optimization removes a projection's test where an earlier test of the same unchanged value decides it. `absent-reference` never appears in a `.nir` file: a file that holds it, like one that holds `nil` of a class or interface type anywhere but as an operand of a comparison of references (`===`, `!==`, `==` or `!=`), is refused as an invalid artifact (E0706). A `nil` of any other type, a type parameter included whatever its bound, is invalid NeuraIR: an absent `T` is the `None` of `T?`. It changes no format version: a reader that predates it refuses the program in verification, naming the unknown failure.

A repeat-collection node takes a `uint64` length and an element value. It evaluates them in order and initializes every element of a new array or list of its result type to that value.

In 1.7, operation 60, `reference_place`, binds a primitive reference. Its symbol identifies the mutable referent, its single operand describes the place, and its result type names the compiler-provided reference layout for that primitive. A layout is an object type named by the resolved primitive with an `&` prefix. The compiler materializes the shared cells after linking, before specialization. References use ordinary object operations in the executable image. From 1.23 a layout may also name a record, and two more shapes occur. A `reference_place` without a symbol borrows an element of an array or a list, or a record's component: its operand is the `index` or `project`/`field` place, and its type is the record's layout. The layout of a type parameter's `&T` carries the referent as its one type argument, and its file is `<reference:T n>`, numbered because two type parameters may share a name; a file that names one needs 1.23. Specialization replaces such a layout with the layout of the type argument, so an image holds none. The index of a `project` node, and each index of an enum construction's field order, is written in decimal digits without a sign, spaces or a leading zero; a reader refuses any other spelling of an index, `01` among them, as it refuses an index out of range.

Type names in `.nir` files are those lowering writes. Integer types are spelled by their sized names; files written before `int` and `byte` became aliases may still spell them `int` and `byte`, and the backend reads those as `int32` and `uint8`.

A tuple type stores its ordered element types in `arguments`. Tuple construction evaluates its operands in order. Tuple projection reads a field by its zero-based decimal `text` index. Enum construction names a variant in `symbol` and evaluates its operands in written order. Its `text` is empty for positional payloads, or a comma-separated permutation of field indices for named payloads. Enum tag reads the unsigned 32-bit discriminant: the tag word of an enum with payloads, or the value of a fieldless enum, which is its discriminant (a table lookup reads its key so, [Revision 1.25](#revision-125-module-interfaces)). Enum projection names the variant and a decimal field index. Scoped values execute local statements before evaluating the final expression in `body`. Those statements can initialize only local bindings and can transfer control only within the scoped value, except that from 1.12 a return leaves the function ([Revision 1.12](#revision-112-matching)). A select-value node evaluates its Boolean operand, then evaluates the sole expression in either `body` or `alternative`. A comparison chain initializes its subject in the first item in `body`, then evaluates its Boolean result in the second.

Structural callable types have an absent `symbol` and carry their parameter types followed by the result type. A closure constructor names its capture initializer in `symbol`, stores capture expressions in `operands`, and carries the capture layout's generic arguments in `type_arguments`. A call closure evaluates its function value, then its arguments. Specialization lowers both operations to allocation and virtual dispatch. Enum types carry the application arguments, while enum construct and project nodes continue to name the declaration's variant. Specialization remaps both the enum and variant symbols.

A virtual call names the declared member in `symbol` and takes the receiver as its first operand. The member it runs is the one the receiver's class or module selects by name among exported members, unless the named member is not exported: then the call runs that member, whatever the receiver ([private members](Polymorphism#private-members)). The symbol's exported flag, bit 0 of its flags, decides which. This is a rule of the call's meaning, not of the encoding, so no version adds it: every version reads the same bytes, a file written before the rule gets it when it is built, and an image built by an earlier compiler, which a 0.3.0 runtime executes, keeps the selection that compiler made.

`nil` has a reference type and no operands. A class test takes one reference and names the target in its sole type argument. A class cast takes the reference and uses the node result type as the target. Value members use the first operand's type after specialization to select scalar, aggregate, or class behavior.

### Revision 1.9: tasks

Version 1.9 adds three operations for [concurrency](Concurrency) and a poll flag. All three operations are in the table above.

| Operation | Region | Fields |
| --- | --- | --- |
| Task scope (61) | A statement. Its statements are in `body`; `operands` and `alternative` are empty. | `symbol` is the constant `uint64` local that receives the scope's identity for a `scope (name)` handle, or absent. `text` is empty. Every exit from `body`, including `return`, `break`, and `continue`, first waits for the tasks the scope owns. It can appear only in a function body. |
| Spawn (62) | An expression of type `uint64`, the task identity. | One operand: the function value of no arguments that the task runs (a make-closure node, or after specialization the allocation of its capture layout). `symbol`, `text`, `body`, and `type_arguments` are empty. It must be inside a task scope of the same body, and the function value must return a value. |
| Scheduler call (63) | An expression whose type is the operation's result. | `text` names the operation: `select`, `select+default`, or an entry of the operation table of `src/neura-ir/scheduler_ops.hpp` (for example `join`, `channel.send`, `scope.cancel`, or `transfer.check`). `symbol` is absent. `operands` are the arguments in evaluation order. `type_arguments` holds one type for `channel.open`, the channel's element type, and none otherwise. A select's operands are its arms: a `uint32` literal kind (0 receive, 1 send, 2 join, 3 timer wait, and from 1.20 4 request wait) followed by that kind's operands. |

A **poll** is stored in bit 7 (`0x80`) of the operation byte of a loop, call, virtual call, or call-closure node; the reader rejects it on any other operation. It counts one language operation toward the running task's quantum, on a loop each time its back edge is taken and on a call when the call is made. Lowering sets it on every such node of a program that contains a spawn, and the flag is recomputed after specialization, so a module compiled alone carries none.

A file is written as 1.9 only when a body contains a task scope, a spawn, a scheduler call, or a poll; any other program keeps the earliest version that can encode it, and its bytes are unchanged. A 1.8 reader rejects a 1.9 file with `NeuraIR format 1.9 is not supported; this reader accepts 1.0 through 1.8`, and a 1.9 reader reads every earlier file. A build from a 1.9 file produces the same image bytes as a build from the source that wrote it, including the `TRNS` table.

### Revision 1.10: symbol attributes and deferred initialization

Version 1.10 adds two things that the features of Neura 0.2.0 need to keep in NeuraIR: typed attributes on symbols, and a declaration of a local without a value.

#### Symbol attributes

An attribute is a registered fact about one declaration: a `u16` identifier and a payload. [`src/neura-ir/attributes.def`](https://github.com/libneura/neura/blob/main/src/neura-ir/attributes.def) is the registry, and [`src/neura-ir/attributes.hpp`](https://github.com/libneura/neura/blob/main/src/neura-ir/attributes.hpp) is the API that attaches, finds, and checks attributes. A symbol keeps its attributes in the order they were attached, and the file keeps that order.

Bit 5 (`0x20`) of a symbol's linkage flag marks the attributes. They follow the overload and singleton references as a `vector<Attribute>` with at least one element.

| Record | Fields in order |
| --- | --- |
| Attribute | `id:u16`, `value:Value` |
| Value | `kind:u8`, then the payload of that kind |

| Value kind | Payload |
| --- | --- |
| 0 bool | `u8`, 0 or 1 |
| 1 signed | `u64`, a two's complement 64-bit integer |
| 2 unsigned | `u64` |
| 3 text | `text` |
| 4 symbol | `u32`, a required symbol reference |
| 5 type | `Type` |
| 6 span | `Span`, whose file index refers to the Files table |
| 7 list | `vector<Value>` |

Each registered attribute has a stable identifier, the symbol kinds that may carry it, a rule for whether one symbol may carry it more than once, and a payload schema. A schema uses these letters: `b` bool, `i` signed, `u` unsigned (`uN` also requires a value of at most `N`), `t` text, `s` symbol, `y` type, `p` span, `a` any literal (bool, signed, unsigned, or text), `*X` a list whose items all match `X`, and `[X Y ...]` a list of exactly those items in order.

| Id | Name | Carried by | Repeats | Schema | Payload |
| --- | --- | --- | --- | --- | --- |
| 1 | `tag` | every kind except file | yes | `[u65535 t *[t a] p]` | A source tag ([Tags](Tags)): its identifier in the tag registry (`src/neura-ir/tags.def`), its name as written, its arguments as pairs of an argument name (empty when positional) and a literal value, and its span. The compiler writes each argument under its parameter's name, a repeated parameter as one pair per value, a floating-point number or a name as text, and a warning as its code |
| 2 | `accessor.get` | field | no | `s` | The field's hidden getter function |
| 3 | `accessor.set` | field | no | `s` | The field's hidden setter function |
| 4 | `accessor.of` | function | no | `[s u1]` | On a hidden accessor function: the field it serves, and 0 for a getter or 1 for a setter |
| 5 | `binding.last` | local, field | no | `b` | A `last` binding. True when it is declared without an initializer |
| 6 | `class.anonymous` | class | no | `[b t p]` | An anonymous class: whether it is structural (fields only), its name (its canonical structural signature, such as `class(x: int32)`), and the occurrence's span, or for a structural class the start of its generated file; written by earlier compilers only ([Anonymous classes](#anonymous-classes)) |
| 7 | `kernel.binding` | function | no | `[t u4294967295]` | A function implemented by a built-in C kernel: the kernel's name and ABI version |
| 8 | `inline.directive` | function | no | `u2` | The optimizer's inlining directive: 0 automatic, 1 always, 2 never |
| 9 | `synchronized` | function | no | `b` | A method that runs under its instance's guard: one marked `synchronized`, an exported method of a class marked `synchronized`, or an accessor of a class with synchronized methods ([Concurrency](Concurrency#81-monitors)) |
| 10 | `class.shareable` | class | no | `b` | A monitor by its declaration: a class with synchronized methods whose exported methods are all synchronized, whose exported fields are `last` or `const` of an immutable type or have accessors, and whose base is such a class. The linked program shares its instances between tasks when the rules that depend on the whole program also hold ([Concurrency](Concurrency#81-monitors)) |
| 11 | `host.effects` | function | no | `[b b b b]` | The contract of a host binding, which has no body to summarize: whether a call may allocate, may trap, may use the scheduler, and may retain its arguments, as the standard library declares with `.HostEffects` ([Tags](Tags#hosteffects)). A host call is always a host request, so the record has no field for it. A binding without it is unknown in every fact of an [effect summary](IrOptimization#effect-summaries). It is a function's own declaration, not a recorded summary: a function with a body is always summarized from its body |
| 12 | `parameter.default` | parameter | no | `[u5 a]` | A constant default of the parameter ([Core language](CoreLanguage#default-values)): a kind and a literal. Kind 0 is a Boolean, 1 a signed integer, 2 an unsigned integer, 3 a float, whose literal is the value's encoding at the parameter's width as an unsigned integer, 4 text, and 5 `nil`, whose literal is false. On an optional parameter `T?`, kinds 0 to 4 are a constant of `T`, at `T`'s width, and the caller passes it lifted. A caller that leaves the parameter out passes this value |
| 13 | `parameter.default.variant` | parameter | no | `s` | A default that is an enum variant without payload. For an instance of a generic enum, such as `Optional<int>.None`, it names the variant of the generic enum, as an enum reference in a body does; specialization maps it to the variant's copy in the parameter's enum instance. On an optional parameter `E?` a variant of `E` is a present value, which the caller passes lifted; specialization maps it in `E`'s instance |
| 14 | `function.extension` | function | no | `b` | An extension function, which a file or module that enables its module's set may call as a member of its first parameter's type ([Modules](Modules#extension-sets)). The value is true |
| 15 | `hook.get` | class | no | `s` | Retired ([Revision 1.22](#revision-122-no-class-hooks)). The hidden function of the class's `get` hook clause ([Revision 1.11](#revision-111-class-hooks)) |
| 16 | `hook.set` | class | no | `s` | Retired. The hidden function of the class's `set` hook clause |
| 17 | `hook.of` | function | no | `[s u1]` | Retired. On a hidden hook function: the class that declares the clause, and 0 for `get` or 1 for `set` |
| 18 | `class.record` | class | no | `s` | A [record](Types#records): its generated constructor |
| 19 | `property.requirement` | function | no | `[t u1]` | On a bodyless `$get_<name>` or `$set_<name>` of an interface: the [property requirement](Polymorphism#interface-properties) it declares, by the property's name, and 0 for get or 1 for set |
| 20 | `accessor.virtual` | function | no | `b` | A hidden accessor that is a [virtual slot](Polymorphism#virtual-accessors), which a subclass may override. The value is true |
| 21 | `static.implements` | function | yes | `[s y]` | A static function that implements a [static requirement](Polymorphism#static-interface-requirements): the requirement, and the class or primitive whose declaration lists the conformance |
| 22 | `generated` | function, class, module | no | `[t p]` | The generator name (`record`, `property.adapter`, `derive:json.codec`, `route`, `endpoint.web`, `endpoint.server` or `endpoint.desktop`) and the span of the declaration that caused it |
| 23 | `generator.resume` | function | no | `s` | The `$resume` method of a generator's state class: the field that holds its resume index ([Revision 1.14](#revision-114-cleanup-and-generators)). Only such a function contains `yield` operations. |
| 32 | `ui.factory` | function | no | `s` | The string constant containing the canonical descriptor of an HTML factory. The function reads the constant as ordinary data |
| 34 | `function.mut` | function | no | `y` | A `mut` method of a [record](Types#records) (NeuraIR 1.23): the borrow box type `&R` through which it receives the caller's place. Before records are erased the method's receiver is a store destination; after, its first parameter has this type. A file older than 1.23 that carries it is rejected |
| 33 | `field.default` | field | no | `b` | An instance field that has a value at its declaration: a field initializer, or the default of a [header](Types#class-headers) component. The value is false when that value is `nil`, the `None` of the library optional, and true otherwise, also for the `None` variant of another enum. Reflection lists it as `FieldInfo.has_default`, and the value as `FieldInfo.default_not_nil`, by which the JSON codecs write an absent optional field whose default is not `nil` as `null`; and the reflective JSON codec does not require the member of such a field ([Stdlib](Stdlib-Design#22-stdreflect)). A field of a file written before the attribute carries none, so its member is required |
| 35 | `module.requirement` | global or alias | no | `b` | A required value or type in an open module (1.25). |
| 36 | `module.public_type` | declaration | no | `y` | Public type of an erased opaque binding (1.25). |
| 37 | `comptime.value` | global | no | `s` | Helper holding a compile-time value (1.26). |
| 38 | `comptime.only` | function | no | `b` | Available only during compilation (1.26). |
| 39 | `comptime.template` | declaration | no | `t` | Source of a function or type template (1.26). |
| 40 | `comptime.types` | function | no | `*y` | Result types of a compile-time function (1.26). |
| 41 | `comptime.snapshot` | global | no | `*[t y *s *y u]` | Evaluator data of a compile-time value (1.26). |
| 42 | `comptime.instance` | class, interface, enum | no | `[s *[y *s]]` | Template and arguments of a nominal instance (1.26). |
| 50 | `module.comptime` | global | no | `b` | A `comptime` requirement of an open module (1.25). |
| 51 | `module.digest` | module | no | `t` | Contract identity (1.25). |
| 52 | `module.public_payload` | enum variant | no | `*y` | Public types of the variant's payloads (1.25). |

A call that omits a nil default records `$default_nil` as the text of the generated Nil operand. This distinguishes the default from an explicitly written nil. Earlier writers give only the omitted literal the span of the entire call.

Identifier 0 is reserved, and identifiers are never reused. A new attribute takes the next free identifier and is added to this table. Registering one does not require a new format version: the version describes the encoding, and a reader that predates an identifier rejects the file as it rejects any unknown identifier.

The reader rejects an unknown identifier, an unknown value kind, a bool other than 0 or 1, an absent or out-of-range symbol reference, an attribute on a kind of symbol that the registry does not allow, a repeat of an attribute that does not repeat, and a payload that does not match its schema. The [NeuraIR verifier](IrOptimization#neurair-verifier) applies the same registry rules to programs built in memory. It also checks the following:

- Symbol references in payloads exist.
- A field's `accessor.get` or `accessor.set` names a function of the same owner, and that function's `accessor.of` names the field with the matching kind. The reverse also holds.
- `synchronized` marks a function owned by a class.
- A kernel binding names a kernel.
- `host.effects` marks a function bound to a host service that has no body. The reader rejects the same: a contract on a function with a body, on a kernel, or on a function that is no host binding.
- A `function.extension` marks a function with at least one parameter.
- `class.record` names the `init` of its class. A field of the class declared `let` is not `binding.last`; every other field is, and the record's value is replaced as a whole through its place.
- `property.requirement` marks a bodyless `$get_<name>` or `$set_<name>` of an interface, with no parameter or one.
- `accessor.virtual` marks a hidden accessor with a body. An accessor that overrides another serves the field that the one it overrides serves, and a property adapter (`generated` with `property.adapter`) serves a field without accessors, which does not name it.
- `static.implements` names a bodyless static function of an interface, and marks a static function with a body and as many parameters.
- `generated` names one of the three generators.
- A `parameter.default` or `parameter.default.variant` belongs to a parameter of a function without a variadic parameter, and its value is a value of the parameter's type: a literal of the kind and width the type names, `nil` for a class or interface, or a variant of the parameter's enum without payload. On an optional parameter `T?` it may instead be a literal or a payload-free variant of `T`, which a call lifts. A `nil` default is read but is no default, since a class or interface type is never absent: a call that omits its argument is E0407. The `nil` default of an optional parameter is its `None`, a `parameter.default.variant`.

Linking a prebuilt module renumbers the symbol references, types, and span files in attributes, as it does for the symbol's own fields. Two definitions coalesce only when their attributes are equal. An embedded standard library definition links against the installed one only when its attributes, its 1.6 linkage fields and its payload names are the installed one's, whatever the version of the file that embeds it. Specialization copies the attributes of every symbol it copies. A reference to a member of the generic class then names the instance's copy, which specialization creates if needed. A reference to a parameter or local of the copied function names its copy.

Only `synchronized` and `class.shareable` change the executable image, and only in a program that spawns a task: a synchronized method then takes its instance's guard, and the layout of a shareable class is marked transferable ([Concurrency](Concurrency#81-monitors)). That depends on the whole linked program, as polls do, so a module compiled alone is unaffected until it is linked into such a program. No other registered attribute changes the image; a `tag` attribute such as `.Pure` is a checked promise, and the optimizer infers the properties it uses whether or not a tag is present. A build from source and a build from the `.nir` file it wrote produce the same image bytes.

#### Anonymous records

The frontend writes an [anonymous record](Types#anonymous-records) type as an instance of a generic record, one per set of field names, with no new symbol kind, attribute or operation. For the field names `x` and `y` (sorted by their bytes), it declares a generated file symbol, with no library path, named `<anonymous record x, y>`, holding one record (a class with `class.record`) named `record (x, y)` with one type parameter per field, `$x` and `$y`, one `last` component per field, `x: $x` and `y: $y`, in that order, and the header constructor of a record. Every span of the file and of everything in it is line 1, column 1, offset 0, length 0 of the generated file, and nothing in it depends on a field's type or on the module that writes it. The type `record (y: string, x: int)` is that record applied to `<int32, string>`; after specialization, its instance is named by the type's text, `record (x: int32, y: string)`. A program and the prebuilt modules it links therefore declare the same file for the same field names, and linking pairs it like any file that two artifacts share.

#### Anonymous classes

Anonymous classes are retired from the language ([E0298](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0298.md)) and the frontend no longer writes them; this describes what earlier artifacts hold. The frontend wrote an anonymous class as an ordinary class symbol with `class.anonymous`. A class written with methods, a constructor, accessors, `const` or `last` fields, a base, or interfaces belongs to the module or file that encloses the body, is named `class(<fields>)@<file name>:<line>:<column>`, and its attribute holds false and the span of the body.

A structural (fields-only) class is identified by its fields, wherever they are written, so it belongs to no source file. The frontend declares it in a generated file symbol of its own, with no library path, named `<anonymous class H>`, where `H` is 16 lowercase hexadecimal digits of the 64-bit FNV-1a hash of a canonical description of its fields: their order, names, and types, with a declared class or enum identified by the path or library path of its file and its qualified name, never by a symbol number. The file has the class as its only child, and the class's fields as the class's children, in order. Every span of the class, its fields, and its attribute is line 1, column 1, offset 0, length 0 of the generated file, and the class is named `class(<name>: <type>, ...)`. A program and the prebuilt modules it links therefore declare the same file for the same fields, and linking coalesces it like any file that two artifacts share. Tools that label source files skip a file whose name begins with `<`.

#### Deferred initialization

An `initialize` node (operation 0) with no operand declares a local without a value. Its `symbol` is the local, its `text` is empty, and it has no regions. The local's slot exists from the declaration on, and holds no value until the first `store` to it. A read before that store traps with an uninitialized slot. The runtime tracks this state per frame, so it does not reset when the declaration runs again in a later loop iteration.

The verifier checks the structure:

- The target is a local, not a field or global. A deferred field has no `initialize` at all.
- The local carries `binding.last` with the value true. A binding with that value has no `initialize` with a value.
- A store to such a binding is allowed even when the binding is constant.
- A primitive reference cannot bind to such a binding.
- A comparison chain's subject is not deferred.
- The usual scoping rules apply: the declaration puts the local in scope, and a load outside that scope is rejected.

The verifier does no flow analysis. It does not check that a store precedes every read on every path, that the binding is assigned exactly once, that no assignment happens in a loop, or that no closure captures the binding before its assignment. The frontend's definite-assignment pass is responsible for these rules, and the runtime trap catches only a read before the first store in a frame. The optimizer treats the declaration as having no effect. It does not treat a load of such a binding as pure, because that load can trap.

Fields are different: a deferred `last` field or a record's component keeps the value its construction gave it, and lowering relies on that, as a caller's narrowing does across a `mut` call. So the verifier admits a store to one only in the forms lowering emits, on NeuraIR as lowered and as a `.nir` file holds it (after specialization the program is the compiler's own and these rules are not applied):

- A store to a deferred `last` field is in an `init` of the field's own class, through its receiver, outside any loop, at most once on each path, and before the receiver is used as a value other than to read or store a field or to run the base constructor. A path ends at a `return`, `break`, `continue`, `fail` or `trap message`.
- A store to any component of a record is in that record's `init`, through its receiver.
- A store into a borrowed record, a `mut` method's receiver or the record of an `&R` held by a binding, is the rebuild that lowering makes of a component store: the place is saved in a constant local by the statement just before, and the store's value is an `allocate` of the record's constructor whose every `last` component is that component read from the local.
- A call names a class's `init` only to construct, by `allocate` or as a derived constructor's first statement; a direct or virtual call of one is refused.
- The receiver of a call of a `function.mut` method, and the place of an element or component borrow, is a place whose components on the way are `let`, under a binding or field that can be assigned, an element of an array or a list, the record an `&R` borrows, or the receiver of a `mut` method.

A `.nir` input or imported artifact that breaks one of these rules is refused with E0706.

#### Versioning

A file is written as 1.10 only when a symbol has an attribute or a body contains a deferred initialization. Every other program is written in the earliest version that can encode it, and its bytes are unchanged. A 1.9 reader rejects a 1.10 file with `NeuraIR format 1.10 is not supported; this reader accepts 1.0 through 1.9`. A 1.10 reader reads every earlier file. In a file that declares an earlier version, it rejects the attribute bit (`symbol attributes require NeuraIR format 1.10`) and deferred initialization (`deferred initialization requires NeuraIR format 1.10`).

### Revision 1.11: class hooks

Class hooks were removed in 0.3.1, and a reader refuses a file with these attributes ([Revision 1.22](#revision-122-no-class-hooks)). Version 1.11 added nothing to the encoding. It marked a module that declares a [class hook clause](https://github.com/libneura/neura/blob/main/docs/design/Hooks030.md#class-hook-clauses): a class with `hook.get` or `hook.set` (identifiers 15 and 16) and its hidden hook function with `hook.of` (identifier 17). The hidden function is a static function of the class, named `$class_get` with the parameters `instance` and `$policy`, or `$class_set` with `value`, `instance` and `$policy`; `instance` and `value` have the class's type, `$policy` is a `uint32`, and the result has the class's type. The events at which a clause runs are not stored: they depend on every class of the linked program, and the build derives them after specialization, so a library needs no rebuild when an importer adds a hooked subclass.

A file is written as 1.11 only when a symbol carries one of the three attributes; every other program keeps its version and its bytes. A 1.10 reader rejects a 1.11 file as newer than it reads. A file that declares an earlier version cannot validly carry them; the reader refused them there with `class hooks require NeuraIR format 1.11`, and now refuses them as malformed (`hook attributes do not exist in NeuraIR format 1.10`, with the version the file declares). Specialization gives each instance of a generic class its own copy of the class's hook functions.

### Revision 1.12: matching

Version 1.12 belongs to the matching milestone of Neura 0.3.0 ([its design note](https://github.com/libneura/neura/blob/main/docs/design/Matching030.md)). A writer emits it only for a program that uses what it adds.

A `return` may appear among the statements of a scoped value, at any depth, and leaves the function from there: the postfix `?` lowers to a scoped value that saves its operand, returns `Err` of the error when the tag says `Err`, and yields the payload of `Ok`. The rest of the enclosing expression is not evaluated. `break` and `continue` still cannot leave a scoped value. A reader of an older version rejects such a return; a file of version 1.10 or lower that contains one is rejected with "a return inside a scoped value requires NeuraIR format 1.12".

Operation ordinals 64 and 65 were the in-memory class hook events, which no file held. They are retired and never reused: the reader rejects them, and every later operation keeps its ordinal.

The type kind 13, `any`, holds one value of a fixed set of types together with which type it is. Operation 66, `any pack`, has one operand of a type an `any` can hold (a `bool`, a sized integer, `float16`, `bfloat16`, `float32` or `float64`, a `string`, or a class reference; a type parameter, checked on the specialized program) and yields an `any`. Operation 67, `any tag`, yields the `uint32` tag of its `any` operand. Operation 68, `any unpack`, yields the value of the node's type from its operand, which must be the load of a constant local of type `any` that is not a deferred `last` binding (whose stores could replace the value its test saw), inside the region that a `branch` or `select value` selects when its condition is `any tag` of that local `==` the integer tag of the node's type; a reference is unpacked with the type of the root class, tag 0, and never as a specific class. The verifier checks both rules. The tags are fixed numbers, the same in every module:

| Tag | Type | Tag | Type | Tag | Type |
| --- | --- | --- | --- | --- | --- |
| 0 | reference or nil | 5 | `int64` | 10 | `float16` |
| 1 | `bool` | 6 | `uint8` | 11 | `bfloat16` |
| 2 | `int8` | 7 | `uint16` | 12 | `float32` |
| 3 | `int16` | 8 | `uint32` | 13 | `float64` |
| 4 | `int32` | 9 | `uint64` | 14 | `string` |
|  |  |  |  | 15 | `char` (1.24) |

A file is written as 1.12 only when a symbol's type or a node mentions `any`, a node is one of these operations, or a scoped value contains a return; every other program keeps the version and the bytes it had.
### Revision 1.13: conformance calls

Version 1.13 adds one operation for [static interface requirements](Polymorphism#static-interface-requirements).

| Operation | Region | Fields |
| --- | --- | --- |
| Conformance call (69) | An expression whose type is the requirement's result, with the interface's type arguments substituted. | `symbol` is the requirement: a bodyless static function of an interface. `type_arguments` holds one type, the type the call goes through: a type parameter that a bound of the interface constrains. `operands` are the arguments in evaluation order. `text`, `body`, and `alternative` are empty. |

Specialization replaces each conformance call with a direct call of the function whose `static.implements` names the requirement and the type argument, or the nearest base of a class type argument that has one. The verifier accepts the operation only through a type parameter, so none can remain in a specialized function; a conformance call through a concrete type is an error. Analyses that run before specialization treat it as deferred, as they treat a value member of a type parameter.

NeuraIR 1.13 can append a named-payload table after the native library record. The four bytes `PNAM` are followed by a `u32` entry count. Each entry contains the variant symbol id, its `u32` payload count and one length-prefixed identifier per field in declaration order. Each variant occurs once, each has at least one payload, and its field names are distinct. A 1.13 file without the table remains readable.

A conformance call requires 1.13. The writer also selects 1.13 when exported types or value text can expose named payload fields, or when a standard library file in the program declares them, so that linking compares them with the installed file's. A linked dependency that is not a standard library file, only appeared in the build and contributes no observable names leaves an earlier format available. Older files can execute their original operations. Re-emit a dependency when a named constructor needs field metadata its file omitted. The executable embeds any labels it prints as ordinary text constants.

### Revision 1.14: cleanup and generators

Version 1.14 belongs to the lifetime milestone of Neura 0.3.0 ([its design note](https://github.com/libneura/neura/blob/main/docs/design/Lifetime030.md)). A writer emits it only for a program that uses what it adds.

Operation 70, `cleanup`, is a statement that stands directly in a block of a function body: the body of a function, a block, a branch, a loop or a task scope, but not a scoped value. From where it stands to the end of its block it is registered, and every exit from the block, by falling off its end, `return`, `break`, `continue` or a return out of a scoped value, runs the lists of the registered cleanups of every block it leaves, innermost block first and, within a block, last registered first, before the block's task scope waits for its tasks. A cleanup's body is the list that every exit runs; its alternative, when it is not empty, is the list that a return runs instead. Neither list contains a `cleanup`, `break` or `continue` that leaves it. A `return` inside a list is a return of the function that leaves the remaining blocks: the cleanups registered outside the list's own run with it, and the cleanups of the list's block that are still registered run as on a return. A return list exists only in a function that returns a value.

Operation 71, `pending`, has no operands and the function's result type. It is the value that the return being carried out will return: it is read, and is the destination of a store, only inside a cleanup's return list. A return evaluates its value once, before any cleanup runs.

Operation 72, `yield`, is a statement with no operands, in a function that carries the attribute `generator.resume`, whose payload names the field of the function's receiver that holds the resume index. Its text is its suspension index, and the indexes of a function's yields are 1 to *n* in written order. A yield stores its index in that field and returns `true` from the function; the next call of the function continues after the yield whose index the field holds, and an index of 0 starts the body. A yield is not inside a task scope, not inside or after a cleanup in a block that encloses it, and in the scope of no local: the state that lives across it is in fields.

A file is written as 1.14 only when a node is one of these operations or a symbol carries `generator.resume`; every other program keeps the version and the bytes it had. A reader of 1.13 or older rejects the operation tags, and in a file that declares an older version the reader rejects the attribute with "generator.resume requires NeuraIR format 1.14".

### Revision 1.15: expression operations

Version 1.15 adds the operations of [the 0.3.0 expression features](https://github.com/libneura/neura/blob/main/docs/design/Expressions030.md).

| Operation | Region | Fields |
| --- | --- | --- |
| Type of (74) | An expression of type `(int32, string, string)`: the kind ordinal, name and qualified name of a type, which lowering passes to `Std.Reflect.Core.TypeInfo.from_parts`. | One operand, the load of a constant local holding the value whose type is described, or no operand and one type in `type_arguments`, the type described. `symbol` is absent; `text`, `body`, and `alternative` are empty. |
| Concat text (73) | A `string` expression: a join of strings with `+` after compile-time folding of adjacent literals. | `operands` are two or more `string` expressions in written order. `symbol` is absent; `text`, `type_arguments`, `body`, and `alternative` are empty. |

A concat text evaluates its operands once each, left to right, then builds their text with one allocation (NVR `concat-text`). It may trap, allocates, and is never merged with another, split, or reassociated by an optimization. Lowering writes one for each string join tree, any nesting of string `+` with parentheses included ([String chains](CoreLanguage#string-chains)), so none of its operands is another concat text; a file from an earlier compiler may nest them, and each runs as written. Specialization replaces every type of whose types are concrete with constants, class tests and selections, so none reaches conversion; one in a generic declaration stays there. A file is written as 1.15 only when a body contains one of these operations; every other program keeps the earliest version that can encode it, and its bytes are unchanged. A 1.13 reader rejects a 1.15 file with `NeuraIR format 1.15 is not supported; this reader accepts 1.0 through 1.13`, and the 1.15 reader rejects tag 73 in a file that declares an earlier version.

## Reading

The reader checks structure and leaves semantics to the [NeuraIR verifier](IrOptimization#neurair-verifier), which every build runs on the result. It rejects:

- a missing magic, an unsupported version, or bytes after the last body
- a truncated record, or a count larger than the remaining bytes could hold
- an unknown type kind, symbol kind, operation tag, attribute identifier, or attribute value kind, a bound flag other than 0 or 1, or reserved flag bits
- an attribute that breaks a rule of the registry: its symbol kind, its repetition, or its payload schema
- a symbol or file reference out of range, or an absent reference where one is required
- type or node nesting deeper than 1,024 levels, which bounds the recursion of the reader and of the passes that walk the program afterward

The reader counts one level for each list of nodes, and for each type, law term, law proof and attribute value, inside another: a body's nodes and a symbol's types, attributes and law items start at level 0, and a node's type, operands, body, alternative and type arguments are one level below the list that holds the node. The writer counts the same levels from the same constant and refuses a program that nests deeper, with [E0811](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0811.md), so it never writes a file that this reader refuses. Lowering accepts deeper programs (its limit is 6,144 levels; see [Limits](CoreLanguage#limits)); such a program builds from source but cannot be saved as `.nir`.

Paths in spans are recorded as the compiler saw them. They identify source locations for diagnostics and source maps. A standalone artifact build does not read those files. Source linking uses the recorded project file identities to detect repeated dependencies and compares embedded standard library definitions with the configured installation.

## Revision 1.16: laws

Part of 1.24; 1.16 was never released on its own ([Released versions](#released-versions)). A program with [laws](Laws) writes symbol kind 14 and a `LAW2` table after the optional `PNAM` table. It uses the same body and operation encoding as 1.15. A program without laws still uses the earliest version that can encode it.

The table starts with the four ASCII bytes `LAW2` followed by a nonempty counted vector of law records. The reader rejects the prerelease `LAWS` table because it may encode quantifiers in a different order from the source. Recompile those artifacts from source. The term and proof tags follow the declaration order of [the typed record definitions](https://github.com/libneura/neura/blob/main/src/neura-ir/law_records.inc).

| Record | Fields in order |
| --- | --- |
| Law | `law_symbol:u32`, `owner:u32`, `status:u8`, `introductions:u32`, `statement:Term`, `footprint:vector<u32>`, `abbreviations:vector<Abbreviation>`, `has_certificate:u8`, then `certificate:Proof` when present |
| Abbreviation | `name:text`, `binders:u32`, `value:Term` |
| Term | `kind:u8`, `span:Span`, `type:Type`, `symbol:u32` optional, `receiver:u32` optional, `index:u32`, `terms:vector<Term>` |
| Proof | `kind:u8`, `span:Span`, `symbol:u32` optional, `receiver:u32` optional, `index:u32`, `bindings:vector<u32>`, `terms:vector<Term>`, `proofs:vector<Proof>` |

A declaration's owner is its module or, for an invariant, its class. A fulfillment names the original law symbol and the derived module that supplies a certificate for the same statement. Status 0 denotes an abstract law, 1 a law with a certificate, and 2 a trusted axiom reserved for Phase 2. Quantifier and hypothesis terms nest in source order. Introductions count the leading universals and hypotheses that open the certificate's scope before any explicit proof steps. A named declaration binder carries its law parameter symbol. Each abbreviation records how many declaration binders precede it so the reader can check its value in the original scope. The reader checks each certificate and recomputes its unfolding footprint. The linker remaps symbols and type references and rechecks obligations in the combined module hierarchy. The compiler erases the law table and its symbols before specializing executable NeuraIR.

A [class invariant](Laws#class-invariants) requires NeuraIR 1.25. It uses a `Project` term with its field symbol and no child terms to read the receiver's own storage. Its certificate is `Decide`. The footprint lists the class initializer when present, all declared constructors and each method that writes a guarded field. The checker also examines bodies outside that footprint for mutable aliases and writes that bypass the declaring class.

#### Module law extensions in 1.25

An implicit `decide` is an ordinary certificate with the provider as owner. A missing certificate on import is never regenerated. A function's algebraic tags produce law records whose statements the reader reconstructs from the tags and checks against the stored records.

Status 3 denotes a `.Tested` record. The declaration and every complete provider have a record with the same statement, no certificate and no right to discharge a proof dependency. The case count is in the declaration's tag attribute. Checking an artifact verifies this correspondence without drawing samples.

The term kinds after `Construct` in [the registry](https://github.com/libneura/neura/blob/main/src/neura-ir/law_records.inc) add one `text` field between `index` and `terms`. It holds a literal, an operator or a trap class, or the empty string when unused. The reader checks integer literals against the specified width and signedness and converts decimal floats by the same rounding rule as for source literals. A 1.24 file retains its original term layout and cannot carry these new kinds, status 3, generic law symbols or the new proof kinds below.

[Generic laws](Laws#generic-laws) and [induction](Laws#induction) use the same `LAW2` table. The law symbol's `generics` vector names its type parameters in declaration order. Each parameter symbol carries its bounds. The reader checks the number and bounds of the type arguments at each application. A generic declaration has one certificate for all permitted types.

| Kind | Encoding in 1.25 |
| --- | --- |
| Term 33 `TypeArgument` | A leading operand in the `terms` of a `Call` term or an `Apply` proof. Its `type` holds the argument. It has no symbol, receiver or children, its `index` is zero and its `text` is empty. Type operands precede value operands in declaration order. |
| Proof 24 `Measure` | The outer certificate. Its `terms` hold the components of the integer measure in lexicographic order. A tuple literal contributes one term per component. The sole child in `proofs` is the proof of the claim. |
| Proof 25 `LoopInduct` | The `symbol` names the function whose body contains the loop. Each leading `Variable` in `terms` records a state binding with the local or parameter symbol, its type and the proof binder index. The final two terms are the invariant and the variant, in that order. The proof's `index` binds the invariant hypothesis in the step and exit proofs. The three children in `proofs` are entry, step and exit, in that order. |

The linker remaps the function and state symbols along with ordinary proof references. The checker reestablishes the decreases and the loop obligations from the linked bodies. Independent verdicts are recomputed on request and have no field in the file.

### Reference nil summaries

The optional `NILS` table precedes `NNIL` and was available from revision 1.16 to revision 1.21. It begins with its four ASCII bytes and two counted vectors. Both tables were retired in 0.3.1 with the nil analysis that wrote them ([Revision 1.22](#revision-122-no-class-hooks)), and only development builds of 0.3.1 wrote them, in versions the reader refuses; this section describes what such a file held.

| Record | Fields in order |
| --- | --- |
| Declaration | `binding:u32`, `initialized_nil:u8` (0 or 1), `initializer:Span` |
| Result | `function:u32`, `state:u8`, `nil_return:Span` |

Result state is 3 for `proved_non_nil`, 4 for `contract_non_nil`, 5 for `unknown`, and 6 for `maybe_nil`. A `maybe_nil` result carries the source span of a return that can yield nil. The reader validates the prerelease encodings 0–2 as well. The reader checks every record: each reference names a symbol of the file, a declaration is a field or global of a class or type-parameter type, a result is a function with a body and such a result type, `nil_return` is present exactly for `maybe_nil`, and no declaration or function repeats. It then discarded the table. No stage used the summaries to build a circuit, and an image built from a file is the same with or without them.

### Nil-narrowing facts

An optional `NNIL` section follows the other trailing sections in a file of 1.16 to 1.21. Its four-byte tag precedes a nonempty `vector<NonNilUse>`. Each entry contains the read's `Span` and the binding's required `u32` symbol reference. The binding is a local, a parameter or an immutable global whose type can be a class or interface reference. Paths are drawn from Files and use spans have nonzero line, column and length. The reader rejects a nil-narrowing section in an earlier revision.

These facts described source lowering in the compilation that produced the file. A reader of those versions validated each entry and discarded the table. No stage used it to skip a check, and an image built from a file is the same with or without it.

## Revision 1.17: managed pointer storage

Part of 1.24; 1.17 was never released on its own ([Released versions](#released-versions)). Operation 76, `retain_cell_storage`, takes a live `Std.Core.Cell<T>` operand and gives the trusted pointer implementation a private handle of the same type. The operation preserves storage identity and can fail on a nil operand or exhausted handle budget. Only code in the trusted pointer module may issue it. The verifier refuses an operand of any other shape (`a soft cell is an object of three fields: an object reference and two bools`), as the NVR loader refuses the image. A file holds IR as lowered, before optionals of a class become one word, so field 0 is written as the optional `C?`; a never-absent `C` there is refused. The same revision adds the trusted `fail` names `view-bounds` and `stale-list-view`.

Generic foreign variadic packing retains its origin in the existing text field of a value-text or scoped-value node until specialization checks the actual argument. This annotation uses the existing operation encoding.

Array storage placement is recalculated after linking and specialization. No additional NeuraIR record is needed for allocation origins. The resulting image uses the managed heap for an original array allocation retained through a `ListPointer`.

## Revision 1.18: shared pointer storage

Part of 1.24; 1.18 was never released on its own ([Released versions](#released-versions)). Operation 77, `retain_object_storage`, takes the target of a `SharedPointer<T>` and gives the trusted pointer implementation a private handle of the same type, so that `destroy` through another handle cannot invalidate the target. Only code in the trusted pointer module may issue it. Specialization removes it when `T` is an array or list, which cannot be destroyed; the array is retained on the managed heap as a `ListPointer`'s is. A file that contains the operation needs 1.18.

## Revision 1.19: soft pointer cells

Part of 1.24; 1.19 was never released on its own ([Released versions](#released-versions)). Operation 78, `register_soft_cell`, takes the cell that holds a `SoftPointer<T>` target, a private object of exactly three instance fields, an object reference that the runtime may clear to nil (a class or interface, or the one word of an optional of either) and two `bool` fields, registers it with the runtime and yields it (NVR `register-soft-cell`, [NVR](NVR#soft-pointer-cells-113)). Only code in the trusted pointer module may issue it. A file that contains the operation, which includes every program that links `Std.Core.Pointer`, needs 1.19; an image keeps only the functions the program reaches, so it needs NVR 1.13 only when the program constructs a `SoftPointer`.

## Revision 1.20: started host requests

Part of 1.24; 1.20 was never released on its own ([Released versions](#released-versions)). A starting host binding is a library host binding whose declared result is `Std.Concurrent.Internal.Started<T>` ([Concurrency](Concurrency#61-waiting-for-a-host-request-in-a-select)). Its symbol sets bit 31 of the host binding's version word, so the version itself has 31 bits, and the version is followed by the success type: `T` when `T` is host data, or `void` when `T` is `Unit`, for a service that answers no value. A call of it is an external call whose result is the request's `uint64` handle; lowering wraps it in the `Started<T>` object, as it wraps a spawn in a `Task<T>`, and the converter emits NVR `request-start` for it. The scheduler calls `request.wait`, `request.take` (typed by its result, `void` for a success without a value), `request.cancel` and `request.drop` are NVR operations 27 to 30, and a select arm of kind 4 waits on a request handle, a `uint64`; lowering emits kind 4 only for a `wait` arm on a `Std.Concurrent.Pending`. A file needs 1.20 when it has a starting binding, one of these scheduler calls, or a kind 4 arm, which includes every program that links `Std.Concurrent.Pending`; every other program keeps its earlier version and bytes. The reader rejects the starting bit in a file that declares an earlier version (`a starting host binding needs NeuraIR format 1.20`) and on a function with a body (`a host callback cannot be a starting binding`), and a `request.*` scheduler call or a kind 4 arm in a file that declares an earlier version (`a started request operation requires NeuraIR format 1.20`); the verifier checks that a starting binding has an object result and a host data or `void` success type, and that a kind 4 arm's handle is a `uint64`; a `void` `request.take` has the type argument `void`.

## Revision 1.21: never-absent types

Part of 1.24; 1.21 was never released on its own ([Released versions](#released-versions)). A class or interface type, and `any`, is never absent; `T?`, the type `Std.Core.Optional<T>`, is the optional ([Optional types](Types#optional-types)). The encoding is unchanged: an optional is written as the library enum, and a `C?` becomes one word only when the program is specialized. A file that names a class, interface or `any` type needs 1.21, and is written as 1.24: from 1.21 on such a type, where it is not written as an optional, is never `nil`. A reader does not trust a file for it: verification refuses `nil` of such a type (E0706), and specialization tests each read of an optional's present reference, so no value of such a type is `nil` once the program is specialized, and the trap of a forged absent value is the nil reference's, where it is read. A file that names none of them keeps the earliest version its features need.

The two directions differ:

- **An older reader and a file of 1.24.** The 0.3.0 compiler, which reads 1.0 through 1.15, refuses the file by its version, before it reads anything else: `NeuraIR format 1.24 is not supported; this reader accepts 1.0 through 1.15`.
- **A reader of 1.24 and an older file.** A class, interface or `any` type could hold `nil` there, so the reader reads each of them as its optional. The file is read as it was written, at its own version. When it is linked, as an imported artifact or as the program a `.nir` input holds, every such type that the file's own source files declare in the place of a value becomes `T?`: a parameter, a result, a field, a local, a global, an element, an enum payload and a type argument. The class of an allocation and of the receiver stays `C`, and so does a `using` binding with the token lowering saves from it: the old typing trapped as reading through a nil reference did when a `using` acquired `nil`, before the body ran, so the reader unwraps the acquisition into the binding, which traps there in the same way, and the resource is never absent after it. The library files the file embeds are rebuilt from the installed library, as for any artifact. The bodies become what lowering writes for the optional: `nil` is the absent value; a member read, a call through the value, `destroy` and an argument where the current declaration expects a `C` unwrap it, and trap as reading through a nil reference did; `is` on an absent value is false; `as` keeps it absent; and a comparison with `nil`, or of two references, tests presence first. A program that imports such a file passes `nil` where the file takes a class, and a member read of a result it gives without a test is E0592. Where the file cannot be read this way, linking refuses it with E0706 and names the construct, followed by `in NeuraIR before 1.21, where a class type may hold nil, cannot be read as an optional; rebuild the artifact from source with this compiler`. The constructs refused are an `any`, a class used as the type argument of a type parameter bound to a class, a `nil` default of a class parameter, a host binding whose signature names a class, a class type in an attribute, a pointer's pointee or a generic instance, a value of a class type that reaches a place of another kind of type, an operation that no rule above covers, and a result that the verifier rejects. Old files linked together are all linked before any is read this way, so one that embeds another's source file links onto it.

## Revision 1.22: no class hooks

Part of 1.24; 1.22 was never released on its own ([Released versions](#released-versions)). Class hooks were removed in 0.3.1 ([Types](Types#class-hooks)). Revision 1.22 adds nothing to the encoding. The writer never writes the attributes `hook.get`, `hook.set` and `hook.of` (identifiers 15 to 17), and the identifiers are not reused. The reader decodes them in order to refuse the file before it reads further or a linker reads its class types as optionals: in a file of 1.24 or before 1.11, which cannot validly carry them, as malformed (`hook attributes do not exist in NeuraIR format 1.24`, with the version the file declares), and in a file of 1.11 to 1.15, which 0.3.0 wrote, with `class hooks were removed in 0.3.1; rebuild the source without them`. A file older than 1.22 carries no `field.default` (attribute 33), so a reader sees none of its fields as having a value at its declaration, and reflection's JSON codec requires the member of such a field that is not optional.

The nil analysis that wrote the [nil summaries and nil-narrowing facts](#reference-nil-summaries) of 1.16 to 1.21 was also retired in 0.3.1: a class type is never nil, and a `C?` is tested by the type checker. The writer writes neither the `NILS` nor the `NNIL` table at any version. A reader refuses the versions 1.16 to 1.21 that could hold them; in a file of 1.24 either table is malformed: `nil summaries are not part of NeuraIR format 1.24` or `nil-narrowing facts are not part of NeuraIR format 1.24`. The compiler's own proof that a reference is not nil, from which conversion writes [non-nil receiver hints](NVR#non-nil-receiver-hints), is computed from the executable IR of each build and is never written to a `.nir` file.

## Revision 1.23: value records

Part of 1.24; 1.23 was never released on its own ([Released versions](#released-versions)). A [record](Types#records) is a nominal value type. The type kind 15, `Record`, names a record by its declaration: `symbol` is the class symbol that carries `class.record`, and `arguments` are the record's type arguments, none once the program is specialized. Its words are those of the tuple of its components' types. A borrow of a type parameter, `&T`, names its referent as its one type argument (the `reference_place` operation above, operation 60, names the borrow layouts). The attribute `function.mut` (34) marks a `mut` method of a record. A `value_equals` node whose text is `==` is a structural `==`: it compares the parts of its operands at any depth, a float by IEEE 754 and a class or interface reference through its `equals`, where a `value_equals` without text is the value member `equals`, which compares a float by its bits. A record's `==` writes it, and so does `==` on a tuple or payload enum holding a float or a type parameter and `==` on a type parameter not bounded by a class, with or without a record.

A file needs 1.23 when a type in it is a `Record` or a borrow of a type parameter or a node is a structural `==`, and is written as 1.24; every other program keeps the earliest version it needs, and its bytes are unchanged. The reader rejects `function.mut` in a file that declares an earlier version (`function.mut requires NeuraIR format 1.23`), a `Record` type or a type argument of a borrow in a file older than 1.23, and a structural `==` there (`a structural '==' requires NeuraIR format 1.23`).

- **An older reader and a file of 1.24.** A reader of an earlier version refuses the file by its version.
- **A reader of 1.24 and an older file.** A `class.record` class of a file of a released version before 1.23 was a final reference class, and is read as the ordinary class it was: the reader removes the attribute, so its values stay references as written.

## Revision 1.24: characters

The type kind 14, `char`, is one Unicode scalar value ([Characters](Types#characters)). An integer literal node (8) of type `char` holds a scalar value in decimal; a convert node (31) changes a `char` to `uint32` and a `uint32` to `char`, and lowering emits the second only after its own check of the value, which traps with `invalid argument: not a Unicode scalar value`; the comparison operators take two `char` operands; value equals, value hash and value text (56 to 58) take a `char`, whose hash is its code point and whose text is its UTF-8. An `any` holding a `char` has the tag 15. A file is written as 1.24 when a type anywhere in it is or contains `char`; every other program keeps its earlier version and bytes. The reader rejects the kind in a file that declares an earlier version (`type requires a newer NeuraIR format`). The reader refuses an integer literal of type `char` that is not a scalar value, and checks nothing else about the invariant: a convert node to `char` without lowering's check before it, in a file lowering did not write, gives a `char` that holds any `uint32`, as an image's word can. The program built from such a value does no worse than trap: `to_string`, interpolation and string building trap with `text is not valid UTF-8`, the case mappings with `invalid argument: not a Unicode scalar value`, classification answers false, `digit` answers -1, comparison and hashing use the code point, and a range counts from or to it, trapping with an arithmetic failure when it would step past `uint32`'s end; every tier gives the same result. The converter gives a `char` one `uint32` word; only the names of such words change, which NVR 1.18 marks ([NVR](NVR#version-118)).

## Revision 1.25: module interfaces

The [module contract](Module-Interfaces) uses existing symbols and bodies. Table types carry key and value arguments. The finite mapping is stored in discriminant order. A module handle names its bound. A projected associated type uses a type parameter whose symbol names a provider parameter or immutable handle binding and whose argument identifies the associated type.

| Attribute | Payload | Meaning |
| --- | --- | --- |
| 35 `module.requirement` | Boolean | Uninitialized value or associated type in an open module |
| 36 `module.public_type` | Type | Public nominal signature before erasure of an opaque alias |
| 50 `module.comptime` | Boolean | A `comptime` requirement of an open module, which has no value of its own; a provider fulfils it with a `comptime` binding, which carries [`comptime.value`](#revision-126-compile-time-evaluation) |
| 51 `module.digest` | Text | Hexadecimal SHA-256 digest of an injectable contract |
| 52 `module.public_payload` | List of types | Original payload types in declaration order when an enum variant contains an opaque alias |

The reader checks the structure of the new types and attributes. A public type is retained alongside the representation used by executable operations. See [module law extensions](#module-law-extensions-in-125) for additional terms and the test-only status.

## Revision 1.26: compile-time evaluation

A program using a fixed array or any of these attributes needs 1.26 and is written as 1.26; every other program keeps the version it had. A reader refuses a fixed array or one of these attributes in a file that declares an earlier version (`compile-time metadata requires NeuraIR format 1.26` for an attribute). An array has an empty type name for an unsized array or the canonical decimal spelling of its non-negative `int32` length for a fixed array. The element type remains its single type argument. A [table](#revision-125-module-interfaces) computed at compile time is an ordinary table value of 1.25; a `comptime` table binding needs 1.26 only for its attributes.

| Attribute | Payload | Meaning |
| --- | --- | --- |
| 37 `comptime.value` | symbol | A global names a helper in the same scope whose single return holds the computed value. Embedded files contribute their contents here. |
| 38 `comptime.only` | boolean | This function is available only during compilation. |
| 39 `comptime.template` | text | A single function or type declaration, including its parameter and length expressions, unselected branches, loops and projections. The importer parses it and resolves names in the linked scope. |
| 40 `comptime.types` | vector of types | A compile-time function returns an index into its own table of result types. Linking remaps the symbols inside each type. |
| 41 `comptime.snapshot` | `*[t y *s *y u]` | A global holds evaluator data in preorder. Each row identifies its kind, type, symbols, type arguments and child count. A void type cell inherits the enclosing component or binding type. A literal names its value helper. An object names its class and fields. Library metadata uses the declared field order of the inferred type. A descriptor uses the subject type and a member index in place of the count. The reader rebuilds it after linking. |
| 42 `comptime.instance` | `[s *[y *s]]` | A nominal instance names its template and gives each argument's type. A value argument also names a literal helper. The linker remaps the types and symbols so the importer can infer arguments and reuse the instance. |

A requirement of an open module written with `comptime` carries [`module.comptime`](#revision-125-module-interfaces) (50) and is written as 1.25; its provider's `comptime` binding carries `comptime.value` and needs 1.26.

[Specialization](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md#stage-contracts) consumes the attributes. The compiler uses ordinary typed operations for runs of the evaluator and for the resulting program. This revision adds no executable operation.

A function template is type-checked at its declaration by lowering a copy of it whose inputs have no value ([Untaken branches](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md)). The copy leaves symbols that the file records like any other: a function named `$check$` followed by the template's name, with an empty body, generics `$dependent` and the template's type parameters, and locals for its comptime parameters, together with the parameters and closures of that copy. Nothing refers to them, the reader accepts them as ordinary symbols, and as generic declarations that nothing calls they are never specialized or converted. A copy of a template declared in a module is a member of that module; the module checks (parameterized-module state, requirements and fulfilment) do not apply to it.

## Revision 1.27: full-stack applications

A program that uses any of the following needs 1.27 and is written as 1.27; every other program keeps the version it had, so a program without [full-stack features](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md) is still written as 1.25 or 1.26. The writer and the reader decide this by naming each feature, never by comparing attribute or tag numbers.

| Feature | Encoding |
| --- | --- |
| 43 `sql.write` | On a function with a body: the span of a SQL island that writes. The linker follows call graphs from a `GET` or `HEAD` endpoint to it ([E1043](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1043.md)). |
| 44 `sql.schema` | Repeatable, on a file: the pool name and the 64-digit lowercase hexadecimal digest of the migrations its SQL islands were checked against. |
| Application tags | A `tag` attribute naming `.Server`, `.Endpoint`, `.Route`, `.Component`, `.Scoped`, `.Auth`, `.Public`, `.Cache`, `.Invalidates`, `.Validate` or `.Bridge` (tags 99 to 109). |
| Generators | A `generated` attribute whose generator is `route` (the page codecs of a `.Route` table, functions named `$routes_`…) or `endpoint.web`, `endpoint.server` or `endpoint.desktop` (the module `$endpoint_adapter` of a projected target). |
| Budgeted task scope | A `task scope` node with one operand: a `uint64` integer constant, the step budget of an endpoint's [`.MaxSteps`](Tags#resource-management). A task scope of earlier revisions has no operand. |

A reader refuses each of them in a file that declares an earlier version (`full-stack application metadata requires NeuraIR format 1.27`, `a task scope budget requires NeuraIR format 1.27`). An endpoint's `.MaxSteps` tag itself is 1.25 metadata, like any `.MaxSteps`. Route tables are the [tables](#revision-125-module-interfaces) of 1.25. This revision adds no operation; the reader's operation limit for 1.27 is that of 1.26.
