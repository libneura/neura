<!-- Generated from docs/Decompiler.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Decompiler

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

The decompiler reads an `.nvr` image with the shared validating loader and recovers what the image does from its executable content: its graphs, weights, types, layouts, globals, functions, blocks, exits, and host imports. It has three commands:

```sh
neura disassemble program.nvr -o program.nvra   # lossless text form
neura assemble program.nvra -o program.nvr      # back to an image
neura decompile program.nvr                     # typed reconstruction
```

Optional metadata, the source map (`SMAP`), names (`NAME`) and nullability (`OPTN`, [Nullability](#nullability)), only labels the output. It never decides what an operation is. `decompile --no-provenance` omits it, and decompiling an image with both sections removed produces the same text as `--no-provenance`.

The `LIFT` section ([NVR](NVR#lift-hints)), which records the operations the converter built each block from, is not evidence either: the decompiler does not read it, keeps proving every lifted block by regenerating it from the circuit, and decompiles an image to the same text with or without it. Like any optional section, `disassemble` writes it as a `section "LIFT"` record of hex bytes and `assemble` reproduces it, so a disassembled and edited image keeps its hints; the runtime proves each hint against the edited graph, and a hint that no longer matches is not used.

## Provider archives

`neura decompile provider.nmod` checks the archive checksum, image structure and declared imports, then reconstructs the embedded image. Unless `--no-provenance` is set, the header distinguishes these checks from the archive's recorded certificates and test-only laws. For an archive with a finite certificate, the header also reports whether the runner can derive a static block bound. The decompiler leaves the certificate unchecked. Use `neura prove provider.nmod` to check the certificates and reproduce the image with the SDK. Add `--verdict` to check the finite tables against the circuit and independently verify the supported laws. See [Module injection](Module-Interfaces#injection).

## Assembly: the lossless form

`disassemble` writes every record of every table in table order, each with its index, so the text names every field the encoding holds:

```text
nvr 1.0 profile 1
entry 0

type 0 text
type 1 array 0
type 2 signed 32
constant 0 type 0 bytes 48656c6c6f ; "Hello"

graph 1 inputs 2 outputs [ 2 ]
  node 0 relu -1 [ 0*1 1*1 ]

import 0 "neura.console.write_line" version 1 parameters [ 0 ] success 4 error 3

function 0 parameters 1 result 2 frame [ 1 3 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit host import 0 arguments [ constant:0:0 ] result - resume 1 error 1 error-resume 2 assign [ ]

source-map
location 0 0 "hello-world.nra" 5 9
section "NAME" 0300000000...
```

| Record | Fields |
| --- | --- |
| `nvr 1.M profile P` | Header: the minor version the image declares and the graph profile. Must be first. |
| `entry F` | The entry function. |
| `type I KIND [WIDTH or REFERENCE]` | Kinds `void bool unsigned signed text bytes object array list float bfloat aggregate`; the reference of an `aggregate` (NVR 1.7) is a layout whose fields are its component types. |
| `layout I parent P\|- fields [ T... ]` | Parent layout and field types, inherited fields first. |
| `constant I type T bytes HEX` | Payload bytes in hex, `-` when empty. A comment after `;` shows the value. |
| `global I type T initializer C\|-` | |
| `graph I inputs N outputs [ W... ]` | Followed by its nodes. |
| `node I identity\|relu BIAS [ SOURCE*WEIGHT... ]` | One neuron of the preceding graph. |
| `import I "NAME" version V parameters [ T... ] success T error T` | |
| `function I parameters N result T [more [ T... ]] frame [ T... ]` | Followed by its blocks. `more` lists the result words after the first (NVR 1.7) and appears only for a function that has them. |
| `block I graph G selector S inputs [ VALUE... ]` | Followed by its exits. |
| `exit KIND FIELDS assign [ SLOT = VALUE... ]` | Kinds `continue call return state host trap`, with the fields of [NVR](NVR#graphs-functions-and-exits). State operations are named, such as `read-field` and `read-version`. Every value of the exit, its arguments and those after `assign`, is read before any slot is assigned. |
| `source-map`, then `location F B "PATH" LINE COLUMN` | The optional source map. |
| `section "TAG" HEX` | An optional section the loader does not interpret, such as `NAME`. |

A value is `slot:TYPE:INDEX`, `constant:TYPE:INDEX`, or `lanes:TYPE:FIRST-LANE`. Comments start with `;`.

`assemble` parses the text, checks the syntax and that each record's index is the next one in its table, and reports errors with their line number. It then encodes the image and loads it with the same loader as `neura run`, so an image that violates the format contract is rejected with the loader's diagnostic. The encoding of a valid image is canonical, and the loader keeps every byte of optional sections, so assembling the disassembly of any valid image reproduces it byte for byte. Editing the text is how tests construct images with changed weights or tables.

## Reconstruction form

`decompile` prints the image's imports, callbacks, native library, layouts, and globals, then each function's frame and blocks. A native library is shown as an opaque region with its target, size, and symbols: native code is not lifted. The lossless form writes it as a `native-library` record with the object in hexadecimal and one `native-symbol` record per symbol, and each callback as a `callback` record. Each block is labeled with how its meaning was established:

| Label | Meaning |
| --- | --- |
| `[decoded]` | The block's graph computes nothing: its exits read slots and constants. Everything shown is read from the image tables. |
| `[descriptors]` | A record and the slots, fields, elements and globals that hold it, word by word, read from the image's optional `RECD` section ([NVR](NVR#record-descriptors-117)), metadata that the loader checked against the words. Not inferred from the circuit, and shown with or without `--no-provenance`. An image without the section shows no record: its words are shown as the words they are. |
| `[lifted: structural]` | The graph computes the operations shown. Proven by regeneration: building the block again from the shown operations with the compiler's own circuit library produces a graph identical to the image's, neuron for neuron and weight for weight, and identical exits. |
| `[lifted: exhaustive]` | No structural match, but the shown operations agree with the graph on every input. Used only for blocks with at most 20 input lanes. |
| `[circuit]` | Not lifted. The block's graph, its inputs, and its exits are shown, and the values its exits read are shown as output lanes. |
| `[reconstructed: …]` | Structure recovered from the block graph rather than read from a table: loop headers (blocks that are the target of an edge from a block they dominate) and the pairing of a scope-enter exit with its scope-exit (`[reconstructed: scope bN.eM]`; `[scope pair unresolved]` when no pair is found). |

Exits are always decoded: `goto bN`, calls, returns, state operations (`new L0`, `s1.field2`, `version(s3)`, `append(s2, v)`; for an array or list of aggregates (NVR 1.7), `s1[s2].c1`, `s1[s2].c1 = v`, `append(s2, v0, v1)`, and the aggregate type as `(T0, T1)`, or `agg L3` for the aggregate itself inside a component that is a collection of it; for storage regions (NVR 1.7), `enter_region()`, `release_region(t)`, `new L1 in t`, `T [a, b] in t`, `T repeat(n, v) in t`, and `move e to t`), host calls by import name and version, and traps with their reasons. A lifted block shows the operations that feed its exits as expressions over its inputs (`(s4 + 1)`, `((s2 % 2) == 0)`, `(s1 as float64)`), the condition that selects between two exits as `if … then … else …`, and the checks whose failures select its trap exits. A dispatch block shows the layouts that select each call. Names come from the `NAME` section and source locations from the source map, as comments marked `provenance`. A tuple's or payload enum's words carry the names of [Backend](Backend#tuples-and-enums-are-words), such as `point.0` and `r.tag`, beside the frame slots that hold them. A `char` is a `uint32` word in the circuit; where the `NAME` section of an image of NVR 1.15 or later marks a frame slot or global as holding one ([NVR](NVR#names)), the slot's type shows as `char` and a constant stored in it as a character literal, `s1 := 'é'`, escaped as a literal escapes it, `'\u{202E}'`. Both come from that optional metadata, not from the circuit: an image without names, or `--no-provenance`, shows the slot as `uint32` and the constant as its code point, `s1 := 233`. Values a block computes and call arguments show as numbers either way.

This is `sum_to` from `tests/backend/programs/computation.nra`:

```text
function f1(s0: int32) -> int32  // provenance: Computation.sum_to
  frame: s0:int32(limit) s1:int32(total) s2:int32(current)
  b0: [decoded]  // provenance: computation.nra:7:9
    { s1 := 0, s2 := 1 } goto b1
  b1: [lifted: structural] [reconstructed: loop header; back edges from b2]  // provenance: computation.nra:9:9
    if (s2 <= s0) then goto b2
    else goto b3
  b2: [lifted: structural]  // provenance: computation.nra:10:21
    check (s1 + s2) -> trap 1 (arithmetic failure)
    check (s2 + 1) -> trap 1 (arithmetic failure)
    exit 0: { s1 := (s1 + s2), s2 := (s2 + 1) } goto b1
    exit 1: trap 1 (arithmetic failure)
  b3: [decoded]  // provenance: computation.nra:13:9
    return s1
```

The reconstruction form is a description of the image, not Neura source: slots, blocks, and parallel assignments appear as the image has them, and the text is not meant to be compiled.

## Nullability

Whether a reference may be nil is not part of the executable image: an object type is one reference, and `nil` is a value of each ([NVR](NVR#nullability)). `decompile` takes it only from the optional `OPTN` section, for the parameters, results, fields and globals it records:

| Shown | Source |
| --- | --- |
| `s1: L2?` | `OPTN`: the declaration may be nil (`C?` in the source) |
| `s0: L2` | `OPTN`: the declaration is never nil (`C`) |
| `s0: L2 /* nullability unknown */` | No record: the image has no `OPTN`, `--no-provenance` was given, the slot is a local's, or the word belongs to a value of several words |
| `s0: uint32 /* starts a value that may be nil */` | `OPTN`, on the first word of an `any` or of an optional that is not one word |

These statements come from the section, not from the circuit, and the decompiler does not check them against it: a section that names an entity of the image but records the wrong answer is shown as recorded. A section that names no entity of the image, or that is malformed, is refused, and `decompile` fails with the record it names. The section is optional metadata like `NAME`: decompiling an image with `NAME`, `SMAP`, `OPTN` and the other optional sections removed produces the same text as `--no-provenance`. What the circuit itself shows about nil stays in the blocks and is not raised to a type: a nil test, lifted as `(s1 == nil)` when its block lifts, a `nil` constant, and an unwrap that traps (`trap 7 (nil class reference)`) are printed where they occur, and the decompiler infers no nullability from them. The function's frame line marks each slot the same way: a parameter's slot as its signature does, as `s1:L2?(spare)`, and every other reference slot, a local's or a temporary's, as `s3:L2(found) /* nullability unknown */`, since `OPTN` records no locals. A result of several words marks its first word from the result's record and each other reference word as unknown. No reference is printed as a bare `L5` unless a record says it is never nil.

## Tasks and scheduler operations

An image with scheduler exits or polls (NVR 1.5) decompiles like any other. A scheduler operation or a poll is an exit field, not something the graph computes, so its evidence class is the first one, `[decoded]`: it is read from the exit record and from nothing else.

| Item | How it is shown | Evidence |
| --- | --- | --- |
| A scheduler exit | `s5 := spawn f4(s4) [decoded]; goto b6`, `s2 := join(s1) [decoded]`, `scope-enter [decoded]`, and the other operations by their assembly names | Decoded from the exit record |
| A poll | `poll [decoded];` before the continue or call it marks | Decoded from the tag bit |
| A scope pair | `[reconstructed: scope b0.e0]` on a `scope-enter` and its `scope-exit` | Structural inference from control flow: the pair is shown only when every path to a scope operation or return agrees on the stack of open scopes. Otherwise each operation says `[scope pair unresolved]` |
| A block with a polling call or continue | Lifted as any other block | The poll does not change what the graph computes or which exit it selects |
| A block with a scheduler exit | `[decoded]` when its graph computes nothing; otherwise `[circuit]` | The effect of the exit is outside the graph model, so the block's graph is shown as lanes and not lifted |
| The `TRNS` table | `transferable-layouts [ ... ]` in the lossless form | Decoded; the loader has validated it |

Names, spawn sites, and source locations come from optional metadata only. None of this needs the `SMAP` or `NAME` sections, and `--no-provenance` changes only the comments. The decompiler does not lift scheduling behavior, so it makes no claim about which task runs when. Regenerated images (`resynthesize`) keep scheduler exits and polls unchanged. `nvm::record` and `nvm::replay` accept images with tasks (trace file version 3), so a regenerated task image can be compared with its original by replaying the original's trace, which is an observed match under that trace. The `decompiler-behavior-trace-replay` corpus holds no task image yet; `concurrency-programs` checks that every task fixture reassembles to the same bytes and decompiles with its scheduler operations labeled and its scopes paired.

## Kernel calls

An image that calls a built-in kernel (NVR 1.6, [Kernels](Kernels)) decompiles like any other. A kernel call is a state exit whose immediate names a `KERN` record, and the decompiler recovers it as a **named opaque operation**: `s2 := kernel "neura.digest.sha256" v1(s1) [opaque kernel]; goto b3`. The name, ABI version, arguments, and result slot are decoded from the exit and the record; what the kernel computes is not in the image, so the decompiler does not lift it, infer it from the circuit, or claim anything about its result beyond its type. The block around the call is labeled by the usual evidence classes, since its graph is unaffected by the exit. The lossless form writes the table as `kernel I "NAME" version V parameters [ ... ] result T` records and the exit as `exit state kernel immediate I ...`, and reassembles to the same bytes. A behavior comparison of an image with kernel calls depends on running both images on a runtime with the same kernels: the result is an observed match under that runtime, not a proof about the kernel.

## Lifting

Lifting works on one block at a time and uses only the block's graph, inputs, and exits. The search and the structural proof live in the lift library (`src/lift`), which the runtime's lifted blocks also use ([execution tiers](NVM#execution-tiers)); the exhaustive fallback, rendering, and evidence labels are the decompiler's.

1. **Targets.** The values the exits read from the graph, each a typed lane group, and, for a block with two normal exits, the condition that selects between them.
2. **Observation.** The graph is evaluated on 40 pseudo-random and boundary input samples, plus samples at the constants that equality neurons spell (a ReLU reading the lanes of an input word from its first lane on, with weights of +1 and -1, tests equality with the constant those signs spell; it reads fewer lanes than the word has when a checked conversion tests the higher lanes in a neuron of its own).
3. **Candidates.** For each target, typed operations over the input words that the target's lanes depend on, as the graph's wiring shows: the operations of [Numbers](Numbers) and Boolean logic, one or two levels deep, with conversions and with constants, and the identity comparison of a reference with another or with `nil`. A comparison of two object references is printed `===` (`!==`), the language's identity comparison ([Equality](Types#equality)), and one with `nil` `==` (`!=`), its presence test; a word comparison of two texts, arrays or lists, which the language has no identity comparison for, stays `==` (`!=`); a lifted `==` never stands for a call of `equals`, which stays a call. A value that no such operation explains is also tried as a select, `(c ? a : b)`, between two input words or constants of its type on a Boolean input or on a word compared with zero or `nil`, as the converter computes a choice in a graph, such as the tag of a one-word optional that a `match` reads; its condition may be the one the block's exit tests. The runtime's lifted blocks do not run a select and leave its block on the reference evaluator. Constants come from small values, from spelled equality constants, and from probing the graph: an addend is the output at zero, a factor the output at one, and a comparison bound is found by bisection along the type's order (for floats, the order of non-NaN values). For a block with a trap exit, the search also keeps candidates that differ only in their conversions and, for an unsigned word whose values above a limit take the trap, tries an ordered comparison of the word converted to the integer types whose largest value is that limit, with the bound found by bisection below it: the range check of a conversion shows only as the trap exit, which the samples leave out. Candidates are filtered by evaluating them on the samples with word-level arithmetic; the filter is only a filter.
4. **Proof.** Each surviving combination is replayed through `BlockSynthesizer`, the converter's own block assembler: the block's inputs in their recorded order, the candidate operations in evaluation order with their checks, and the block's exits with the candidate values. The candidate is accepted only if the replayed block and graph are identical to the image's. Because the comparison is exact equality of the executable records, the accepted operations compute exactly what the image computes, on every input.
5. **Fallback.** A block with no structural match and at most 20 input lanes is accepted when a candidate agrees with the graph on all 2^n inputs. Otherwise the block stays a circuit.

Dispatch blocks are recognized separately: the graph is evaluated for every layout's tag to find the exit each selects, and the block is regenerated the way the converter builds dispatch blocks and compared.

Lifting recognizes the circuits the compiler emits in both optimized and unoptimized images, because both are built by the same circuit library. A graph whose weights were edited no longer matches its original operations: an edited block is either lifted as whatever it now computes, still proven by identical regeneration or exhaustive evaluation, or shown as a circuit. Stale metadata cannot affect the result, because metadata is never read during lifting.

Lifting leaves a block in circuit form when the search cannot recover its expression, such as a deeply nested operation, an undiscovered constant, or a check whose value no exit reads. Bitwise and shift graphs can also remain in circuit form. In the repository's test corpus, 1,536 of 1,608 blocks that compute something lift structurally, and the remaining 72 are shown as circuits.

## Re-synthesis and behavior comparison

`decompiler::resynthesize` builds a new image in which every structurally lifted block's graph is replaced by the graph regenerated from its lifted operations, appended as a new graph record, while unlifted blocks keep their original graphs. `nvm::record` runs the original image with real host services and records each host request and response and the terminal outcome; `nvm::replay` runs the regenerated image against that trace. The two must make the same requests, by import name, version, and arguments, in the same order, and end the same way: the same status, or the same trap kind and reason.

## Evidence

| Test | What it establishes | Kind of check |
| --- | --- | --- |
| `decompiler-lossless` | Every corpus image (every test and example program, optimized and unoptimized, with and without the source map, plus hand-assembled and edited images) disassembles to text that assembles to the same model and the same bytes, and disassembly is stable. Assembly errors name their line. | Exact, over the corpus |
| `decompiler-lift` | Every structural claim in the corpus is re-checked by regeneration. At least 90% of graph blocks lift structurally. Lifted text names the source operations for known programs. A block whose weight is edited is not lifted as its original operation, and every other block keeps its evidence. Output without provenance equals output from an image with the source map and names removed. | Structural, over the corpus |
| `decompiler-behavior-trace-replay` | The regenerated image of every compiled corpus image replays the original's host trace and outcome, with and without program arguments, including programs with conditional output and programs that trap. | Sampled program inputs |
| `decompiler-behavior-scalar-equivalence` | Scalar functions of two fixtures return the same result or trap on every 8-bit input in the original and the regenerated image. | Exhaustive over 8-bit domains for the fixture functions |

The behavior comparison follows from the structural proof for lifted blocks; it checks the regeneration, trace, and replay machinery end to end. Programs are compared on the inputs they are run with, not on all inputs.
