# Memory safety in Neura 0.3.1: the safety case

> **Status:** phase 1 of the 0.3.1 memory-safety study: an argument and an inventory, with no change to the product. The code cited is `integration/0.3.1` at `6168fec2`. The accepted commits of the pointer work on `lane/031-pointer` are cited by hash and are **not yet in integration/0.3.1**: `f967b8c4`..`9fae4ec0`, `7922e965` and `2c1bef82`, `9fefc3c9`..`c9607382` with its fix `a2612508`..`e3a95a44`, and `2a59233e`..`2d54fe4b`. A later pointer commit (`f6aeac3c`) was in progress when this was written, and nothing below depends on it. Line numbers name `6168fec2` unless a row says `@2d54fe4b`.

The 0.3.1 specification states the property this page argues ([Neura 0.3.1](../lang/Neura0.3.1.md), lines 5 to 7):

> "Every valid, safe Neura program must be unable to access memory outside a live, authorized allocation, regardless of its inputs or execution schedule."

The argument has three parts:

1. **Definitions.** Section 1 says what each word of the property means in this code base.
2. **The trusted base.** Section 2 lists every place that reads or writes memory on behalf of a program where the C++ types alone do not bound the access. For each place it records the check, the test that pins the check, and whether a sanitizer run sees it.
3. **Schedules.** Section 3 explains why task interleavings and parallel workers cannot break the property.

Section 4 numbers the gaps found, and section 5 says what `program-fuzz` and the sanitizer shards cover today.

**Evidence tags.** Every claim carries one of these:

- **R:** this study read the code at the cited line.
- **S:** a read-only code survey reported it, and this study did not reread that line.
- **I:** inferred from comments or call structure.
- **O:** observed by running the program on this study's macOS arm64 Release build. Tier 3 native code is not available on that build.
- **U:** unverified.

Every test case and CTest entry named below was checked to exist with `git grep`, at `6168fec2`, or at `2d54fe4b` for the pointer tests. A name was checked, not a run: this study ran no CTest entry. The five trap programs in section 2.2 were run as **O**.

## 1. Definitions

### 1.1 Valid

There are two inputs, an NVR image and a NeuraIR file.

**A valid NVR image** is one that `nvr::load` returns without throwing `LoadError` (`src/nvr/format.hpp:35-61`, S).
- `docs/runtime/NVR.md` "Writer and loader requirements" (line 433) lists the checks, and they all run before any code executes.
- Every place that executes an image loads it first (S): `neura run` (`src/cli/commands_run.cpp:61-80`), `neura test` (`src/cli/commands_test.cpp:184`), the launcher (`src/launcher/main.cpp:196`), the debugger (`src/tooling/debug.cpp:647`), the browser runtime (`src/wasm/entry.cpp:453`) and the server worker (`src/server/request_worker.cpp:238`).
- `build` reloads the image it is about to write (`src/cli/commands_compile.cpp:407`, S).

The loader decodes first. Every count is bounded by the bytes that remain before anything is reserved, and every scalar read checks its width (`src/nvr/loader.cpp:96-164`, S). Then a `Validator` runs its passes in a fixed order (`loader.cpp:489-504`, S): types, layouts, `TRNS`, type system, constants, globals, graphs, imports, kernels, functions, entry, callbacks, `NATV` and `SMAP`. Later passes index tables that earlier passes checked, without checking them again. The order is therefore part of the argument.

Section 2.7 lists the checks. The ones the rest of this page relies on are:

- every slot index is below the frame's size (`loader.cpp:944-946`, R);
- a lane value lies inside its graph's outputs (`loader.cpp:958-966`, R);
- a field index is below its static layout's field count (`loader.cpp:1471-1486`, R);
- a derived layout starts with its parent's fields (`loader.cpp:717-733`, R).

**A valid NeuraIR program** is one for which `verify_ir(program)` reports nothing (`src/neura-ir/verifier.cpp:1959`, S); `require_valid_ir` raises E0899. A `.nir` file is never executed. `neura run` rejects one as a malformed image (`tests/backend/cli.cmake:812-813`, S), and every path from NeuraIR to execution goes through conversion, the writer and then the NVR loader (`src/backend/converter.cpp:5194,5210`, S). So for memory safety the NVR loader is the boundary, and NeuraIR validity is defence in depth.

**Consequence.** The property is claimed for every image the loader accepts, including images built by hand or by a fuzzer, and not only for compiler output. Section 1.3 states the one place where the two differ.

### 1.2 Safe

No specification page defines "safe" for 0.3.1. The exclusions the documents state, and the gates that enforce them, are below.

| Exclusion | Source text | Gate |
| --- | --- | --- |
| `Std.DynamicForeign`: native libraries, memory and calls | `docs/lang/ForeignInterop.md:9` ("Native code is outside Neura's guarantees"); `docs/lang/Tooling.md:101` (Native row) | Capability `native`, **granted by default** (`src/cli/options.cpp:32-37`, R). `--deny-native` (`options.cpp:128-130`, R) or `--deny-all` turns it off. All 13 `neura.ffi.*` services begin with `if (!granted) return denied();` (`src/nvm/ffi_provider.cpp:558` and the other 12, R at 558, 684 and 692). The library then traps with `native access denied` (ForeignInterop.md:15). Test: `backend-host` `ungranted_groups_return_capability_denied`; `stdlib-dynamic-foreign` `traps/denied` (S). |
| C imports (`import:c(...)`) | AGENTS.md "C import" row; ForeignInterop.md:3 | They become `Std.DynamicForeign` source, so the same gate applies. The embedded object is loaded by `neura.ffi.library.embedded` (S). |
| Image sections that run native code: `NATV` (an embedded object) and `CALB` (upcall entry points) | NVR.md | They act only through `neura.ffi.*`, so the same gate applies (S). The loader forbids `NATV`, `CALB` and `neura.ffi.*` imports in images with tasks (`loader.cpp:2317-2322`, S). |
| Managed pointers at the native boundary | Neura0.3.1.md:494 | Statically, E0403 (`src/neura-ir/lowering.cpp:1630,1634,2840`, S). For an erased value, `codec.convert` admits only a `MemorySegment` or nil (`stdlib/std/dynamic-foreign/internal/codec.nra:168-181`, S). Test: `pointer-qualification` `test_erasure_reflection_and_native_packing` (S). |
| Unchecked pointer variants | Neura0.3.1.md:240-242 ("No pointer API may offer an unchecked or unsafe variant") | None exists. The Pointer types are ordinary checked Neura code (`stdlib/std/core/pointer.nra`, S). |

Tier 2 and Tier 3 machine code is **not** an exclusion. `--deny-native` leaves it on (Tooling.md:101), so the JIT is inside the trusted base (section 2.4).

**Definition (answer to question 1; now in `Neura0.3.1.md` beside the property).** A run is *safe* when either of these holds:

- **(a)** it runs with the native capability denied (`--deny-native` or `--deny-all`). The accepted definition said that such a run "refuses such an image before it runs". It does not: no check at load or at the start of a run looks at the capability (a search of `src/` for `deny-native` finds only the option parser, the launcher and help text). The first `neura.ffi.*` request is answered as denied and the library traps. Native code still never runs, and so the definition holds. `Neura0.3.1.md` says what happens, not that the image is refused;
- **(b)** its image imports no `neura.ffi.*` service and has no `NATV` or `CALB` section.

Condition (b) can be checked on the image alone. Exactly 13 of the 134 host imports the standard library declares are `neura.ffi.*` (a grep of `host("neura.` in `stdlib/`, R). Every other import copies values in and out (section 2.6). A hand-built image can also bind any service the runner registers, so (b) has to be checked against the image, not the source.

### 1.3 Live, authorized allocation

**Allocation.** An allocation is one heap entry: an object, array, list, text or bytes value. It is named by a 64-bit handle.

- Handles count up from one and are **never reused** (`src/nvm/heap.hpp:47-52`, R; test `backend-heap` `handles_count_up_and_are_never_reused`).
- The only way to turn a handle into an entry is `Heap::find`, which checks the page index against the page table and a null page (`heap.hpp:134-142`, R).
- Freeing an entry stores null in its slot of the page table before its block is released (`heap.hpp:593-604`, R). A block may then be reused for a new entry under a new handle, but the old handle still finds null.

**Live.** An entry is live from its creation until one of these happens:

- the program frees it (`FreeObject`);
- the collector sweeps it;
- the storage region that owns it is released.

A handle that is not live traps:

- `InvalidHandle` (`machine.cpp:1821-1826`, R; test `backend-vm` `freed_objects_cannot_be_used`; trap program `use-after-destroy`, O at tiers 0, 1, 2 and with `--jit=on`);
- `ReleasedStorage` for a handle of a released region (`machine.cpp:1407-1415`, S; test `backend-tier` `storage_region_traps_are_the_same_in_every_tier`).

The collector does not move entries ([NVM](../runtime/NVM.md), line 279: "a non-moving tracing collector"). Widening and list growth move an entry's *element storage*, but never its header (`heap.hpp:1338,1355`, S).

**Compile-time storage rules are not part of the bound.** The compiler's storage and borrow rules reject most uses of released storage before a run, but the run-time check above is what bounds the access. One finding shows the difference: a `&int` borrow of a local, put in an enum payload and stored in a class field, is returned from its function and read in `main`. It builds, and the run traps `released storage accessed` (status 139). That is memory-safe but a missed compile-time rejection (gap 30).

**Storage handles (aliases).** `retain-cell-storage` (NVR 1.11) gives an entry a second handle (NVR.md:371).

- Both handles name the same data. The data is released only when the last handle in the group is dropped (group bookkeeping `heap.hpp:574-602` @2d54fe4b, S; `drop_handle` at `1517-1543` @2d54fe4b, R).
- Since `f967b8c4` (@2d54fe4b), each retain of an original handle takes a fresh storage handle (`heap.hpp:567`, @2d54fe4b, R). So handle consumption depends only on program events, not on collection timing.

**Authorized.** At the NVR level, an access is authorized when its handle names a live entry of the executing heap whose kind and type are compatible with the static type at the access. `typed_entry` (`machine.cpp:1830-1841`, R) and `compatible` (`machine.cpp:1853-1872`, R) check exactly that:

- an object's runtime layout must derive from the static layout;
- an array or list must have the same canonical type;
- text and bytes must match by kind.

On top of that, an element must have an index below the length, and a field an index below the static layout's field count. The loader checks the field index, and the derived-layout prefix rule (`loader.cpp:717-733`, R: a child layout has at least its parent's fields, with the same types in the same places) makes it valid for every compatible runtime layout.

**Where the source level and the image level differ.** A hand-built image can compute a reference in a graph's lanes. The runtime checks such a value with `typed_entry` (`machine.cpp:3537-3540`, R), but any live entry of a compatible type passes. So a hand-built image can name an entry it was never given, a forged handle. The access still lands inside a live entry of the right kind, of the same execution. "Authorized" in the stronger, reachability sense holds only for images produced by the compiler. That stronger claim rests on the converter only ever routing references it received, and it is argued, not checked (gap 9).

### 1.4 Any input or schedule

**Inputs** are everything a run reads:

- the program's arguments;
- host completions, including the bytes of files, sockets and native results;
- a replay trace (`neura run --replay`);
- the image itself (section 1.1).

**Schedules** come from three sources:

- **Tasks.** One cooperative scheduler runs one task at a time, on the run's thread ([Concurrency](../lang/Concurrency.md) 10.2: "One scheduler runs one task at a time"). Any choice of the next runnable task is legal (Concurrency.md 10.2, "Choosing the next task"). `--schedules N` explores choices through a `ScheduleChooser`, and the chooser's index is bounded twice (`src/nvm/schedule.cpp:37-48`; `machine.cpp:2207-2208`, S).
- **`Parallel.map` workers.** With `--parallel-workers N` (1 to 1,024), the items run on `std::thread` workers (`machine.cpp:2745-2776`, S). Each item runs in a `State` of its own, with its own heap and no scheduler (`machine.cpp:2700-2742`, R).
- **Replay.** A trace fixes the order of host completions and the task choices of a recorded run. Its parser and checks are in section 2.7.

## 2. The trusted base

Each table row gives the place, the check that keeps the access in bounds, the test that pins the check, and the sanitizer coverage.

The sanitizer column refers to Tier 2's six AddressSanitizer and UBSan shards (`.github/workflows/tier2.yml:155-245`, R). Its values:

- **yes:** ASan instruments the C++ code, at the granularity of section 2.1.
- **cap:** yes, except that ASan cannot see bytes between a list's count and its capacity.
- **no:** generated machine code that ASan does not instrument.
- **off:** the path does not run under ASan.

Section 5.2 says what the shards run.

### 2.1 Heap entries and the sanitizer's view of them

The heap takes blocks of up to 2 KiB from 64 KiB chunks in 36 size classes, and larger blocks from `operator new` (`heap.hpp:1191-1257`, S). Under AddressSanitizer a translation unit defines `NEURA_HEAP_ADDRESS_SANITIZER` (`heap.hpp:22-36`, R), and then:

- **The pool is off.** `pooled = false` unless the CMake option `NEURA_HEAP_POOL_UNDER_SANITIZERS` (OFF by default, `CMakeLists.txt:85-87`, R) is set (`heap.hpp:1228-1232`, R). Every entry then comes from `operator new` at its exact size, so ASan sees each entry's bounds and lifetime.
- **`native_pool` is false whatever the option** (`heap.hpp:1233-1237`, R), so Tier 3's inline allocation is off (`context.fast_allocation`, `tier3_steps.inc:542`, R). The sanitizer shards never run the inline allocation and append paths of section 2.4.
- **A list's elements are a separate buffer from its header** (S). ASan's bound is the buffer's capacity, so an index between the count and the capacity is not reported. After a widening, the old inline elements stay addressable (S). The heap makes no container-overflow annotations (gap 6).
- **Opt-in list annotations.** With the CMake option `NEURA_HEAP_ANNOTATE_LISTS` (OFF by default and in every release build; AddressSanitizer builds only), the heap marks a list buffer's spare capacity `[count, capacity)` as unaddressable with `__sanitizer_annotate_contiguous_container`, so an access there is reported as a container overflow (gap 6). Every tier can run with it: machine code appends without the heap only where `Heap::native_allocation()` holds, which is false in every AddressSanitizer build, and the Tier 3 interpreter returns to the heap's append under the option. CMake refuses it together with `NEURA_HEAP_POOL_UNDER_SANITIZERS`, a combination that is not tested. With the option off the objects of `machine.cpp` and `tier3_interp.cpp` are byte-identical to the build without the patch.
- **Zero-length data points at a static `empty_[8]`** (`heap.hpp:1192,1275`, S).

With the pool option on, ASan sees size-class blocks only: the pool poisons free blocks but puts no redzones between live ones (S).

### 2.2 Elements, fields, texts and views (reference state operations)

Tiers 0, 1 and 2 do every heap access through the reference `state()` (`machine.cpp:3800`; `tier2_steps.inc:763`, S). The pinned trap programs below (`tests/backend/traps/`) were run on this study's build at `--tier=0`, `--tier=1`, `--tier=2` and `--tier=2 --jit=on`, with each file's `// run-options:`. Each mode ran twice with its status checked, and once more with standard output compared byte for byte with the program's `.out` file and standard error matched against its `// stderr:` pattern. Every run agreed (O):

| Program | Status | Message |
| --- | --- | --- |
| `index-out-of-bounds` | 139 | `index out of bounds: index 2 for length 2` |
| `use-after-destroy` | 139 | `invalid reference handle: handle 6` |
| `text-slice-boundary` | 132 | `text is not valid UTF-8: text slice endpoints must be on UTF-8 boundaries` |
| `range-heap-limit` (`--max-heap-cells 32`) | 137 | `heap limit exceeded: allocation of 101 cells` |
| `uninitialized-field` | 139 | `read of an uninitialized field: field 1` |

| Place | Check | Pinning test | San. |
| --- | --- | --- | --- |
| Read and write an element (`machine.cpp:4364,4369`, S) | `checked_index`: `index >= length` traps `IndexOutOfBounds` (`machine.cpp:3986-3992`, R) | `backend-cli` `trap index-out-of-bounds` (O); `negative-index` | cap |
| Read and write a component of an aggregate element | `checked_aggregate_index` (`machine.cpp:3996-4002`, R); the loader requires `immediate < width` (`loader.cpp:1329-1345`, S) | `backend-tier` `aggregate_traps_are_the_same_in_every_tier` (S) | cap |
| Remove an element (`machine.cpp:4386`, S) | `checked_index` | aggregate case only (S); **no test for a one-word remove** (gap 13) | cap |
| Read and write a field (`machine.cpp:4169-4185`, R) | No run-time index check. The bound is static: `immediate < field_types(0).size()`, and a write fits (`loader.cpp:1469-1486`, R). The receiver passes `typed_entry` or `compatible` (R), and derived layouts keep the parent's fields as a prefix (S). An uninitialized field traps `UninitializedField` (R) | `backend-format` field-range rejections (S); `trap uninitialized-field` (O) | yes |
| Text slice (`machine.cpp:4414`, S) | `start > end` or `end > size` traps `IndexOutOfBounds`; a UTF-8 boundary check traps `InvalidText` (S) | `trap text-slice-boundary` (O); `stdlib-strings` `traps/slice-*` (S) | yes |
| Append (`machine.cpp:4014`, S) | `count == capacity` grows the list (`heap.hpp:332-341`, S). The appended handle is an explicit root across a collection (`machine.cpp:4031-4040`, S) | `backend-heap` `lists_grow_shrink_and_count_versions` (S) | cap |
| Bulk append run (`machine.cpp:4043-4103`, S) | The count is clamped by steps, heap room, storage room and `source_length - start` (`4072-4087`, S) | `backend-vm` `append_runs_stop_where_the_element_wise_loop_stops` and `image-fuzz-append-runs` (`neura_image_fuzz clamps` on mutants of the append-run seeds), each against the element-wise path under swept step and heap limits; removing the step or the heap clamp fails both (O). The storage clamp cannot bind first on a 64-bit host (gap 13). An exit whose index or end is not its loop's is a loader rejection (gap 33, closed) | cap |
| `ListPointer` (`stdlib/std/core/pointer.nra:73-155`, same @2d54fe4b, S) | Ordinary Neura code. Every element access is `values[position]`, so `checked_index` applies whatever the view's own checks say. `check_live` compares the list's `version` and reports `IndexOutOfBounds` "stale ListPointer view" (`machine.cpp:3849`, S). Memory safety does not depend on the version check | `pointer-qualification` `test_bounds_and_nil`, `test_retained_fixed_array_and_live_list`; `backend-heap` `stale_list_pointer_recovers_bounds_trap_class` (S) | cap |
| Storage-handle retain (`machine.cpp:4158-4167`, S) | `typed_entry`; rejects a region-owned cell (`InvalidRegion`) and a scheduler object (`InvalidTaskOperation`); checks `HandleLimit`; adds no cells (S) | `backend-heap` `retained_cell_storage_has_independent_reachability`, `retained_cell_storage_executes_in_every_tier_and_round_trips`, `retained_cell_storage_rejects_region_entries` and `collecting_an_unreachable_storage_alias_preserves_the_cell`; @2d54fe4b also `retaining_consumes_handles_independently_of_collection` and `a_storage_group_of_three_keeps_one_mark_per_handle`. **No test for the scheduler-object rejection** (gap 10) | yes |
| `FreeObject` on a storage handle (`machine.cpp:4295-4298`, S) | `InvalidHandle` "pointer-owned storage is released by collection" | **none found** (gap 10) | yes |
| Size arithmetic (Collections.md:93) | `add_elements`, `allocation_bytes` and `grow_capacity` throw past `PTRDIFF_MAX` (`src/nvm/addressable.hpp:12-29`, S). Lengths beyond `Heap::max_elements` trap `HeapLimit` (`machine.cpp:4269,4331,4343`, S). Concatenated text beyond `int32` traps `InvalidText` (`machine.cpp:4204-4210`, S) | **none found** for any of the three (gap 13) | yes |
| Semantic heap limit | `ensure_heap_cells` traps `HeapLimit` and keeps `next_collection_ <= max_heap_cells` (`machine.cpp:1765-1784`, S). The paths that add cells without it each do their own arithmetic: the bulk append and Tier 3's inline allocation. A retain adds no cell (S) | `trap range-heap-limit` (O); `backend-vm` `resource_limits_trap` (S) | yes |

**Allocation failure.** The accepted answer makes host memory exhaustion one defined fatal outcome, not a trap. It is implemented (NVM.md, "Determinism, limits, and observability", **Host memory**).

- **The handler.** `platform::end_process_when_host_memory_runs_out` (`src/platform/host_memory.cpp`, R) installs a new handler. It is called from `tool::start` (`src/cli/tool.cpp`, R: 17 of the 18 tools in `src/cli/tools`, and `neura-new`, `neura-package` and `neura-dev`) and from `runner::run` (R: a native executable's launcher, a request worker and the service worker). The `neura` dispatcher (`src/cli/main.cpp`) and `neurad` (`src/cli/tools/neurad.cpp`) install it in `main` (R). The `neura-server-host` listener does not, until a patch for it lands. A failed `operator new`, and so a failed growth of any standard container, then writes `neura: fatal: out of host memory` with one `write(2)` and calls `_Exit(71)`. It allocates nothing and takes no lock, so it is safe on any thread and under native frames. No `catch` can swallow the failure, because nothing is thrown.
- **Exceptions that are thrown without an allocation.** `std::bad_array_new_length` from `addressable.hpp` and `std::length_error` past a container's `max_size` are thrown, not allocated. Such a size is one the runtime should have refused first with a limit trap, so it counts as a bug: `neura: fatal: internal error: <what()>` and status 70. A `std::bad_alloc` that reaches the same places (only in a host with no handler) is status 71. They end the process:
  - in a parallel item, which used to turn any exception into an `InvalidTaskOperation` trap (`run_item`, `machine.cpp`, R). `backend-vm` `sizes_refused_before_allocation_end_as_internal_errors` reaches it with `tests/backend/size-refusal-in-item.nvra`, with one and two workers;
  - at the tool's top level (`core_options_main` and `core_protocol_main`, `src/cli/driver_core.cpp`, R). `backend-cli` reaches `core_options_main` with `tests/backend/size-refusal.nvra` (an array of 2^60 - 1 words, within `max_elements` but past `PTRDIFF_MAX` with its header).
  - No test reaches `core_protocol_main`'s catches, the `runner::run` install or the `strdup` check: they are read, not tested.
  - The launcher and `neura-server-host` mains need the same handler; patches for them were written but are not applied.
- **Exceptions to the rule, documented.**
  - The wasm runtime converts a failed growth to a `HeapLimit` trap (`machine.cpp:556,589`, S).
  - Under AddressSanitizer the sanitizer's allocator reports and exits by itself.
  - Native buffers a host service allocates on the program's request report the failure as that request's error: `neura.ffi.alloc`, locked secret memory and zero-copy staging.
  - The JIT's code mapping falls back to the portable interpreter (`tier2.cpp`, R) and the io_uring rings to `poll(2)` (`pending_requests.cpp`, R).
- **The audit of C allocation results.** A grep of `src/` for the `malloc` family, `strdup`/`strndup`/`_strdup`, `posix_memalign`, `VirtualAlloc`, `HeapAlloc`, `LocalAlloc`, `GlobalAlloc`, `MapViewOfFile`, `CoTaskMemAlloc` and `mmap` finds every result checked except one. The service worker's `putenv(strdup(...))` (`src/service/worker.cpp`) passed a null to `putenv`; it now ends as above. `src/kernels` allocates nothing with `malloc` or `realloc`. SQLite, OpenSSL and Vulkan are outside the audit.

### 2.3 Slots, frames, constants and globals

| Place | Check | Pinning test | San. |
| --- | --- | --- | --- |
| Slot read and write, all tiers (`machine.cpp:3518-3519`, R; `tier1_steps.inc:140`, S) | Loader: slot index below the frame size, and the descriptor type equals the slot type (`loader.cpp:944-950`, R); result and call-result slots, with multi-word results fitting (`loader.cpp:971-1002`, S) | `backend-format` slot-range rejections (S) | yes |
| Constants (`machine.cpp:3520`, R) | `index < constants.size()` and same type (`loader.cpp:952-957`, R) | `backend-format` (S) | yes |
| Graph lanes (`machine.cpp:3521-3541`, R) | `index + lane_count <= outputs` (`loader.cpp:958-966`, R). A lane must be 0 or 1, else `NonBinaryLane`; a reference lane passes `typed_entry` (R) | `backend-format` lane rejections (S) | yes |
| Frame push (calls, spawns, parallel items, callbacks) | `parameter_count <= frame`; frame types valid (`loader.cpp:1871-1884`, S); `--max-frames` | `backend-format` (S) | yes |
| Globals | `immediate < globals.size()`; a global write fits (`loader.cpp:1496-1507`, S) | `backend-format` (S) | yes |

### 2.4 Tier fast paths, deoptimization and on-stack replacement

**Tiers 0 to 2.**
- Tier 0 and Tier 1 commit every state operation through `state()` (section 2.2).
- A Tier 2 region holds slots in registers. `register_count` bounds the register index when the region is generated (`src/jit/compiler.cpp:147`; `x86_64.cpp:311`, S).
- Tier 2 machine code (`--jit`) touches only the register array, flags and context fields (S). Its heap work goes through the `state` and `check_reference` helpers.
- A region allocates nothing, so no collection runs while a reference lives only in a register (`tier2_steps.inc:15-17`, R).

**Tier 3** reads and writes the heap inline, through the heap's published layout (NVM.md:144):
- in its IR interpreter (`tier3_interp.cpp`, portable C++);
- in machine code on x86-64 Linux only (`tier3_emit.cpp`, S; NVM.md:116).

| Place | Check | Pinning test | San. |
| --- | --- | --- | --- |
| `Lookup` (handle to entry) | Handle below `HandleTable::flat_limit`, then a null entry in the flat table, failing; a handle at or above the limit takes the paged path: page index below `HandleTable::count`, then null page, then null entry, each failing (`Kind::Lookup` in `tier3_emit.cpp`, S). The flat table is meant to hold exactly the paged table's entries: creation, adoption and `free` write it and the sweeps clear it (`heap.hpp`, R), and `Heap::check` compares the two for every live handle below the limit (R). The table exists on Linux only, and not under AddressSanitizer | `backend-tier3` (S); `backend-heap` (O: passes, Linux x86-64, 2026-12-15) | interp yes, native no |
| `TextEqual` (inline read of two texts' bytes) | Each operand goes through `typed_entry` (`Lookup` and `CheckKind`) first (`tier3_build.cpp`, R). The loop compares the two lengths, then reads `length` bytes at the entry's inline data offset, eight at a time only while eight remain (`text_equal` in `tier3_emit.cpp`, R; `tier3_interp.cpp`, R). It relies on a text entry holding its bytes inline: `create_text` and `create_text_parts` are the only makers and both do, and `widen` applies to arrays and lists only (`heap.hpp`, R). No verifier rule or assertion states that | None by name. `backend-tier3` builds and verifies its corpus with the op in it; the eight benchmark images agree with tier 1 under `NEURA_TIER_CHECK=2` (O, Linux x86-64, 2026-12-15) | interp yes, native no |
| `TextKernel` (inline scan of a text's bytes) | The text operand goes through `typed_entry` first (`tier3_build.cpp`, R). The scan loops were not reread for this table (U) | None by name; as `TextEqual` | interp yes, native no |
| `PureKernel` (a C kernel called from native code) | Each text operand goes through `typed_entry` first, and its length is the `LoadLength` of that entry (`tier3_build.cpp`; rules V12 and V17). The kernel reads as far as the length says and checks its own offsets, as on the helper path; it writes nothing but the place of its scalar in the context | `kernels_give_what_their_helper_does_part_1` to `_6`, `the_verifier_rejects_a_direct_kernel_call_that_is_not_the_tables` | interp yes, native no |
| `FastOp` (text slice, integer text, concatenation, text construction, empty collection) | `tier3_native_fast_op` returns to the helper path unless fast allocation is on, a handle is left and the collection point is not reached, and for a slice unless the handle names a text entry (`tier3_steps.inc`, R for the entry and the slice's first checks; the other kinds U). A safepoint under V6 and V7 like an inline allocation (`tier3_verify.cpp`, R) | The frame-state test of `backend-tier3` names it as a commit-state op (R); no test names the fast-path refusals | **off** as inline allocation (section 2.1) |
| `CheckNotNil`, `CheckKind`, `CheckInit`, `CheckIndex` | Kind byte and type id; `cmp i, len; jae` unsigned (`tier3_emit.cpp:1535-1566`, S) | `backend-tier3` (S) | interp yes, native no |
| `LoadElement` and `StoreElement` | **No check of their own.** A dominating `CheckIndex` or `Guard`, or the `BoundsProven` flag (`tier3_emit.cpp:1619`; `tier3_interp.cpp:433,453`, S) | `backend-tier3` (S) | interp yes, native no |
| `LoadField`, `LoadLength`, `LoadData`, `LoadStorage`, `LoadTag` | **Builder order only:** the builder emits `typed_entry` as `Lookup` and `CheckKind` before them (`tier3_build.cpp:963-972`, S). No verifier rule ties a load to its check (gap 4) | `backend-tier3` (S) | interp yes, native no |
| `Widen` (a store that may widen) | Calls `tier3_set_element`, which does `heap_.set_element(heap_.find(handle), index, bits)` with no null or index check (`tier3_steps.inc:434-445`, R; `heap.hpp:252-261`, R). It relies on the builder's `CheckIndex` just before it (`tier3_build.cpp:1100-1106`, R). `Widen` names no guard, and no verifier rule covers it (gap 3) | `backend-tier3` `a_value_wider_than_a_narrow_collection_widens_it_and_the_widened_storage_is_read_inline` | interp yes, native no |
| Inline allocation and append | Handle limit, page, chunk room and capacity are checked, and growth runs in a cold path (`tier3_emit.cpp:1698,1787`, S); room comes from `next - live` (`tier3_interp.cpp:126-136`, S) | `backend-tier3` (S) | **off** (section 2.1) |
| Frame slots | Lowering refuses `imm >= slot_count` (`tier3_lower.cpp:1155`, S). The interpreter reads `slots[in.imm]` unchecked, relying on the loader and the builder (`tier3_interp.cpp:257`, S) | `backend-tier3` (S) | interp yes, native no |
| Deoptimization and frame materialization | The stub writes `[values + 8*v]`, where lowering enforces `v < insts.size()` (`tier3_emit.cpp:519`, S); the array only grows (`tier3_steps.inc:628`, S). For inlined levels, only V3 (verify-only) checks `state.slots.size()` against the frame (`tier3_steps.inc:240,285`, S) | `backend-tier3` `materializing_three_inlined_levels_builds_the_frames_push_frame_builds` | interp yes, native no |
| On-stack replacement and entry | Initialized flags, widths, frame room and `tier3_clean_entry` (`tier3_steps.inc:870-887`, S); every entry into a loop passes through its preheader (NVM.md:132) | `backend-tier3-osr-preheader` (Linux x86-64 only) | native no |

**Removing a check on a proof.** In each case below the runner derives the proof itself from the image's graphs; none is trusted from image metadata.

| Removal | Where | What makes it sound |
| --- | --- | --- |
| Interval proof | `tier3_range.cpp:930-940` (S) | The intervals are 128-bit (NVM.md:132) |
| `BoundsProven` | `tier3_range.cpp:982-988` (R) | Sets the flag on an access whose guard was removed. V10 accepts the flag without proving the bound again (`tier3_verify.cpp:1373`, R; gap 2). While passes still move reads, the access names the length of its proof, which V10 checks like a bounds check (gap 31) |
| Hoisted heap bounds | `guard_heap_bounds` (S), with `stable_length` (`tier3_range.cpp:1222-1232`, R) | No effect in the loop but a `StoreElement`, and `Widen` is an effect (`tier3_passes.cpp:133-150`, R) |
| LICM preflight | `tier3_licm.cpp:297-371` (R) | Refused when the loop has a safepoint, meaning a `Helper`, `Call`, `StateCall`, `AllocObject`, `Append` or `FastOp`, or a `Widen` |
| LICM of `Lookup` and `CheckKind` | `tier3_licm.cpp`, `hoist_one` (R) | Refused when the loop has a `Helper`, `Call` or `StateCall`. An `AllocObject`, `Append` or `FastOp` in the loop does not refuse it: the entry does not move, its kind and type are written once, and it is not freed while a frame names its handle, which V6 requires there. Every other heap check and read is refused by any safepoint, except the length, version, data pointer and storage width of a list where every append in the loop goes to one other list that a guard in front has told from it, and no store in the loop can widen a list |
| Value numbering of checks | `tier3_passes.cpp:731-930` (S, partly read) | — |

The nil receiver hint (`NILP`) is metadata, but it removes only `CheckNotNil`, and `Lookup` still fails on handle 0. Tier 0 also re-checks receivers whatever the hint says (`machine.cpp:1843-1851`, R). Test: `expressions-nil-elision` with a wrong hint (S). `LIFT` hints are proved again by the runner: "A hint is a claim, never evidence" (`src/lift/hints.hpp`; `lift.cpp:112-176`, S). Tests: `backend-tier` `a_wrong_hint_falls_back_to_the_reference` and `a_corrupted_section_is_ignored`; `lift-proof` (S).

**Independent checkers run only when asked.** Tier 3's IR verifier (rules V1 to V11, `tier3_verify.cpp`) and the register-allocation checker (`mir::check`) run when `verify_enabled()` is true. That holds in a build without `NDEBUG`, or with `NEURA_TIER3_VERIFY=1` (`tier3_build.cpp:2075-2086`, R). The repository does not set `NDEBUG` itself (no match in `CMakeLists.txt`, R), so CMake's defaults apply. This study's build cache has `CMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG` and `CMAKE_CXX_FLAGS_RELWITHDEBINFO=-O2 -g -DNDEBUG` (`build/CMakeCache.txt:43,46`, R). CMake gives GCC the same defaults on CI (I). So:
- the default Linux x86-64 configuration, Tier 3 native, runs with neither checker;
- in the sanitizer shards the checkers run only in the entries that set `NEURA_TIER3_VERIFY=1` themselves (R by grep): `program-fuzz`'s Tier 3 modes, `expressions-nil-elision`, `hook-references`, `backend-tier3-guarded-preheader`, `lifetime-programs`' `eager-verify` mode, `pointer-qualification`, and the matching and parameter equivalence programs.

**Verification changes what runs.** `verify_enabled()` also forces full frames: `tier3_full_frames_` is set when `tier3::verify_enabled()` is true (`machine.cpp:490-495`, R). A verified run therefore does not run the sparse frames that a release run uses. The survey reports one exception: hook builds with a frame seed verify sparse frames too (`tier3_build.cpp:1985`, S). Evidence about release Tier 3 therefore needs runs with the verifier off as well as on, and without `--profile`. No `program-fuzz` mode has both (below).

Safety of Tier 3's inline accesses in a release build therefore rests on the builder and the passes being correct (gap 1). Two kinds of evidence back that today:
- `program-fuzz`, whose Tier 3 runs on Linux x86-64 are differential but **not of the shipped variant** (section 5.1);
- the verifier's negative tests in `backend-tier3`, for every rule including V6, V7 and V10 (S);
- the expected-output suites, such as `stdlib-*`, `doc-examples` and `lifetime-programs`. They run `neura run` in its default configuration on Linux x86-64 CI, but they compare against fixed outputs, not across tiers.

**Which variant ships.** `tier3_variant()` (`tier3_steps.inc:34-42`, R) picks one of four variants:
- `Profile` under `--profile`, which inlines nothing and whose heap writes and allocations go through the reference operations (`tests/backend/tier3_heap_tests.cpp:58-59`, R);
- `Checkable` under `NEURA_TIER_CHECK=1`;
- otherwise `Standard` when frames are full, and `SparseFrames` when they are not.

A plain `neura run` on Linux x86-64 runs `SparseFrames` with the verifier off. Every `program-fuzz` mode either passes `--profile` (`program-fuzz.py:1507`, R), which includes its `default-jit-on` modes, or sets `NEURA_TIER3_VERIFY=1`, which forces full frames (the `-inline` modes, `program-fuzz.py:1460-1464`, R). So **no differential test ran the shipped variant** before a later change added the `shipped`, `shipped-eager` and `shipped-after` modes (`program-fuzz.py`, R): no `NEURA_TIER3`, no verifier, no `--profile`, against a tier 0 reference without `--profile`. The one entry that runs sparse frames, `backend-tier3-frame-recovery`, forces verification through its frame seed (S). This is part of gap 1.

**Executable memory.** Code is mapped read-write, copied, then made read-execute, and is never writable and executable at once. On Apple arm64 it uses `MAP_JIT` with `pthread_jit_write_protect_np` (`src/jit/jit.cpp:217-260`, S).

### 2.5 The collector, roots and handles held across collection

The collector is a non-moving mark and sweep (`machine.cpp:1695-1763`; sweep in handle order, `heap.hpp:701-728`, S). Its roots (`machine.cpp:1695-1740`, R) are:

- constants and initialized globals;
- the initialized slots of every frame of every task;
- regions;
- finished tasks' results, parked senders' values and select arms;
- explicit `temporary_roots`, which every state operation that allocates passes for its operands;
- a `Builder` in flight.

A collection runs only at an allocation or a growth. A reference missed by the roots would make its entry swept. A later access then finds null and traps (section 1.3); it does not read freed memory. That holds as long as the only things held across a collection are handles. The exceptions are raw `Heap::Ref`s, `ElementView`s, `string_view`s and native entry or data pointers. Each is bounded only by an invariant:

| Holder | Invariant | Checked by |
| --- | --- | --- |
| `append_element` keeps `Ref item` across a collection (`machine.cpp:4031-4040`, S) | the handle is a root, and headers do not move | argued |
| `run_kernel` passes element storage in place to C (`machine.cpp:4655-4739`, S) | "nothing between here and the copy-back changes the heap" | argued |
| Tier 3: no raw `Ptr` across a `Helper`, `Call` or `StateCall`; no element-data `Ptr` across any safepoint or a `Widen`, except across an `Append` to another list that a guard has told from the pointer's own, under the same condition on the handle as an entry `Ptr`; an entry `Ptr` (a `Lookup`) across an `AllocObject`, `Append` or `FastOp` only where that op's frame state names its handle, or the handle is a run constant or nil. An inlined append can retain a field's handle and entry when the frame names the owner, because its collecting slow path ends the activation | V6 | verify-only (`tier3_verify.cpp`, `pointers` and the end of `roots`, R); negative tests for each of the three in `the_verifier_rejects_a_crafted_violation_of_each_rule` |
| Tier 3: every reference live across a helper is in the deoptimization state | V7 | verify-only (`tier3_verify.cpp:1127`, S); An inlined append has the same exception as V6 for a field of a saved owner. V7 skips `StateCall` on the grounds that "a region allocates nothing". Since 0.3.1 native code holds entry addresses across inline allocations, appends and fast ops, so a state that failed to name a live handle there would leave a freed entry's address in use, where before the next access looked the handle up again and failed safely. V6 and V7 are what rule that out, and they run only under `NEURA_TIER3_VERIFY=1` |

No host provider holds a heap reference. A `HostValue` is a deep copy (`host.hpp:22-31`, S), and a pending request keeps only a slot and a block number (`machine.cpp:980-986`, S).

Tests:
- `backend-vm` `garbage_collection_*` (S);
- `backend-tier3` `heap_runs_match_tier_0_at_every_heap_cell_limit`, which collects at every allocation, and `the_verifier_rejects_pointers_where_they_must_not_be`;
- **no test of a collection while a host request is pending** (gap 18).

### 2.6 Host providers and kernels

**The boundary.**

- **Binding.** An import binds only to a registered service of the same name, version and full signature (`host.cpp:52-75`, S).
- **Requests.** Arguments are copied out when the request is issued, under the heap budget (`machine.cpp:3816-3821,3872-3916`, S).
- **Completions.** A completion goes through `host_to_value` (`machine.cpp:3918-3977`, R), which builds fresh entries and checks:
  - a bool is at most 1;
  - numeric bits fit their width;
  - text is UTF-8;
  - a tuple has the layout's arity;
  - a collection uses one representation, bytes or elements;
  - the nesting depth is at most 128;
  - the host-cell budget is charged before anything is reserved.

  Each intermediate entry is a temporary root. The slot is stored only after the conversion returns (`machine.cpp:1194-1223`, S).
- **No provider receives a heap reference.** So no service writes into a program's buffer after the request has been issued, and a collection, resize or free between request and completion cannot affect a provider (S).
- **Asynchronous buffers belong to the provider:**
  - `MSG_ZEROCOPY` uses a private staging map (`socket_provider.cpp:1700-1731`, S, Linux only);
  - TLS overlapped I/O uses a `shared_ptr` buffer (`tls_provider.cpp:1272-1293`, S);
  - pending writes copy into a `shared_ptr<const std::string>` (`socket_provider.cpp:2321`, S).

**Classification.** The survey classified all 134 imports:

- **121 copy values only.** They bound lengths, for example reads at `min(max, 1 MiB)`, and look IDs up in tables on every attempt (S).
- **The 13 `neura.ffi.*` imports touch raw memory.** `neura.ffi.read` and `neura.ffi.write` dereference any address, checking only that the length is at most 16 MiB and the address is not null (`ffi_provider.cpp:683-700`, R). They are the exclusion of section 1.2. Inside it, the checks are Neura code: `MemorySegment.check` (`stdlib/std/dynamic-foreign/memory-segment.nra:208-215`, S).
- The secret-memory services (`neura.memory.lock.*`) give the program host-owned buffers addressed by handle. Their range check is `offset + count <= size`, with no wrap (`secret_services.cpp:201-204`, S).

Tests: `backend-host` and `backend-vm` cases for binding and copying (S). There is **no test for** a bool above 1, invalid UTF-8, a representation mismatch or nesting beyond 128 in a completion (gap 15).

**C kernels** (`src/kernels/*.c`):

- **Binding.** The loader checks every `KERN` entry against the runtime kernel table and its signature (`loader.cpp:877-929`, S).
- **Views.** `run_kernel` passes read-only views in place when the storage width matches, and copies everything else into buffers sized by `allocation_bytes`. Writable results are copied back clamped to the length (`machine.cpp:4568-4789`, S).
- **No run-time bound on the C code.** Each kernel is trusted to stay within the `.len` and `.cap` it is given (S, per-kernel table in the survey).
- **Sanitizers.** The kernels are built with `CMAKE_C_FLAGS`, so the sanitizer flags reach them; the target only adds options (`CMakeLists.txt:155-177`, R). An in-place view into a list buffer inherits the gap at a list's spare capacity.

Tests: `kernels-*`; `backend-heap` `narrow_read_only_kernel_views_run_in_place` and `writable_kernel_views_are_copied_and_written_back_on_success_only` (S).

**Other boundaries.**

- **The GPU graph device** (`src/nvm/graph_device.*`) evaluates graph lanes only. Lane values are checked again as in section 2.3. Not surveyed further (U).
- **The debugger** cannot write a program's state: it advertises `supportsSetVariable: false` (`src/tooling/debug.cpp:1417`, R).

### 2.7 Untrusted files: images, NeuraIR and traces

| Input | Checks | Pinning tests | San. |
| --- | --- | --- | --- |
| NVR decoding | Counts are bounded by the remaining bytes and by caps (2^24 elements, 256 MiB image), widths are checked, text is UTF-8, no trailing bytes, sections have no gaps or overlaps, are ascending and unique, and required flags match (`loader.cpp:96-164,2052-2157`, S) | `backend-format` `every_truncation_is_rejected` and about 60 more cases (S) | yes |
| NVR validation | Section 1.1, and about 150 conditions in `loader.cpp:479-1961` (S) | `backend-format`, `hook-references`, `hook-operations` (S). **About 30 rejection paths have no test** (gap 14) | yes |
| `NILP` | Dropped as a whole section when malformed (`loader.cpp:2214-2242`, S); never trusted for memory (section 2.4) | `backend-format` `malformed_non_nil_receiver_hints_are_dropped_as_a_section` (R: name exists) | yes |
| `LIFT` | A bounded decoder; anything malformed gives an empty table (`src/lift/hints.cpp`, S); proved again | `backend-tier` (above) | yes |
| `NAME` | Index at most 2^20, text length at most the remaining bytes (`src/nvr/names.cpp:25-33,55-73`, R). **Each 13-byte record can resize a vector to 2^20 + 1 entries, so a small section can ask for very large allocations** (`names.cpp:56-62,79-84`, R) (gap 26; denial of service, not out of bounds) | **none found** | yes |
| `.nir` | Bounded counts, symbol and file references in range, depth limit, no trailing bytes (`src/neura-ir/nir_format.cpp:935-995`, S). `read_nir` runs the verifier only when laws are present (`nir_format.cpp:1233-1236`, S); every executing path verifies later | `backend-nir` `corrupt_files_are_rejected` (R: name exists) | yes |
| A `.nir` file's own library identity | `trusted_pointer_declaration` and the host and kernel binding gates key on the `library_path` the file records (`nir_format.cpp:1075-1077`, S). Only the import path checks that identity against the installed library (`source_loader.cpp:904-934`; `linker.cpp:171-209`, S); `neura build x.nir` does not (`commands_compile.cpp:186-212`, S) (gap 11) | **none found** for E0706 or E0707 identity rejection | — |
| Library visibility in a `.nir` body | A body, static constant or declaration of a file that is not a library file may not reach a standard library declaration that source could not (`src/neura-ir/visibility.cpp`, `verify_library_visibility`, checked at every `require_valid_lowered_ir` call); library identities are checked first (`check_artifact_library`, `link_artifacts`). This holds the invariants the library builds on "only the library can make this" (seals) against naming, not against every route: a crafted `.nir` can still obtain a value of a library-internal type ([Project](../Project.md#neurair-and-optimization)); it is not a bounds check | `backend-nir` `program_bodies_reach_the_library_only_as_source_can` | yes |
| Replay trace | Bounded tokens and escapes, depth at most 128, versions 1 to 3 (`trace_file.cpp`, S). The recorded request must equal the live one: import, version and arguments (`trace.cpp:101-131`, S). **The completion is not checked against the request**, so a forged trace can answer anything well typed (gap 16) | `backend-host` `trace_files_round_trip`; `backend-concurrency` `a_perturbed_trace_reports_the_first_difference` (S) | yes |
| Launcher container | Footer bounds, CRC and lengths (`src/launcher/container.cpp:106-241`, S). Owner: the Windows work | `native-container` (S) | **off**: excluded from the shards |

### 2.8 Scheduler operations and region tokens

The loader checks a scheduler operation's arity, operand types, transferability and targets (`loader.cpp:1011-1263`, S). Several types are known only at run time, and the runtime checks them:

| Operation | Run-time check | Pinning test | San. |
| --- | --- | --- | --- |
| Join and IsFinished | `child_task(id)`. For Join, the result slot is absent exactly when the task returns void, and is otherwise assignable from the task's result type, else `InvalidTaskOperation` "join result does not match the task" (`machine.cpp:2909-2917`, R) | `backend-concurrency` `join_slot_must_match_the_child_result` | yes |
| Take | A value is stashed and assignable to the result slot (`machine.cpp:3100-3104`, R) | **none found** (gap 29) | yes |
| Channel send and try-send | `channel(handle)` must name an open channel in the scheduler's map, else `InvalidTaskOperation` (`machine.cpp:2297-2303`, R); the value's type must be assignable to the element type (`machine.cpp:3117-3122`, R) | **none found** for either message (gap 29) | yes |
| Select send arm | The element type (`machine.cpp:3241`, S) | **none found** (gap 29) | yes |
| GuardEnter | `guard(handle)` lookup (`machine.cpp:2574`, R); the guarded type must be assignable to the result slot (`machine.cpp:3178-3184`, R) | **none found** for the message (gap 29) | yes |
| Parallel finish | The result element type (`machine.cpp:2870-2873`, S) | **none found** for the run-time trap (gap 17 covers the other item refusals) | yes |
| Region tokens | The loader marks slots that hold an `enter-region` token and follows them through slot moves only (`loader.cpp:1886-1915`, R in part), so a token moved through lanes or a field is not seen at load (S). At run time `region_index` finds the token among the task's live regions or traps `InvalidRegion` "not a live region of this task" (`machine.cpp:1438-1445`, R), and frame ownership is checked at release (`machine.cpp:4237-4240`, S) | `backend-tier` `storage_region_traps_are_the_same_in_every_tier`, whose case 5 expects "is not a live region of this task" (`tests/backend/tier_programs_tests.cpp:1096`, R) | yes |

The run-time lookups bound the memory a forged or misrouted operand could reach. Scheduler objects live in maps keyed by handle, and a region token is matched against a sorted list. The load-time tracking adds diagnostics, not safety (gap 27).

## 3. Schedules

The argument has two halves, one for tasks and one for parallel workers. Neither depends on the compile-time isolation rules for memory safety. Those rules (Concurrency.md 5.1 to 5.3, and 8.1 for monitors) give determinism and atomicity. Memory safety follows from where the checks run.

### 3.1 Tasks: one thread, checks at each access, no cached fact across a switch

1. **One OS thread for the program.** All tasks of a run share one `State` and one heap on one thread (Concurrency.md 10.2; `machine.cpp:2203-2211`, S). No C++ data race between tasks is possible. Some providers start host threads of their own, as Concurrency.md 10.4 allows: it says only that the driver starts none. They are TLS connection workers (`tls_provider.cpp:520,658-670`, S), a detached DNS resolver (`client_socket.cpp:201-215`, R) and the HTTP fetch pool (`http_fetch_provider.cpp:1064-1129`, S). They capture provider state by `shared_ptr` or by copy, and no provider holds a heap reference (section 2.6). Their results reach the program only as completions on the run's thread, so they cannot touch program memory. Their own synchronization is part of gap 8.
2. **Every access is checked against the heap as it is at that moment** (sections 2.2 and 2.3). Another task's actions before the access are like any earlier action of the same task. They can free an entry, grow a list or trigger a collection, and the check then traps.
3. **No compiled code survives a task switch.** A switch happens only when a task parks, finishes, or reaches a poll that finds its quantum spent (Concurrency.md 10.2).
   - Tier 2 checks a `Budget` at each checkpoint. If the scheduler's quantum could be reached before the next checkpoint, the region or function program ends at that block, and tier 1 runs on. "The step limit, the scheduler's quantum, and the caller's allowance cannot be reached inside the region, so the trap or the park happens at the same block, at tier 1" (`tier2_steps.inc:8-14`, R). Interpreted regions do this at `326-340` (R) and function programs at `583-605` (R). For Tier 2 machine code (`--jit`) this study did not read the emitted budget check; that it does the same is inferred from the shared region code (I).
   - A scheduler exit ends a region (`tier2.cpp:832`, S).
   - Tier 3 did not run with a scheduler at the cited base (`tier3_ready()` was `tier3_ && !scheduler_`, `tier3_steps.inc:27-32`, R). It does now, under the same rule as Tier 2 ([Tier 3 with tasks](../runtime/NVM.md#tier-3-with-tasks)): each checkpoint also compares the polls with the quantum, the poll that ends a turn runs at tier 1, and a scheduler exit or host request leaves native code. So no native code is live across a switch.

   So every fact compiled code has proved or hoisted, such as a length, an entry pointer or a preheader guard, is gone before another task runs. On re-entry it is checked again (OSR passes through the preheader, NVM.md:132).
4. **Transfers are checked at run time as well.** The compiler's rules decide which values may cross a spawn or a channel (Concurrency.md 5.1). The runtime walks every object reachable from a transferred value (`check_transferred`, `machine.cpp:2232-2275`, R in part). It traps `InvalidTaskOperation` on a mutable collection or a layout missing from `TRNS`, and validates the boxes of retained Cells (`TRNS` 1.11). It ends early only at a reference whose static type cannot reach an unmarked layout in this image (`nvr::proven_transfers`), which rests on the loader's type rules and not on the compiler's analysis. Concurrency.md 8.1 states the same. The run-time walk is what holds when the compile-time rule misses a case. A type cycle is one such case (gap 32): the task analysis accepts at a spawn a closure that captures an enum able to hold a list. It caches a provisional `true` for the members of a type cycle (`task_analysis.cpp:279-363` at the cited base). At run time `check_transferred` traps 132 "transferred handle has an unmarked layout" in every tier, so nothing is shared (gap 32).
5. **The visibility edges of 5.4** (@2d54fe4b: spawn, join, send and receive, close, cancel, `AtomicInt64`, `Guarded<T>.with`, synchronized calls) are orderings among events on that one thread. They need no fence for memory safety.

What the pointer commits add, by hash and not yet in integration/0.3.1:

- **`2c1bef82`:** `ConstPointer` is no longer transferable, through a spawn, a channel or a `const` global read by a task (5.4 @2d54fe4b: "a `ConstPointer` stays in its task"). Tests: `tests/concurrency/parallel-globals.py`, `tests/pointer/qualify.py`.
- **`3d284e0c`:** closes the ways guarded state could escape its guard:
  - `Guarded.init` accepts only a transferable `T`;
  - a `create` initializer must be task-safe;
  - a `with` body that stashes state into a global is rejected.

  UI tests `guarded-init-alias`, `guarded-create-global`, `guarded-with-returns-guard` and `guarded-with-stash`. The schedule tests `tests/concurrency/schedules/guarded-tests.nra` run both unoptimized and optimized (`d21a6a85`, `b9c1431c`).
- **`fe20b98b` and `2389c1b6`:** `Std.Concurrent` handles cannot be `Parallel.map` items, directly, nested, or through a `const` global (E0602 and E0601). UI tests `handle-parallel-item`, `handle-const-global-item` and `handle-nested-item`.
- **`2d54fe4b`:** declares the six remaining pointer types with their task rules, and adds checks to `tests/pointer/qualify.py` that every kind is rejected as an item and through a `const` global.

These are rejections. They keep accepted programs deterministic and keep guarded state behind its guard. By point 2 above, a program that broke them, or a hand-built image that forged a handle to another task's list (section 1.3), would still be memory-safe. Its result would differ, not its memory behaviour.

### 3.2 Parallel workers: separate heaps, deep copies, shared read-only data

1. **A separate state per item.** `run_item` builds `State child(image, limits, item)`, with its own heap and no scheduler (`machine.cpp:2700-2742`, R). A handle is an index into the child's own page table, so a forged handle in an item can only name the item's own entries.
2. **Values cross by deep copy.** `export_value` (`machine.cpp:2590-2647`, R at 2600-2630) walks the value into a `PortableGraph`:
   - text and bytes are copied as bytes;
   - an object must have a layout in `transferable_layouts` and be neither a scheduler object nor a storage handle, otherwise `InvalidTaskOperation` (`2620-2622`, R).

   `import_value` (`2649-2678`, S) builds fresh entries in the receiving heap and roots each one as it goes. The result's type is checked with `assignable` (`2873`, S).
3. **Globals are a const snapshot.** `snapshot_globals()` exports every initialized transferable global into a `shared_ptr<const GlobalsSnapshot>` that the workers share read-only (`machine.cpp:2679-2695`, R).
4. **A host request in an item is refused** as `InvalidTaskOperation` "a parallel item issued a host request" (`machine.cpp:2733`, R). Items have no scheduler, so Tier 3 can run in them.
5. **C++ state shared between worker threads:**

   | State | Synchronization |
   | --- | --- |
   | `const nvr::Image&` | immutable |
   | parent limits | written only in the constructor (S) |
   | `kernel_views_in_place` | atomic (`machine.cpp:196`, S) |
   | `TierCache`: lifted blocks, regions, Tier 3 programs and machine code | documented as thread-safe (`tier1.hpp:300-303`, S); spot-checked only: relaxed atomic counts, atomic dispatch records, lazy entries under `lazy_mutex`, rebuilds under `mutex_` (`tier3.hpp:468,496-499`; `tier3_build.cpp:2002,2166`, S) |

   No ThreadSanitizer run exists (gap 8). The parallel half of the argument therefore rests on the `TierCache` audit, which is still to be done. Sparse frames are off when `parallel_workers != 1` (`machine.cpp:490-491`, R).

The rejections of section 3.1 (E0601 and E0602 for handles and pointer kinds) keep a copied handle's updates from being lost. A copy is a separate object, so a missed rejection would lose updates, not memory safety.

### 3.3 Replay

A replay answers requests from the trace and calls no provider, the native ones included (`trace.cpp:100-163`, S). Injected lengths and IDs therefore never reach native code. They become values only through `host_to_value` (section 2.6). The schedule a trace fixes is one of the legal schedules of section 3.1.

## 4. Gaps

Each gap has a number, a kind (**bug**, **missing test**, **missing check**, **argued only**, **definition**, **doc**, or **owner exception**), an owner and a proposed fix. "This study" means a file the study may edit. A fix to a file that other work owns is a patch, to be routed to that work's maintainer. **No gap below is a reproduced out-of-bounds access.** None was found, by reading or by running.

1. **Tier 3's checkers are off in release builds.**
   - *Kind:* argued only; needs a decision.
   - *Location:* V1 to V11 and `mir::check` run only with `NEURA_TIER3_VERIFY=1` or without `NDEBUG` (`tier3_build.cpp:2075-2086`). Release safety of inline heap access rests on the builder and the passes.
   - *Owner:* this study (`tier3_*`); the decision is the maintainer's.
   - *Fix:*
     - make gaps 2 to 4 hold as checks, not only as verify rules;
     - in phase 2, fuzz native and interpreted Tier 3 both with and without `NEURA_TIER3_VERIFY=1`, since a verified run forces full frames (section 2.4);
     - decide whether a cheap subset (V6, V10 and the new rules) always runs. Its cost cannot be measured on this Mac, so the owner or CI must judge it;
     - add `program-fuzz` modes with no `--profile` and no verifier, compared with a tier 0 reference also run without `--profile`, so that the shipped `SparseFrames` variant is fuzzed. Done: the `shipped` modes. They reach native code only on Linux x86-64, in Tier 1's `program-fuzz` entry there; this Mac runs them with tier 3 interpreted.
2. **V10 does not tie a guard to its access.**
   - *Kind:* missing check.
   - *Location:* V10 accepts `BoundsProven` unconditionally (`tier3_verify.cpp:1373`), and it accepts any dominating `CheckIndex` or `Guard` without checking that it compares the same index against the same entry's length (`tier3_verify.cpp:1367-1385`, R).
   - *Owner:* this study.
   - *Fix:* record the removed check's operands with the flag, and make V10 compare them with the access. Test first: a hand-built Tier 3 function whose guard checks another index, which V10 must reject.
   - *Status:* **closed** in `b9ae3e76` (phase 2), by a different route than the fix proposed above. Recording the removed check would have meant keeping a dead instruction alive through compaction and inlining. Instead, `tier3_bounds.hpp` defines when a CheckIndex covers an access: the same index, or for an aggregate component the element index, against the length of the entry the access reads. V10 checks that, and the range pass removes or hoists a check only when it covers every access that names it. So `BoundsProven` always means "the check that covered this access was proved", in release builds too. Tests: `backend-tier3` `the_verifier_ties_each_heap_access_to_its_own_checks` and `the_range_pass_keeps_a_bounds_check_that_another_index_names`. A preheader Guard is checked to compare against the accessed entry's length; that its left side bounds the index stays the range analysis' proof.
3. **`Widen` has no run-time or verifier bound.**
   - *Kind:* missing check.
   - *Location:* `tier3_set_element` (`tier3_steps.inc:434-445`, R) calls `heap_.set_element(heap_.find(handle), …)` with no null or index check; `set_element` stores at `data + index*width` (`heap.hpp:252-261`, R).
   - *Owner:* this study.
   - *Fix:* check `find` and `index < length` in the helper, which is the rare path of a widening store, and give `Widen` a guard operand checked by V10. Test: a verifier negative case, and a backend case that calls the helper out of range.
   - *Status:* **closed**. The helper checks the handle, the kind and the index (`bdba5a4e`); the builder makes Widen name its bounds check and V10 checks it (`b9ae3e76`). Test: `backend-tier3` `a_value_wider_than_a_narrow_collection_widens_it_and_the_widened_storage_is_read_inline` now also mutates the Widen. The helper's own check is **untested**: no well-formed IR reaches it, and the helper is a private static member of the executor in `machine.cpp`. A test translation unit cannot call it without a hook in product code, which is ruled out, so V10's coverage of the widening store stands in for it.
4. **No rule ties field, length or data loads to a lookup.**
   - *Kind:* missing check.
   - *Location:* `LoadField`, `LoadLength`, `LoadData`, `LoadStorage`, `LoadTag` and `CheckInit` rest on builder order (`tier3_build.cpp:963-972`, S).
   - *Owner:* this study.
   - *Fix:* add a verifier rule (V12) requiring a dominating `Lookup` and `CheckKind` on the same handle, with a negative test.
   - *Status:* **closed** in `b9ae3e76`. V12 requires a nil-deoptimizing Lookup and a dominating CheckKind whose type test admits only entries that have the accessed words: objects whose every admitted layout has the field and the assumed initialized-word count, a collection for the length, data and storage, a list for the version. Test: `backend-tier3` `the_verifier_ties_each_heap_access_to_its_own_checks` (four mutations). Append's inline path is not covered by V12: it names its list entry and checks capacity itself.
5. **The sanitizers cannot see native code.**
   - *Kind:* argued only.
   - *Location:* Tier 2 and Tier 3 machine code is not instrumented, and under ASan the inline allocation and append paths never run (section 2.1).
   - *Owner:* the maintainer, and the Windows work for CI.
   - *Fix:* none can make ASan see emitted code. In phase 2:
     - fuzz under `NEURA_TIER3=interp` with ASan, since the interpreter shares the IR and passes;
     - fuzz `native` both with and without `NEURA_TIER3_VERIFY=1`;
     - run an unsanitized differential campaign as well, because under ASan inline allocation never runs.

     Optionally add a Linux x86-64 CI job that runs `program-fuzz` with more seeds in a Release build (a patch for the Windows work).
   - *Status:* open; the patch was sent.
     - `neura_image_fuzz run --native` (Linux x86-64) runs tier 3 as machine code with the region JIT on.
     - A patch adds `image-fuzz.yml`, a dispatch-only ASan and UBSan job that runs it for a set time (4 h by default) and uploads every finding.
     - The `program-fuzz` `shipped` modes run native code unverified in Tier 1's Release build on Linux x86-64.
     - Neither has run yet.
6. **ASan is blind to a list's spare capacity.**
   - *Kind:* missing check.
   - *Location:* accesses in `[count, capacity)` of a list buffer and in old inline elements after a widening are addressable (section 2.1).
   - *Owner:* the pointer work (`src/nvm/heap.hpp`).
   - *Fix:* a patch adding `__sanitizer_annotate_contiguous_container` at list create, grow, append, remove and release, under `NEURA_HEAP_ADDRESS_SANITIZER`, with a test that a sanitized backend case reads past the count and is reported.
   - *Status:* **built and run in a working tree, not committed; with the pointer work for `heap.hpp`**. It is opt-in (`NEURA_HEAP_ANNOTATE_LISTS`). Its first runs used `--jit=off` and `NEURA_TIER3=off`, because machine code and the Tier 3 interpreter's inline append write a list's count themselves and were thought to leave the annotation behind (the patch makes the interpreter's append return to the heap's). Applied to this tree and built with `-fsanitize=address` through `heavy`: `backend-heap` 43 of 43 pass, including its new test that an access in a list's spare capacity, after an append, a removal and a growth, is reported as a container overflow in a child process and one at the last element is not; five stdlib entries that use lists (`stdlib-lists`, `stdlib-array-list`, `stdlib-sorting`, `stdlib-string-builder`, `stdlib-collections-to-string`) pass under the option with those two settings, with no report. Later, `backend-tier3`, `backend-tier3-tasks`, `backend-jit`, `program-fuzz`, `backend-concurrent-heap` and `backend-concurrent-object-mark` passed under the option with machine code on and no report: in an AddressSanitizer build machine code appends through the heap. `neura_backend_tests` replaces the global `operator new` and `operator delete`, so in code that this program tests AddressSanitizer does not see a form of `delete` that does not match its `new`.
7. **The sanitizer shards are weak evidence as run.**
   - *Kind:* missing test (CI).
   - *Location:*
     - the job is manual and not required to merge (ContinuousIntegration.md, Tier 2);
     - it builds RelWithDebInfo, so the Tier 3 checkers are off except in the entries that set `NEURA_TIER3_VERIFY=1`;
     - a skipped test does not fail it;
     - `backend-reference` has not finished within its limit;
     - whether any green sanitizer run exists on `6168fec2` or after is **U** (no remote access).
   - *Owner:* the Windows work (`.github/`).
   - *Fix:* a patch that runs `check-test-report.py` with a list of skips the shards allow. The maintainer records the run ID of a green run on the release commit. Setting `NEURA_TIER3_VERIFY=1` for the whole shard is **not** proposed: it would force full frames and stop the shards from running the release frame layout (section 2.4). A seventh shard could rerun only the Tier 3 entries with it set.
   - *Status:* open. A required job was approved. A patch adds "Sanitizer core" to `tier1.yml`. It ran thirteen of the case's entries at first, which fit in 60 minutes by Tier 2 run 46216579390's times (`backend-heap` is four entries now, so sixteen):
     - `backend-host`, `backend-tier3-check`, `backend-vm`, `backend-heap` and `backend-format`;
     - `concurrency-schedules`, `concurrency-tiers-schedules`, `concurrency-monitors` and `concurrency-tiers-monitors`;
     - `pointer-qualification` and `pointer-unused-import`;
     - `service-isolation` and `backend-concurrency`.

     That is about 20 minutes of build and 895 s of tests one at a time, about 35 minutes. `backend-tier3` (5,373 s; its suite is `backend-tier3-1` to `backend-tier3-12` now, and `backend-tier3` in this document means all of them) and `program-fuzz` (3,878 s) stay in the six shards. The VMClock shim entries, which `8f65acea` drops from sanitized builds, are not in it. The maintainer makes the job required after its first green run.
8. **No ThreadSanitizer run, and no audit of shared C++ state across threads.**
   - *Kind:* argued only.
   - *Location:*
     - parallel workers share `TierCache` across OS threads (section 3.2), and its synchronization was spot-checked only;
     - the worker pool's queue is under a mutex and condition variable (`machine.cpp:1139-1147`, S);
     - provider host threads (section 3.1) share provider state with the run's thread.
   - *Owner:* this study for the `TierCache` and worker-pool audit and tests; the networking work for the provider threads (`tls_provider.cpp`, `http_fetch_provider.cpp`; `client_socket.cpp` is not on the stay-out list); the Windows work for the CI patch.
   - *Fix:* audit every `TierCache` member in phase 2, and add a patch for a TSan job over `concurrency-parallel*`, `backend-fleet`, the TLS and fetch loopback suites, and `program-fuzz` with `--parallel-workers` modes.
   - *Status:* **mostly closed.** The CI half is in PR 67. The `TierCache` audit and a local TSan run are done; the provider threads (`tls_provider.cpp`, `http_fetch_provider.cpp`) belong to the networking work, and the TLS and fetch loopback suites were not run here (the TSan tree has no TLS components).
   - *The `TierCache` audit* (`src/nvm/tier1.hpp`, `tier1.cpp`, `tier2.cpp`, `tier3_build.cpp`; by reading each member and each method, then the TSan run below). The cache is shared by every run of an image, including the parallel workers' threads.
     - **Atomics, lock-free:** `counts_`, `region_counts_`, `native_arrivals_` (`fetch_add` relaxed: counts that only choose when to try; no run reads another's data through them), `native_programs_` (compare-exchange to the `forming` sentinel with acq_rel, read with acquire, so a published `tier3::Program` is seen complete), `dispatch_records_` (release store, acquire load) and the `DispatchRecord` tags themselves (`std::atomic`; machine code writes them, which TSan cannot see).
     - **Under `mutex_`:** `entries_` (state, `lowered`, retry, attempts), `accepted_`, `searched_`, `graph_proofs_`, `proof_queue_`, `regions_`, `programs_`, `settled_proofs_`, `next_program_id_`, `retired_regions_`, `native_`, `native_owned_`, `native_waiting_`, `dispatch_owned_`, `statistics_`, `search_spent_`, `hint_spent_`, `native_lazy_entries_`, `last_idle_proof_` (written under the lock in `prove_one_idle`, read unlocked through `last_idle_proof()` by the embedder, which calls both on its own thread). Lifting, formation and compilation run **outside** the lock behind a `Lifting` or `Forming` state, so a second thread sees "not settled yet" and asks again; the result is published under the lock.
     - **Published objects are immutable and outlive the cache's users:** a `LoweredBlock`, a `tier2::Region` (a refresh moves the old one to `retired_regions_`, so a run holding its pointer stays valid), a `jit::Program`, a `tier3::Program`. Two exceptions, both under the lock: `Region::program_id` is assigned before publication, and `tier3::Program::rebuild_attempted` (`mutable bool`) is written in `compile_native` and read in `program()` and `compile_native`, always with `mutex_` held (checked at `tier3_build.cpp:2237-2241` and `tier2.cpp:2108-2109`).
     - **Set before use, read-only afterwards:** `image_`, `options_`, `hints_`, `first_entry_`, `native_capacity_`, `machine_code_*`, `compile_observer_` (`observe_compilation` documents "set before the cache is used"; nothing enforces it).
     - **Not proven:** the memory the native code itself reads and writes (it is not instrumented); `last_idle_proof()` has no lock and relies on the embedder's single thread; `observe_compilation` is not guarded.
     - **Calling rule, stated:** NVM.md ("Who may call what", in the paragraph on the `TierCache`) says `observe_compilation` is called once before the first run uses the cache, and `last_idle_proof` and `prove_one_idle` only from the one thread that runs idle proofs. Callers in the tree: `src/wasm/entry.cpp` (single-threaded) and tests. **No test or assertion notices a violation**, so this stays a residual assumption, not a closed item.
   - *TSan run (this machine, Linux x86-64, `build-tsan`, GCC 14, `-fsanitize=thread`, RelWithDebInfo, static launcher and dispatcher off):* the entries, counts and seeds are not recorded in this document.
     - **`program-fuzz` under TSan, to size a timeout.** Run directly, seeds 1, 2 and 5 with `--quick --jobs 3` and six modes (`jit-off`, `jit-on`, `programs-jit-on`, `eager-programs-jit-on`, `tier3-interp`, `tier3-native`) took 253.6 s of wall time in all (seed 1 253.6 s, seed 2 178.7 s, seed 5 204.0 s, run side by side). The CTest entry runs every mode of the script (28, counted in `scripts/program-fuzz.py`) and timed out at 600 s. Scaling the six-mode time by the number of modes gives about 1,200 s: that is the whole of PR 67's limit with no margin, and the modes I left out include the shadow-oracle ones (`check2`), which are slower, so 1,200 s is probably not enough; I would give it 2,400 s. That is an extrapolation, not a measurement: I did not run all modes.
9. **Forged handles.**
   - *Kind:* definition.
   - *Location:* a hand-built image can name any live, compatible entry of its own execution from lanes (`machine.cpp:3537-3540`; `loader.cpp:958-966`, R). It stays inside a live allocation, but "authorized" in the reachability sense holds only for compiler output.
   - *Owner:* the maintainer.
   - *Fix:* adopt the image-level definition of section 1.3 for 0.3.1, and state the compiler-level claim as argued. Or make the converter's reference routing checkable, which is not proposed for 0.3.1.
10. **Storage-handle retain at the NVR level.**
    - *Kind:* missing test.
    - *Location:* `RetainCellStorage` is restricted to the trusted pointer implementation only in NeuraIR (`verifier.cpp:1446-1448`, R). The loader accepts it in any function of a 1.11 image (`loader.cpp:1455-1460`, R). It is memory-safe through the alias groups (@2d54fe4b). There is no test for a `FreeObject` on a storage handle (`machine.cpp:4295-4298`) or for a retain of a scheduler object.
    - *Owner:* this study (`tests/backend/`).
    - *Fix:* two backend tests on assembled images.
    - *Status:* **closed.** The maintainer adopted the image-level definition. `docs/lang/Neura0.3.1.md` states it, and says the compiler-level claim is argued and not verified.
    - *Status:* **closed** (phase 2, item 3). `tests/backend/runtime-checks/free-a-retained-storage-handle.nvra` and `retain-a-channel.nvra`, run by `backend-vm` `hand_built_images_are_refused_where_the_loader_or_the_runtime_checks_them`.
11. **A `.nir` file can vouch for its own library identity.**
    - *Kind:* missing check.
    - *Location:* `neura build x.nir` trusts `library_path` from the file, which unlocks the trusted pointer, host binding and kernel binding gates (section 2.7). The effects are still bounded by the NVR loader and the run-time checks, so this is about "authorized" and "safe", not bounds. A `.nir` file can bind `neura.ffi.*` directly, but the native capability still gates it at run time.
    - *Owner:* this study (`src/cli/commands_compile.cpp`; `src/neura-ir/linker.cpp`).
    - *Fix:* apply `add_trusted`'s identity check in `load_program`, and add E0706 and E0707 tests.
    - *Status:* **closed** (`60826970`). `check_artifact_library` in `source_loader.cpp` is called from `load_program` with the bytes it read, so the file that is checked is the file that is built. `tests/tools/nir-library-identity.py` (CTest `nir-library-identity`, passed) forges libraries and expects E0706 or E0707; with the call disabled the forged files are accepted and the test fails. Still admitted (Tooling.md): a generated dependency on a listed module that the library file does not use, or one left out; it changes only the order in which files initialize, and with it the image's bytes (test `an_unused_generated_dependency_changes_only_the_startup_order`).
12. **"Safe" has no definition in the specification, and native access is granted by default.**
    - *Kind:* definition.
    - *Owner:* the maintainer (Neura0.3.1.md).
    - *Fix:* adopt section 1.2's definition (a) or (b) in Neura0.3.1.md, next to the property.
    - *Status:* **closed.** The maintainer chose both, and `docs/lang/Neura0.3.1.md` now defines "safe" next to the property. It states what denial does (the request is answered as denied) instead of "refuses before it runs", which the code does not do.
13. **The size and limit checks have no tests.**
    - *Kind:* missing test.
    - *Location:*
      - the `addressable.hpp` overflow helpers;
      - the `max_elements` traps (`machine.cpp:4269,4331,4343`);
      - the `int32` text length;
      - the bulk append clamps;
      - a one-word `RemoveElement` out of bounds.

      An allocation failure stops the process instead of trapping (section 2.2).
    - *Owner:* this study.
    - *Fix:* backend tests with small `RunLimits`, and the existing `AllocationFault` hook (`tests/backend/allocation_fault.cpp`) on heap growth. Whether `bad_alloc` should become a trap is the maintainer's call, since it touches the trap contract.
    - *Status:* **closed** (item 5 closed allocation failure and the bulk-append clamps).
      - **Allocation failure** is one fatal outcome, status 71 and one line (section 2.2).
        - `backend-vm` `a_failed_host_allocation_ends_the_process_with_one_diagnostic`: in a child process with the handler installed, the Nth allocation of a run fails through the `AllocationFault` hook, for every N up to 40 and 40 more spread to the end, at tier 0 and at the default tiers. The hook now calls the new handler as a conforming `operator new` does. Each child exits 71 with exactly the line.
        - `a_request_past_host_memory_ends_the_process`: a real failure, a list of 2^46 eight-byte elements (`tests/backend/host-memory.nvra`) under a heap limit that admits it; skipped under AddressSanitizer.
        - `backend-cli` runs the same image through `neura run`. A sanitized build's own report is accepted there.
        - The POSIX cases are unverified on Windows, where they are compiled out.
      - **The bulk-append clamps** are pinned by `append_runs_stop_where_the_element_wise_loop_stops` and `image-fuzz-append-runs` (section 2.2 table). The storage clamp is untested: `Heap::max_elements` cannot bind before the heap limit on a 64-bit host.
      - `backend-heap` `size_arithmetic_refuses_what_would_wrap` pins `allocation_bytes`, `add_elements` and `grow_capacity`. The element limit is the C++ library's vector limit, which can exceed what eight-byte elements address; such a size is refused by `allocation_bytes`, a fail-stop.
      - The runtime-check corpus pins the `max_elements` traps (`repeat-past-the-element-limit`, `repeat-the-largest-count`, `repeat-aggregates-past-the-word-limit`), the `int32` text limit (`concat-past-the-text-limit`) and a one-word removal past the end (`remove-past-the-end`).
      - The bulk append clamps have no test of their own. The `append-run` campaign of section 5.3 ran 35,081 mutated images under ASan and UBSan, swapping their bounds, lists, sources and kinds, with no finding.
14. **About 30 loader rejection paths have no test.**
    - *Kind:* missing test.
    - *Location:* `loader.cpp:195-197`, `279-303`, `570-591` (the 1.11 pairs), `771`, `782`, `814`, `898`, `997`, `1027`, `1097`, `1145`, `1194-1207`, `1259`, `1353-1358`, `1458`, `1592-1615`, `1669-1675`, `1695-1697`, `1720-1722`, `2235` and `2307` (S).
    - *Owner:* this study (`tests/backend/format_tests.cpp`).
    - *Fix:* one assembled image per path, and the corpus of the phase 2 fuzzer.
    - *Status:* **mostly closed.** Added since: `backend-format` `function_result_types_are_checked_when_the_image_is_read` pins the FUNC result type range and aggregate checks and the result word range, void and aggregate checks (byte-patched images, since the writer refuses them), and `hook-operations` now rejects a policy word that is not a uint32, a receiver that is not a class and a policy name that is not text. The KERN binding checks (duplicate, unknown, signature mismatch) were already pinned by `backend-format` `kernel_exits_and_table`; only `cannot bind kernel` and the 2^32-wire check stay untested, and the first is unreachable. 16 `expect-load` files in `tests/backend/runtime-checks/` pin these rejections: call result words past the frame; `take`, `guard-enter` and `join` result slots; select arm kind and flags; a scheduler target; the retain slot type; the UTF-8 result layout's index and shape; the class layout; two TRNS retained-Cell checks; and three constant payload checks. `backend-format` `a_value_descriptor_of_an_unknown_kind_is_rejected` pins the decoder's value-kind check.
      - Still untested (before those tests): the FUNC result type and result word type checks; the too-many-wires check (2^32 wires); the KERN binding problem; and the hook-enter shapes. The first and last are now pinned (see above). The fuzzer of section 5.3 now reaches the FUNC result-type checks (thousands of times, among them `function result type # is out of range`, `result word type # is out of range` and `an aggregate is not a result type`), the KERN binding checks (`the signature does not match kernel …`, `this runtime has no kernel …`, `duplicate kernel …`) and all three hook-enter shape checks, under ASan and UBSan, with no finding. `cannot bind kernel` was never reached: the runtime's own table binds every kernel it lists. The too-many-wires check is out of reach.
15. **The completion-conversion rejections have no tests.**
    - *Kind:* missing test.
    - *Location:* a bool above 1, invalid UTF-8, a mismatch between the bytes and elements representations, and nesting beyond 128 (`machine.cpp:3918-3977`, S). A forged trace can reach each of them.
    - *Owner:* this study.
    - *Fix:* `backend-vm` cases, plus forged-trace cases in `backend-host`.
    - *Status:* **closed.** `backend-vm` `host_completions_are_checked_before_they_become_values` covers a Boolean above 1, invalid UTF-8 (a bad byte and a truncated sequence), each representation mismatch, and nesting at 128 (accepted) and at 129 (rejected), each beside a valid completion of the same shape. The forged-trace route is gap 16. Since then a value must also use exactly its type's representation (no text or list for a number, no number for text or a collection, nothing for void): `backend-vm` `a_host_answer_must_use_exactly_its_types_representation` checks every kind live through a stub and from an edited trace, for an answer and a callback argument, at tiers 0, 1, 2 and Tier 3 machine code, and `backend-concurrency` `a_delivered_answer_must_use_its_types_representation` an answer delivered to a started request.
16. **A replay completion is not checked against its request.**
    - *Kind:* argued only.
    - *Location:* `trace.cpp:101-131` (S). It is memory-safe by section 2.6.
    - *Owner:* this study (`src/nvm/trace*.cpp`, not on the stay-out list).
    - *Fix:* state it in NVM.md's replay section, and add a test where a forged completion of 5 MB answers `fs.read` with `max = 10`. The run must be deterministic and must not trap in the VM.
    - *Status:* **closed.** NVM.md's replay paragraph states the rule. `backend-host` `a_forged_replay_completion_larger_than_the_request_allowed_is_an_ordinary_value` replays a trace whose `fs.read` (max 10) answer is 5,000,000 bytes: the program sees them (status 7), at tiers 0 and 2 and on repeat with identical steps, and under a 1,000,000-cell heap limit every run ends on the heap limit. A forged empty answer that the program then indexes ends on the index check (`a_forged_replay_completion_shorter_than_the_library_assumes_ends_on_the_index_check`).
    - *Audit of library code that trusts an answer's size.* Read by sink, not call site: 29 library files declare 183 `host(...)` operations, and no file that declares one also uses `ListPointer`, `SharedPointer`, `UniquePointer`, `MemorySegment` or the kernel bindings. A completion becomes a heap value whose length is its own element count (`host_to_value`), so "a count that disagrees with its list" has no VM-level form: a library that reads a count field and a list from one answer indexes the list, and the index is checked. Each sink class and what bounds it:
      - *Indexing, slicing, `copy_range`, list growth* (all library code): the NVM bounds checks (`IndexOutOfBounds`, tested by the runtime-check corpus and the forged short answer above), and the heap-limit and size checks for an allocation sized from an answer (gap 13; the forged 5 MB answer under a 1,000,000-cell limit above).
      - *`ListPointer` and the other managed pointers* (`std/core/pointer.nra`): the library checks the range and the list version, and every access still goes through an ordinary checked index; none consumes a host answer.
      - *Kernels* (`Std.Internal.Kernels.*` users: numerics, digests, encodings, text, sorting): a view's length is the heap entry's, never an answer's. A scalar argument (`from`, `limit`, `radix`) is a program value like any other, and the kernel validates it (read for `neura_k_text_index_of`: `from` against the length, then a boundary check). A full per-kernel read of every scalar is the kernel fuzz driver (gap 20), not done here.
      - *`MemorySegment` and the dynamic-foreign library:* inside the section 1.2 exclusion (native memory). A forged answer there can name any address the foreign code does; `--deny-native` and the capability gate it, and the denied request traps (`stdlib-dynamic-foreign` `traps/denied.nra`).
      - *Native code (Tier 3):* takes lengths from heap entries and checks them itself (V6, V10, V12); never from an answer.
      - *Kernel scalars, every kernel.* The table has 67 kernels; 37 take a scalar. A scalar that comes from a host answer is a program value like any other, so this is the list for the program as well. A view, text, bytes, output or state length is never a scalar: it is the heap entry's length or the table's buffer formula (`run_kernel`, `machine.cpp:4640-4770`). Per kernel family:
        - *Used only as a value, never as a length, offset or index:* `neura.digest.crc32_update` `register_value` (`neura_digest.c:325-328`: the table index is `(c ^ byte) & 0xFF`); `neura.hash.combine` `seed` and `value`, `neura.hash.spread` `hash`, `neura.hash.i64`, `u64`, `f64` `value` (`neura_hash.c:28-36`, integer arithmetic and bit folding); all 22 `neura.math.*` kernels with a `float64` argument (`sqrt`, `cbrt`, `hypot`, `exp`, `expm1`, `log`, `log1p`, `log10`, `log2`, `pow`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`, `to_radians` and `to_degrees` in `neura_math.c`: arithmetic on doubles with the canonical NaN. The one place a double reaches an array index is the port of fdlibm's argument reduction for sin, cos and tan (`neura_math.c:700-790`, `__kernel_rem_pio2`), whose indices come from the exponent of the argument into fixed arrays. That domain is finite, and it is driven whole: `neura_kernel_fuzz exponents` (CTest `kernel-fuzz-exponents`) calls every float64 kernel with every biased exponent from 0 to 2047, eleven mantissas for each (zero, one, two, the half, the largest, the largest less one, `0x5555...`, `0xAAAA...`, the mantissa of pi, and one with a bit in the middle), both signs, and for the two-argument kernels each position, 2,748,416 calls: under ASan and UBSan (`-fsanitize=bounds` among them) with 0 reports, and each call twice with the same result. That is a test over the whole exponent domain, with sampled mantissas, not a proof from the code; the mantissas matter little to the index, which `__kernel_rem_pio2` takes from the exponent (`e0`, `jk`, `jx` in the source), but I did not write that out line by line), base64_encode` and `base64_decode` `url` and `padded` (`neura_encoding.c:146` selects one of two 64-byte tables by `url ? :`; `:189` `url != 0`; the runtime stores a bool as 0 or 1, `machine.cpp` `store_scalar`).
        - *Radix:* `neura.integer.format_i64`, `format_u64`, `parse_i64`, `parse_u64` `radix`: `radix_valid` (`neura_integer_text.c:39`, 2 to 36) is the first statement of each (`:45`, `:60`, `:97`, `:128`) and a failing radix returns `NEURA_TRAP_RADIX_OUT_OF_RANGE`; the digit buffer is `uint8_t digits[64]`, enough for base 2 of 64 bits.
        - *Offsets and limits into a text:* `neura.text.index_of` `from` (`neura_text.c:261-266`: below 0 or above the length is `NEURA_TRAP_OFFSET_OUT_OF_RANGE`, a continuation byte is a boundary trap) and `limit` (`:282-283`: below 1 is 1, the sum with `from` stays below 2^64 as both are below 2^63, and the scan stops at `final_end`); `neura.text.replace` `limit` and `neura.text.split` `limit` (`occurrences`, `:339-352`: below 1 finds none, and the count cannot pass the real number of matches; `replace` sizes its output from the count with an overflow check at `:432-441`, and `split` stores an offset only while `count < capacity` at `:348`, the capacity being the scratch view the table sizes).
        - *No scalar:* the sort, digest (other than crc32_update), encoding (other than base64), text (other than the three above) and `integer` count kernels take only views, texts and outputs.
        **No kernel was found without a check.** Each of these rows is also exercised by the kernel fuzz driver of gap 20 (402 million calls, no report), but the table is from reading the code.
      No finding: no library-only operation was found that uses a host answer's size without a runtime check. The limit of the claim: this is an audit by sink class of the code that was read (the pointer, collection, kernel and foreign paths), not a line-by-line read of the 183 operations' consumers.
17. **Two parallel-item refusals have no test.**
    - *Kind:* missing test.
    - *Location:* "a value that enters or leaves a parallel item is not transferable" (`machine.cpp:2620-2622,2640`) and "a parallel item issued a host request" (`2733`). Both can be reached only by a hand-built image.
    - *Owner:* this study.
    - *Fix:* assembled-image backend tests.
    - *Status:* **closed.** `parallel-item-issues-a-host-request`, `parallel-item-returns-an-unmarked-layout` and `parallel-results-into-another-element-type` in the runtime-check corpus, with one and two workers.
18. **No test collects while a host request is pending.**
    - *Kind:* missing test.
    - *Location:* the argument is in section 2.5.
    - *Owner:* this study.
    - *Fix:* a `backend-concurrency` case that forces a collection at every allocation while an overlapping request is pending.
    - *Status:* **closed, with a limit on the claim.** `backend-concurrency` `a_collection_under_heap_pressure_leaves_pending_requests_and_their_tasks_intact` runs three scenarios of overlapping requests at every heap limit from 1 to the peak; each run equals the unconstrained run or traps on the heap limit. A run that completes below the peak must have collected. The test is not proven to collect while a request is pending in every scenario (no collection count is visible through `nvm::run`). The mutation that stops the collector marking parked tasks' frames makes it fail with each scenario alone: "starve" fails inside the sweep (at 1437 heap cells), and "mixed" already fails its unconstrained run, so the sweep adds nothing for "mixed" under this mutation.
19. **NVM.md contradicts itself about the collector.**
    - *Kind:* doc.
    - *Location:* NVM.md:486 says "the collector moves and copies storage"; NVM.md:279 and the code say it is non-moving. It is widening and growth that move element storage. This does not affect memory safety. (Concurrency.md:627's "It starts no thread" is about the driver and is accurate; section 3.1 records the providers' own threads.)
    - *Owner:* this study (NVM.md).
    - *Fix:* reword line 486.
    - *Status:* **closed.** The "Secret memory" paragraph (now line 500) says a list that grows or widens moves its element storage, and that the collector never moves an entry. It agrees with line 279 and `heap.hpp:96`.
20. **The C kernels are trusted to respect `.len` and `.cap`.**
    - *Kind:* argued only.
    - *Location:* section 2.6; `evaluate`'s `stack[16]` is bounded only by the generated table (S).
    - *Owner:* this study (`src/kernels/`).
    - *Fix:* in phase 2, a kernel-level fuzz driver under ASan (the kernels are plain C over spans), after the image fuzzer.
    - *Status:* **closed.** `tests/fuzz/kernel_fuzz.cpp` (CTest `kernel-fuzz`, 200 iterations per kernel; built as `neura_kernel_fuzz`) calls every kernel of the table with random and boundary arguments laid out as `run_kernel` lays them out, each argument in its own allocation of exactly its length (zero length: a zero-byte allocation), outputs at the table's capacity (and, one time in five, smaller, to take the NEED_CAPACITY retry), states from the family's init kernel or from random bytes, and each call twice with different fill in the outputs and scratch: status, result, output bytes, writable views and state must agree. Campaign under ASan and UBSan (`-fno-sanitize-recover=undefined`), in the fuzz slot: seeds 1 to 300, 20,000 iterations per kernel per seed, 67 kernels, 402,000,000 calls (each twice), 1,388 s, **0 reports, 0 differences**. Mutation: with `split`'s `count < capacity` guard removed, and with `replace`'s capacity check removed, the driver is reported by ASan. A second mode, `neura_kernel_fuzz exponents` (CTest `kernel-fuzz-exponents`), sweeps every biased exponent of a double through the 22 float64 kernels (below, gap 16). Limits: inputs are at most about 300 elements (larger sizes appear only through the formulas), texts are valid UTF-8 by contract, and a state is random or valid, not every reachable state.
21. **The Tier 3 interpreter's slot and global indices rest on the loader and the builder.**
    - *Kind:* argued only.
    - *Location:* `tier3_interp.cpp:257,439` (S).
    - *Owner:* this study.
    - *Fix:* covered by V3 when the verifier runs. Gap 1 decides whether that is enough.
22. **The GPU graph device was not surveyed.**
    - *Kind:* argued only (U).
    - *Location:* `src/nvm/graph_device.*`, `src/gpu/`.
    - *Owner:* this study.
    - *Fix:* survey in phase 2. Lane values are checked again on use (section 2.3).
    - *Status:* **surveyed by reading; not run on a GPU.** The device is `src/gpu/` (Vulkan context, device, calibration, `graph_eval.comp`), behind `src/nvm/graph_device.{hpp,cpp}` (interface, `validate_graph_jobs`, `VerifyingDevice`) and `src/nvm/layered.{hpp,cpp}` (`pack_layered`, and `ModelDevice`, a CPU model of the shader over the same tables). What bounds an access:
      - *The image.* The loader guarantees what the tables assume: fewer than 2^32 - 1 wires, every edge from an earlier wire, every output a wire, activation 0 or 1 (`loader.cpp:810-838`; test `backend-format`, corpus). Nothing the device reads is outside that.
      - *The jobs.* `validate_graph_jobs` (`graph_device.cpp:9-26`) refuses an unknown graph, a lane count that differs from the graph and an input bit above 1, with `std::invalid_argument`; `VerifyingDevice` calls it, then compares each evaluated output with the reference evaluation and throws on a difference.
      - *The tables.* `pack_layered` refuses a graph whose weights could overflow a wire's 32-bit sum, whose table would pass 2^31 bytes, or whose request would pass the device's request size (`layered.cpp:29-37`, `:128-150`: `weight_budget` and `table_limit`), so every offset fits a word and the sums stay inside `int`. The shader's only indices are these table words plus a per-request base the host chooses: `wire_base + tables[edge]` and `io[output_base + k]`. The host packs requests only while the io and wire words stay under the buffer limits (`device.cpp:175-176`).
      - *The shader.* `graph_eval.comp` has no bounds checks of its own. Vulkan's `robustBufferAccess` is requested when the device offers it (`context.cpp:150`), which makes an out-of-range storage-buffer access return zero or be discarded; it is not required, and a device without it relies on the table argument above. The shader reports an escape (a sum beyond the 15-bit wire bound) through a status bit, and the host then declines the job and runs it by reference.
      - *What runs here.* `ModelDevice` runs the same tables on the CPU, so `pack_layered` and the shader's index arithmetic are exercised without a GPU by `backend-placement` (and `backend-fleet`), including under ASan and UBSan. This tree builds with `NEURA_GPU=OFF`.
      - *What no machine here can check.* The compiled SPIR-V; the driver's behaviour on an out-of-range access with and without `robustBufferAccess`; the Vulkan host code of `device.cpp` and `context.cpp` (buffer sizes, descriptor updates, synchronization, memory mapping) under a validation layer or ASan; the calibration code (`calibrate.cpp`); `NEURA_GPU=ON` at all. A GPU build would need: a Vulkan SDK with glslang, a device, the Vulkan validation layers with GPU-assisted validation on `tests/backend/gpu_tests.cpp` and `backend-fleet` with the device on, and an ASan build of the host half. The CI of the Windows work has no GPU runner, so nothing exercises the device there either.
23. **`MemorySegment.reinterpret` and `of_address` are unchecked by design.**
    - *Kind:* none for the property: they are inside the section 1.2 exclusion. Listed so the definition names them.
    - *Owner:* —.
24. **No fuzzing of untrusted files.**
    - *Kind:* missing test.
    - *Location:* `program-fuzz` generates valid source only (section 5.1). Images, `.nir` files and traces are not mutated.
    - *Owner:* this study.
    - *Fix:* the phase 2 fuzzer.
    - *Status:* **closed for NVR images** (phase 2, item 4; section 5.3). `.nir` files and traces are still not mutated.
25. **The documentation of the sanitizer skips is incomplete.**
    - *Kind:* doc.
    - *Location:* `tests/lifecycle/scenarios.py:1194,1479` skips case 61 under `NEURA_TEST_SANITIZERS=1` ("an LD_PRELOAD shim, which interferes with ASan startup", R). ContinuousIntegration.md lists three skips and not this one.
    - *Owner:* the Windows work (the CI doc, with `.github/`) or this study.
    - *Fix:* add the line.
    - *Status:* **patch written** (the skip is in `lifecycle-update` and `lifecycle-doctor`). Not applied: the file belongs to the Windows work.
26. **`NAME` decoding can ask for very large allocations.**
    - *Kind:* bug, by reading only, not reproduced (U); denial of service, not out of bounds.
    - *Location:* `decode_names` accepts any index up to 2^20 per record and resizes for it (`names.cpp:55-84`, R). A section of n records can ask for about n × 2^20 strings. It is decoded for images with tasks at start-up (`machine.cpp:1879`, S) and for diagnostics.
    - *Owner:* this study (`src/nvr/names.cpp`).
    - *Fix:* bound each index by the image's own counts (functions, layouts, globals, fields per layout and slots per function) and drop the section otherwise. Test first, with a bounded probe that counts the requested size rather than allocating it. No allocation-bomb run on this Mac.
    - *Status:* **closed** in `b762ce09`. It was reproduced first: one 22-byte record decoded into 1,048,577 lists of 1,048,577 names. Every index is now bounded by the image's own counts. Test: `backend-format` `names_outside_the_image_make_the_section_unreadable`.

27. **Region tokens are tracked at load time only through slots.**
    - *Kind:* argued only.
    - *Location:* `loader.cpp:1886-1915` (R in part, S): a token routed through lanes or a field escapes the load-time check (section 2.8). The run-time `region_index` and the frame-ownership check bound the effect (R, S).
    - *Owner:* this study (`src/nvr/loader.cpp`).
    - *Fix:* none needed for bounds. In phase 2, add assembled-image tests that launder a token through a lane and a field and expect `InvalidRegion`, and say in NVR.md that the run-time check is the rule.
    - *Status:* **closed for the field route; the lane route is argued only.** `tests/backend/runtime-checks/region-token-through-a-field.nvra` (status 132, `is not a live region of this task`, in `backend-vm`, passed) stores a token in an object field and uses it from a spawned task. NVR.md now says the run-time lookup is the rule. A variant that carries the token through graph lane arithmetic was not written.
28. **Provider code whose bounds rest on an invariant (networking files).** The host survey listed these, and this study read each line:
    - **`same_datagram_address`** passes 16-byte buffers to `BIO_ADDR_rawaddress` after checking only that the families are equal (`tls_provider.cpp:392-398`, R). OpenSSL documents that the function does not bound its output by the length argument (U: not checked against the pinned OpenSSL source). An `AF_UNIX` address is longer than 16 bytes, so this is in bounds only because DTLS peers are UDP addresses. *Kind:* argued only. *Owner:* the networking work. *Fix:* a patch that compares only `AF_INET` and `AF_INET6`; it applies to `6168fec2`.
    - **`tls.local_address`** reads `sin6_port` for any family other than `AF_INET` (`tls_provider.cpp:1144-1146`, R). The read stays inside `sockaddr_storage`, so it is in bounds; the port may be meaningless. *Owner:* the networking work. No change proposed.
    - **The io_uring wait** points a timeout SQE at the stack `span` (`pending_requests.cpp:454-466`, R). The kernel reads it when the entry is submitted (I). If a later `enter` fails, the function returns with requests in flight, and a later call may reap their completions. Each completion's index is checked against `entries.size()` (`pending_requests.cpp:479`, R), so there is no out-of-bounds access. A stale completion could mark the wrong entry ready (I). *Kind:* argued only, Linux only. *Owner:* the networking work.
    - **`console.read`'s pending operation** captures `this` and the raw descriptor (`providers.cpp:1236-1270`, R). Safety needs the services to outlive every pending operation; this study did not check that order (U). *Owner:* the networking work.
    - **Untriaged (S only):** `ServerExchange*` is not owned by the services (`app_provider.cpp:82`); `FileTransfer` holds the table's raw descriptor and validates it on each attempt (`socket_provider.cpp:1568-1572`); `unix.receive_from` parses addresses of either family into `sockaddr_storage` (`socket_provider.cpp:763-775,909`).

29. **The run-time typing of scheduler operations has no tests.**
    - *Kind:* missing test.
    - *Location:* section 2.8. The test grep found no case for Take's stash check, the channel lookup and element type, the select send arm, GuardEnter's slot type or the parallel-finish type. Join is pinned. A hand-built image can reach each of them.
    - *Owner:* this study.
    - *Fix:* assembled-image cases in `backend-concurrency`.
    - *Status:* **closed.** `take-without-receive`, `send-to-an-object-that-is-no-channel`, `send-of-another-element-type`, `select-sends-another-element-type`, `guard-entered-into-another-type` and `parallel-results-into-another-element-type` in the runtime-check corpus.

30. **A borrow escapes through an enum payload in a class field.**
    - *Kind:* missing compile-time rejection; memory-safe at run time.
    - *Location:* a finding of the language work (probe p14). The program builds and traps `released storage accessed` at run time (section 1.3).
    - *Owner:* the language work (the storage and borrow rules).
    - *Fix:* reject at compile time; this study adds the probe to the regression corpus once the rejection lands.
    - *Status:* **open, routed to the language work** (after a change that is editing `storage.cpp`); memory-safe by the released-storage check. The hole is wider than the title: `TypeFacts::tracked` stops at a type that is itself `&T`, while `holds_array` descends through tuple and enum payloads, so an enum holding a borrow is neither stored nor returned checked, and the direct return of `Slot.Borrow(local)` from a function escapes too. Probes: `f3.nra` (the class field), `f3-return.nra` (the direct return), `f3-direct-return.nra` (control, rejected with E0452). Each builds and runs the same in every tier except the control, which does not build.

31. **Can an entry's length or data move between a bounds check and the access it covers?**
    - *Kind:* argued, and now checked by V10. Closed in this phase.
    - *The ops that can.*
      - A list's length changes at an inline `Append`, and at any `Helper`, `Call` or `StateCall` that is not a reference check: the removal, the reference append, `append-run`, and anything a call does. A `clear` is library code built on removal.
      - `Append` and `Widen` reallocate a list's element data. `Widen` leaves the length as it is.
      - `AllocObject` can collect but moves nothing (the collector is non-moving); it counts as a kill anyway.
      - `StoreElement` changes neither the length nor the data. An array's length never changes.
    - *Where value numbering and the range pass respect them.*
      - In value numbering, `LoadLength` depends on the `entries` class, which every one of the ops above kills (`Memory::writes`: `kill(all)` for a helper, a call and a state call, `kill(heap)` for an inline `AllocObject`, `Append` and `FastOp`). `Lookup` depends on the `identity` class, which only `kill(all)` ends: across an inline allocation, append or fast op two lookups of one handle may be one value, while the lengths read through it before and after are two. `LoadData` and `LoadStorage` depend on the `storage` class, which `Widen` also kills (`tier3_passes.cpp:723-805`, R).
      - A `CheckIndex` depends on its operands only. So a later check merges with an earlier one only where its `LoadLength` already merged, that is, where nothing between them changed the length.
      - The range pass's `index_below` compares only the same count value ("an append between them, inline or not, keeps them apart", `tier3_range.cpp:594-597`).
      - `guard_heap_bounds` requires a loop with no effect but `StoreElement` (`stable_length`).
      - LICM can also hoist a list's length across appends to a single invariant destination in a loop without a `Widen`. It guards the source and destination handles for inequality before the read. The fast append and its helper must use the same destination. A failed guard resumes at the loop head with the original checks.
      - LICM's preflight requires the same, plus no safepoint and no `Widen` (`tier3_licm.cpp:297-371`).
    - *Hardening (`tier3_bounds.hpp`, `tier3_verify.cpp`).*
      - `same_entry` no longer treats two lookups of one handle as one entry. They must be one value. One lookup value says which entry is accessed, not what its length is: it may span an inline allocation, append or fast op, so the length a check compared is the `LoadLength` value it read, which value numbering keeps apart from a read after such an op, and the path rule of V10 below is what ties a check to its access.
      - V10 rejects an element access that some path reaches from its check or guard through such an op. A `Widen` between `LoadData` and the access is V6's case (no pointer lives across a `Widen`).
      - `BoundsProven` accesses carry no check to measure from. Their proof is about the length value the access's own check read (gap 2). The range pass leaves that `LoadLength` as the access's `guard`, and V10 checks its entry and the path from it. `forget_lengths` drops the name before dead code removal, so that it keeps no length alive; after that the flag stands alone, as before. That rests on the later passes carrying no read across an op that may change a list.
      - V10 measured from the check, not from the reads. Rule V16 covers the reads: the data pointer and the storage width of an element access, and the length that its `CheckIndex` or guard compares, are reads of one entry, with no op between read and use that may change them (for the pointer and the width, a `Widen` too). Before it, value numbering that reused a storage width across a `Widen`, or a length across an `Append`, passed the verifier.
      - A length from before an append is a correct value (`let before = items.length`), so V16 looks at it only as a bound. That a program sees the right value is for the comparison with tier 0.
      - For a list length, V10 and V16 recognize the preheader guard independently of LICM. A list kind check must dominate the read. The guard must compare the exact handles of the two lookups for inequality at full width. It and the length read must dominate the append. Value numbering can reuse an earlier read from before the guard. The append's fallback must name the same destination. Only objects can have storage aliases. The same proof lets a data pointer and a storage width live across the append. For a data pointer, V6 also requires that the append's frame state hold the source's handle, as for an entry pointer: a run constant or nil needs no frame, and for an inlined append whose handle was read from a field, the frame may hold the field's owner instead.
      - LICM and the guarded storage widths count a `TextRun` among the ops that change a list, as `changes_lengths` does.
    - *Tests.*
      - `backend-tier3` `a_loop_that_removes_from_the_list_it_indexes_keeps_its_checks` (`tests/backend/tier3/remove-while-indexing.nra`), in the interpreter and native modes. A live-length sieve runs to the end. Three loops index against a length read before they remove, directly, through a call, and with a write after the removal; each traps index out of bounds at the same point as tier 0. Every element access of the loop that traps names its own `CheckIndex`, and the IR verifies.
      - `an_op_that_may_change_a_length_separates_a_bounds_check_from_its_access`: V10 reports a helper between a check and its access, in the access's block and in a block between.
      - `an_element_access_uses_one_state_of_its_entry`: V16 reports a data pointer, a width and a bound from before an append, a width of another entry or through a phi, and a constant width without its guard. V10 reports a proof about a length from before the append.
      - `a_list_read_before_and_after_a_change_matches_tier_0` (`tests/backend/tier3/list-state.nra`): lengths before and after an append as values, the old length as the index of the appended element, and an index past the end after a removal.
      - `a_read_before_a_widening_store_leaves_the_reads_after_it_their_own_storage_width`: a width read before a `Widen` is not reused after it.
      - `loop_inversion_keeps_a_storage_width_of_the_head_one_read`: a width read in a loop's head stays one read when inversion copies the head, also for an access without a check.
32. **The compile-time transfer rule misses a type cycle.**
    - *Kind:* missing compile-time rejection; memory-safe at run time (section 3.1, point 4).
    - *Location:* `TaskAnalysis::transferable_in` and `class_transferable` (`task_analysis.cpp:279-363` at the cited base, a file of the pointer work). The probe is `c01-class-cycle.nra`.
    - *Owner:* the pointer work, applying a patch from the language work. This study cites the commit when it lands.

33. **A batched list run trusts its loop.**
    - *Kind:* determinism, not memory safety.
    - *Location:* `append_run` (`machine.cpp`, S); NVR.md, state operation 36.
    - *What happened.* The loader checked an `append-run` exit's types, not that its index and end were its loop's own. An image whose exit named another end batched appends the loop never makes (`neura_image_fuzz clamps --seed 1` found such mutants among 300). The run then differed between the batched path and the element-wise path. The element-wise path is taken under a block observer (`neura test --coverage`, `commands_test.cpp`), a scheduler, a fleet, or for a list in a region.
    - *Why it was safe.* Every batched element goes through the heap's checked appends, and the source range is clamped to its length. Under ASan and UBSan (macOS arm64) the 300 mutants of `clamps --seed 1` ran with no report; Tier 3 native code was not reached.
    - *Owner:* this study.
    - *Status:* **closed**. `Validator::append_run_loop` (`src/nvr/loader.cpp`, R) rejects an exit whose index is not the slot that receives its result. It also rejects one whose end is not the other input of its loop's head ("append-run end is not its loop's bound"), as when the latch writes the end, or a body block on the way writes either slot. A run whose kind does not match its body is rejected too ("append-run kind does not match its loop"). The kind fixes the steps charged per iteration, which are the loop's blocks. An exit that only changed its kind still differed until that rule was added.
      - **Tests.** `backend-format` `append_run_needs_version_1_10_and_keeps_loop_accounting` loads all five compiled forms. For each form it rejects:
        - a constant end;
        - the index as end;
        - a constant index;
        - the end as result slot;
        - a latch that writes the end;
        - another text kind.
      - **Corpus image.** `tests/backend/runtime-checks/append-run-end-is-not-the-loops.nvra` is `Lists.filled`'s loop with a constant end. With `slot:2:3` as the end it loads and runs (19 steps); with the constant, before the check, it ran 766 steps to its heap limit.
      - **Fuzzing after the check.** `clamps --seed 1` to `8`, 300 mutants each: 2,013 rejected, 391 inputs batched a run, 124 loaded mutants changed a loop that holds a run, and no comparison differed in any class.
      - **Not checked, and accepted.** The loader does not check the arithmetic of the loop's graphs, the head's test and the latch's increment, and NVR.md says so. This leaves gap 33 **closed for memory safety and the resource limits**. `append_run` bounds a batch's count by bounds of its own (`machine.cpp`, R):
        - the run's own `end`;
        - the remaining step budget divided by the kind's steps per iteration;
        - the heap room below the collection threshold;
        - `Heap::max_elements`;
        - for a copy, the source's length.

        It then charges `iterations * iteration_steps`. So graphs that compute something other than the converter's circuits can change only the result a hand-built image computes. They cannot pass the step, heap or storage limits, or reach memory outside an entry. A latch that counts by more than one makes the batch charge more steps than the loop would, which errs on the safe side. A head that tests past `end` makes the batch stop early, and the loop then goes on element by element. The one remaining difference is in the results of images the compiler does not emit. None of the 2,400 mutants showed it.

**Questions for the maintainer.**

- **Q1:** which definition of "safe" (gap 12, section 1.2)? Answered: both (a) and (b); written into `Neura0.3.1.md`.
- **Q2:** may the image-level "authorized" of section 1.3 stand for 0.3.1 (gap 9)?
- **Q3:** should a subset of the Tier 3 checks run always (gap 1)?
- **Q4:** should `bad_alloc` become a trap (gap 13)? Answered: no, a defined fatal outcome (status 71).

34. **A parallel item's step budget is the program's, so the run's step limit could not end a run inside one.**
    - *Kind:* the step limit was not exact (determinism contract); not memory safety.
    - *Found by:* the native image fuzz, 14 findings of one cause.
    - *What happened.* `start_parallel_item` took the item's step and heap budgets from the program (`Parallel.limits(steps, heap_cells)`, any positive int64) and `run_item` gave the item's state exactly that. The run's own limit applied only when the item had finished (`finish_parallel_item`), so an item with a budget of 7.7e11 steps and a loop ran as long as it took: the fuzz images are 617 bytes (the corpus image `parallel-item-issues-a-host-request.nvra` with its budget widened and its item replaced by a self-loop) and ran past 8 s under `--max-steps 4000` at tiers 0, 1, 2 and with `--jit=on`. At the source level: an item budget of 20,000,000 under `--max-steps 4000` took 5.2 s and ended with the item's trap. Every step was counted; none failed to return.
    - *Why it was not memory unsafe.* The item is an ordinary run in its own state under its own heap budget; it only ran long.
    - *Fix (the maintainer's design).* `start_parallel_item` gives an item the fewer of its declared steps and the steps the run has left (`limits_.max_steps - min(steps_, limits_.max_steps)`) when it starts; the program still reads back the declared `max_steps`. An item that uses up a clamped budget ends the run with the run's own step-limit trap (status 152, `step limit exceeded: N steps` with the run's N, no "(item ...)"), raised at the join, in index order. An item that uses up its own smaller declared budget traps as that item, unchanged; an item inside its clamp behaves as before, including the sum check at the join. A map started with nothing left ends the run at the start. The run's count at the start does not depend on the worker count, so the clamp is deterministic. **Nesting:** an item's state has its budget as its own `max_steps` (`run_item`), so a nested start would clamp to what the item has left; but the runtime refuses any scheduler operation in an item ("a parallel item cannot use tasks", `machine.cpp:3806`), so no item can start an item or a task and there is nothing nested to clamp (the corpus image `parallel-item-nested-budget-past-the-run-limit.nvra` pins the refusal and says what must hold if that ever changes). Items in flight together each get the same remaining count, so the work done before the join notices is bounded by the number of items in flight times the steps the run had left (Concurrency.md section 12).
    - *Tests.* `backend-vm`: `a_parallel_items_declared_steps_do_not_outlast_the_runs_step_limit` (tiers 0 and 2, one and two workers, twice each), the controls `a_parallel_items_own_smaller_limit_still_traps_as_the_item` and `parallel_items_inside_their_clamp_but_over_the_sum_trap_at_the_join`, and the corpus images `parallel-item-budget-past-the-run-limit.nvra` (the 617-byte image under `; max-steps: 4000`, status 152, `4000 steps`) and `parallel-item-nested-budget-past-the-run-limit.nvra` in `hand_built_images_are_refused_where_the_loader_or_the_runtime_checks_them`; `backend-host` `a_run_ended_by_a_clamped_parallel_item_records_and_replays`; CTest `parallel-step-clamp` (the source repro and the image, `--max-steps 4000`, at tiers 0, 1, 2, `--jit=on`, tier 3 machine code, interpreter and off, one and three workers, twice each: 56 runs, all status 152 with the run's text). With the clamp removed the clamp test, the record and replay test, the corpus image (it hangs: 90 s timeout) and `parallel-step-clamp` (still running after 30 s) fail, and the two controls pass either way.
    - *Compatibility.* A trace recorded before the change differs only if its run exceeded the step limit (in an item): such a run ended with the item's trap or ran on, and now ends with the run's trap, so its replay reports a different outcome. No other run changes: 30 of 32 runs of the existing parallel programs (outputs, `--stats` steps and peaks, and status, at one and three workers, without and with `--max-steps 30000`) are byte-identical between the binary before and after; the two that differ are `traps.nra heap` under `--max-steps 30000`, where item 2 needs between 30,000 and 60,000 steps before its heap trap (measured with the new binary at 30,000, 60,000, 100,000, 200,000, 400,000 and 1,000,000: the heap trap from 60,000 up) and so, under 30,000, now ends the run on the step limit, as the rule says.
    - *Owner:* the maintainer decided; this study implemented.
    - *Status:* **closed.**
35. **A parallel item's heap budget is the program's too.**
    - *Kind:* the heap limit was not exact (determinism contract; host memory).
    - *Found by:* reading, while listing the other program-chosen numbers for gap 34.
    - *What happened.* `run_item` gave an item's state `max_heap_cells = item.max_cells`, the program's `ItemLimits.max_heap_cells` (any positive int64), not bounded by the run's `--max-heap-cells`; only the fixed `parallel_item_cells` and the argument were charged to the run. `tools/hang/item-heap.nra`: an item that builds a 4,000,000-element list under `--max-heap-cells 1000` completed with status 0. A budget of 2^40 cells would have taken the process past host memory (status 71, not a trap).
    - *Fix (the maintainer's ruling: the same clamp as gap 34, no reservation).* `start_parallel_item` gives an item the fewer of its declared cells and the cells the run has left. **Which counter:** the run's limit less `live_cells_ + the item's own charged cells`, the quantity `ensure_heap_cells` compares. `live_cells_` includes entries a collection would reclaim, so it depends on when collections ran. When the declared cells fit in what is left even by that count, the clamp cannot bind and the count is not needed (the item gets its declared cells, which is also what the exact count would give). Otherwise `start_parallel_item` first runs `collect`, and the cells left are those of what is reachable, which does not depend on collection timing, the tier or the number of workers (what is reachable is the program's; collection timing is not part of the contract). The collection is the cost of a clamp that binds (one per item start); a program whose items declare fewer cells than the run has left pays none. An item that uses up a clamped heap budget ends the run with the run's heap-limit trap at the join (status 137, `a parallel item passed the cells the run had left of its N-cell limit`), before the item-trap path; an item that uses up its own smaller declared cells traps as that item (137, `(item i of a parallel map)`); with nothing left at the start the run traps there (`no heap cells of the run's N are left for a parallel item`). No reservation: items in flight each get the same count, so the work before the join notices is bounded by (items in flight) x (cells left), and a first item with a large declared budget cannot starve the parent or later items (Concurrency.md section 12).
    - *Tests.* `backend-vm`: `a_parallel_items_declared_heap_does_not_outlast_the_runs_heap_limit` (tiers 0 and 2, one and two workers, twice each), the controls `a_parallel_items_own_smaller_heap_limit_still_traps_as_the_item` and `parallel_items_inside_their_heap_clamp_but_over_the_run_limit_trap_at_the_join`, and `every_heap_limit_of_a_parallel_program_ends_as_the_free_run_did_or_on_the_heap_limit` (every heap limit from 1 to the unconstrained peak of a parallel program, at one and two workers: each run equals the free run or ends on the heap limit, and the two worker counts agree); `backend-host` `a_run_ended_by_a_clamped_parallel_items_heap_records_and_replays`; CTest `parallel-heap-clamp` (the 4,000,000-element repro under `--max-heap-cells 1000` at tiers 0, 1, 2, `--jit=on`, tier 3 machine code, interpreter and off, one and three workers, twice each: 28 runs, all status 137 with the run's text). The gap 18 sweep (`a_collection_under_heap_pressure_...`) still passes. With the heap clamp removed the clamp test, the record and replay test and `parallel-heap-clamp` fail (the repro completes with status 0); the own-limit control and the sweep still pass (the sum control, which I fixed after that run, was not run with the clamp removed).
    - *Compatibility.* The existing parallel programs (map, shared, traps with four cases, two backend task programs) compared before and after at one and three workers: with no heap limit and with `--max-steps 30000` all runs are identical; with a heap limit of 100,000 or 20,000 cells (so that the clamp binds) the output, the steps and the status are identical and only the `peak heap cells` statistic differs (695 to 742, 1401 to 1341, 1366 to 1312): the collection at item start moves collection timing, which is not part of the contract. A trace of a run whose item went past the run's heap limit differs; no other trace does.
    - *Status:* **closed.**

**Program-chosen numbers that stand in for one of the run's limits (from reading).** Gap 34 and gap 35 are the two found.
- *An item's steps:* gap 34, now the fewer of the declared steps and what the run has left.
- *An item's heap cells* (`ItemLimits.max_heap_cells`): gap 35, now the fewer of the declared cells and the cells the run has left.
- *An item's frames, stack cells and handles:* taken from the run's (`run_item` copies `max_frames`, `max_stack_cells`, `max_handles`), so bounded by it.
- *Tasks* (`spawn`): the count, the queued messages and the pending host requests are the run's `max_tasks`, `max_queued_messages` and `max_pending_requests`; a task's steps are the run's own `steps_` (one count for all tasks), so a program cannot give a task a budget.
- *Channel and select capacities, timers and deadlines the program picks:* a capacity only caps a buffer, and the run's `max_queued_messages` bounds the total queued; a deadline is a time, and no wall-time limit exists to bound.
- *Kernel calls:* the step charge is the table's formula over the arguments, evaluated and charged against the run's limit before the call (`charge_kernel_steps`); a scalar the program passes cannot lower it, and a kernel with a work budget is not bound (no kernel has one).
- *Class hooks* (`hook-enter`, only in images before NVR 1.16, since class hooks were removed): the nesting limit is the runtime's constant (64); a hook runs on the run's step count.
- *Generators:* a resume runs on the run's step count; no number of the program stands in for a limit.
- *Collection sizes in an image or program* (`allocate-collection`, `repeat-collection`, `append-run` counts): checked against the run's heap cells and the element limit before allocation (gap 13); the `append-run` count is clamped by the run's steps and heap (`append_run`).
- *Host answers' sizes:* gap 16, a heap value charged to the run's heap.
- *The server host's per-request limits and the launcher's container policy:* chosen by the operator or the packager as the run's own limits (`request_worker.cpp:302`, `launcher/main.cpp:88`, where a command line can only lower the container's), not by a program during the run.

## 5. What exists today

### 5.1 `program-fuzz`

`scripts/program-fuzz.py` (R, lines 1-60 and 1420-1470; the generator, lines 175-1276, skimmed by the survey).

**What it generates.** Valid Neura source programs, each a pure function of its seed. A fault mask turns on one failure path at a time: overflow, an index out of bounds, the unwrap of an absent optional, use after destroy, a slice inside a character, a NaN converted to an integer, division by zero, deep recursion, or a trap in a task. It does **not** mutate images, NeuraIR or traces, and a build that gives any diagnostic is a failure.

**What it compares.** Exit status, standard output and standard error (with `--stats` and `--profile`), against a `--tier=0` reference, in 25 modes:

- `--jit=off` and `--jit=on`, each with and without `NEURA_TIER_EAGER=1` and `NEURA_TIER_PROGRAMS=1`;
- the shadow oracle (`NEURA_TIER_CHECK=2`);
- Tier 3 `interp` and `native`, each with `NEURA_TIER3_VERIFY=1`, `NEURA_TIER3_AFTER=7`, `NEURA_TIER3_PASSES=0` and the region check (`NEURA_TIER_CHECK=1`).

It then sweeps `--max-steps`, `--max-heap-cells`, `--max-stack-cells`, `--max-frames` and, for programs with tasks, `--task-quantum` 1 to 4, so that a trap and a deoptimization land on every block. Some modes pin `NEURA_TIER3=off`. The `default-*` modes leave Tier 3 at its default, which is native on Linux x86-64, but pass `--profile`. So no mode runs the shipped `SparseFrames` variant with the verifier off (section 2.4).

**The oracle is differential only.** A memory error shows only as a difference or a crash, or as a sanitizer report in a sanitized build.

**The CTest entry.** `program-fuzz` is `--quick --jobs 3`, three seeds at `--coarse 40` (`CMakeLists.txt:1656-1666`, R; NVM.md:218). Its limit is 600 s, or 1,200 s × 6 in the shards (`tier2.yml:202`, R).

**What it cannot reach.** Anything the compiler never emits:

- forged handles;
- the NVR-level `RetainCellStorage`;
- malformed sections;
- the loader's rejection paths.

That is the case for the phase 2 fuzzer.

### 5.3 The NVR image fuzzer (phase 2)

`tests/fuzz/image_fuzz.cpp`; how it works is in `tests/fuzz/README.md`.

**What it does.**

- It mutates NVR images, both structurally (decode, edit fields, encode) and byte by byte.
- It checks that the production loader rejects each image, or that the image runs the same way at tier 0 and at tier 2. The tier 2 run lifts every block and forms every program at once, runs tier 3 on its IR interpreter, and uses two parallel workers for half the inputs.
- Every run is under small limits, and every host service is stubbed, so no capability is reachable.
- Half the inputs run with `NEURA_TIER3_VERIFY=1`, so that a broken verifier rule aborts.
- Each input runs in a child process with a 30-second limit.

**Campaigns on 2026-11-28.**

- Built RelWithDebInfo with `-fsanitize=address,undefined -fno-sanitize-recover=undefined` (AppleClang, macOS arm64), with one process in the machine's fuzz slot.
- 24 seeds: the 15 trap cases of the runtime-check corpus, 9 compiled programs and the corpus.

| Focus | Hours | Executions | Distinct loader rejections | Findings |
| --- | ---: | ---: | ---: | ---: |
| `results` (FUNC result types) | 0.5 | 24,000 | 129 | 0 |
| `append-run` | 1.0 | 35,081 | 315 | 0 |
| `kernels` | 0.5 | 19,788 | 399 | 0 |
| `hooks` | 0.5 | 2,737 | 162 | 0 |
| none | 1.0 | 46,151 | 504 | 0 |
| **All** | **3.5** | **127,757** | **703** | **0** |

- **The table's totals.** Distinct rejections are counted with their numbers taken out; the total is the union over the campaigns, not a sum. The table leaves out 17 short smoke runs (about 5,400 executions) that tuned the mutator.
- **Outcome.** No crash, sanitizer report, hang, internal error or difference between tiers occurred. Each image was either rejected by a loader check, or it ran and gave the same outcome, status, trap kind and step count at both tiers.
- **Coverage was not measured.** "Distinct loader rejections" and "distinct run outcomes" are the only measures of what was reached. The campaigns mutated mostly the small hand-built images and nine programs, so the loaded images that ran are close to those seeds.
- **What the fuzzer does not reach.**
  - Tier 3 machine code, which exists only on Linux x86-64.
  - The real host providers, because every service is a stub. The QUIC session-ticket bytes, which reach OpenSSL's `d2i_SSL_SESSION`, would need a provider-level target.
  - `.nir` files and traces.

**Managed list runs.** `neura_image_fuzz clamps` (CTest `image-fuzz-append-runs`) mutates the two append-run seeds with the `append-run` focus. It compares each mutant's tier 1 run with batched list runs against the element-wise run under a block observer, at its limits and under swept step and heap limits. A seed, or a mutant that kept its seed's loops around the `append-run` exits (the functions holding them, and every graph, constant and type), must match. A mutant that changed such a loop is held only to no internal error and an element-wise observer (gap 33). With the loader's loop check, over eight campaigns of 300 mutants (`--seed 1` to `8`), no comparison of either class differed. The mutator draws with `std::mt19937_64` and its own reduction, so every platform makes the same mutants from a seed image; the seed images themselves change with the standard library and the converter.

**The corpus.** `tests/fuzz/corpus` holds 37 images (25,678 bytes), each the first input of a distinct run outcome mutated from a seed of at most 8 KiB. Its manifest lists each file's campaign, input and expected outcome. The CTest entry `image-fuzz-corpus` replays the corpus in a fraction of a second and fails if an image no longer loads, if the runtime reports an internal error, or if two runs differ. Its sanitizer coverage comes from the Tier 2 shards.

### 5.4 Native campaigns on Linux x86-64

The campaigns of section 5.3 ran on a Mac, where tier 3 has no machine code. These ran `neura_image_fuzz run --native` (tier 3 as machine code and the region JIT on) on Linux x86-64, in a build with `-fsanitize=address,undefined -fno-sanitize-recover=undefined` (GCC 14, RelWithDebInfo), in the fuzz slot, from the 63 seeds that `make-seeds.py` builds (the runtime-check corpus, the compiled programs and the corpus). The fuzz slot allows 15 minutes at a time, so each focus ran once; the first campaign was longer.

| Focus | Seed | Hours | Executions | Distinct loader rejections | Findings |
| --- | ---: | ---: | ---: | ---: | --- |
| none | 101 | 0.651 | 142,408 | 832 | 13 hangs, one cause (below) |
| `results` | 102 | 0.240 | 106,449 | 153 | 0 |
| `kernels` | 103 | 0.240 | 31,800 | 454 | 0 |
| `hooks` | 104 | 0.240 | 4,206 | 187 | 0 |
| `append-run` | 105 | 0.240 | 32,697 | 351 | 1 hang, the same cause |
| none, after the gap 34 fix | 106 | 0.241 | 74,709 | 658 | **0** (no hang; nothing else found) |
| **All** | | **1.85** | **392,269** | | **14 hangs before the fix, none after; no crash, no sanitizer report, no difference between tiers** |

- **The hangs are gap 34**: a parallel item's step budget is the program's, so a run with `--max-steps 4000` stays inside an item that has a budget of 10^11 steps or more. All 14 are the same 617-byte image shape. They are not a step that fails to return.
- **Hooks are not covered by these campaigns.** The `hooks` focus ran 4,206 executions in 14 minutes (the verifier makes each slow): too few to count as a clean result, so the case does not cite it as one. The hook operations are pinned by `hook-operations`, `hook-references` and the macOS campaign of section 5.3 (2,737 executions), which are the evidence, and the native Tier 3 path of a hook is not fuzzed.
- The same limits as section 5.3: mutated images reach the loader's checks far more often than the runtime's; coverage was not measured; host services are stubs, so the providers are not reached.

### 5.5 The `.nir` library identity, over the whole library

`tests/tools/nir-strip-library.py <build> <source>` runs the `backend-nir` test `a_library_copy_without_its_metadata_is_refused_at_any_format_version` over every file of the installed library instead of its fixed list: each kind of metadata a library file's copy in a `.nir` holds is removed alone and all together, and every copy must be refused with its kind's reason (gap 11; [Tooling](../lang/Tooling.md)). It is not a CTest entry, because it lowers every library file several times; run it once before a release. On 2026-12-03 (`1919fff1`): 535 library files, 6,283 cases, 0 unexpected.

### 5.2 The sanitizer shards

`.github/workflows/tier2.yml:155-245` (R):

- **Configuration.** Linux x86-64, GCC 14, `-fsanitize=address,undefined -fno-sanitize-recover=undefined`, RelWithDebInfo (so `NDEBUG`), `NEURA_TEST_FRAME_HOOKS=ON`, without the static launcher or dispatcher, `NEURA_TEST_TIMEOUT_SCALE=6`, a 1 GiB stack.
- **Run options.** `ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1:abort_on_error=0` and `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`. Six shards each run every sixth CTest entry (`-I n,,6`).
- **Excluded:** `native-install` (the launcher needs only libc) and `native-container` ("Text file busy" from the leak checker) (`tier2.yml:212-235`, R). So the launcher's container reader (section 2.7) is never sanitized.
- **Skipped under `NEURA_TEST_SANITIZERS=1`:**
  - the 30 ms keep-alive latency check in `server-host`;
  - the `mlock` check in `backend-host`;
  - the decompilation of each `lifetime-programs` image, except where a `.deopt-in` check needs it;
  - case 61 of the lifecycle scenarios (gap 25).
- **Known limits:**
  - `backend-reference` has not finished within its limit (CHANGELOG, known issues);
  - a skipped test does not fail the job;
  - the job is manual and not required to merge;
  - the JIT is on in the shards (`--jit=auto` is on for x86-64 Linux, `src/jit/jit.cpp:89-91`, R), so Tier 2 and Tier 3 machine code runs unsanitized there;
  - the Tier 3 checkers run only in the entries that set `NEURA_TIER3_VERIFY=1` themselves (section 2.4).
- **Not in any shard:** ThreadSanitizer, MemorySanitizer, a sanitized macOS, arm64 or Windows build, and a sanitized fuzz of untrusted files.
- **U:** this study could not check whether, or when, a sanitizer run last passed.
