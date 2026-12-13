# Parallel NVM publication and root audit

This is an implementation checklist for the [multicore design](NVMMulticoreScheduler.md).
It does not amend [the language memory model](../lang/Concurrency.md#54-memory-model)
or certify the reference NVM for concurrent access. Five groups organize the
audit; the group boundaries do not change what [transferability](../lang/Concurrency.md#51-transferable-types)
permits. Native and externally managed state remains a separate boundary.

| Group | Required publication and lifetime transition | Initial verification case |
| --- | --- | --- |
| Immutable values, closures and enum boxes | Publish the initialized graph at spawn, send or static publication. Prove the target was deeply immutable or already has an allowed sharing contract. A `const` binding or read-only pointer does not suffice. | A child always sees all fields of a published graph; a captured mutable alias and a changing `ConstPointer` remain rejected. |
| Scheduler handles and values in flight | Linearize channel send, receive, close, select and cancellation against the actual operation. Keep a typed root through admission, buffering, registration and handoff until the recipient publishes its own root. | Race a buffered send against close and cancellation; check committed FIFO, exactly one continuation and collection before receipt. |
| Guards and monitors | Publish prior writes on unlock and acquire them before guarded access. The application guard may survive suspension; the internal scheduler lock may not. Borrowed values cannot escape and outlive the guarded scope. | Park and migrate a guard holder, cancel another waiter, force collection, then verify exclusive ownership, progress and intact state. |
| Atomic and lifetime-managed pointers | Respect the documented per-object ordering of atomics, ownership claims, weak/soft state and locked interiors. Do not publish an atomically replaced handle while disposing its still-observable result. | Race replacement with load/claim and a collection; verify old-value lifetime and exactly one disposition. Record observable weak/soft and budget outcomes. |
| Task result and ownership transfer | Only the task's owner mutates live frames. Publish the result before retiring its last continuation root. `join` can transfer an otherwise nontransferable value; that does not allow another task to retain a concurrent mutable alias. Cancellation stays cooperative and join uncancellable. | Force collection between completion and join, and again after transfer; compare state, heap limits and trace with the reference path. |

## Shared heap boundary

- [The heap](../../src/nvm/heap.hpp) exposes internal `Ref` values that hold entry
  pointers. A valid logical handle cannot by itself keep an internal entry,
  collection backing store or builder alive across a scheduling transition.
  Review every such borrowed view across all tiers, including kernel arguments
  and native fast paths. Do not retain these views in a waiter, queue or provider.
- In the reference [machine](../../src/nvm/machine.cpp), `visit_roots` walks the
  active frame chain and its regions, then suspended task frames/regions,
  initialized constants/globals, retained results, queue or select operands,
  stashed values, deadlines, static handles and temporary allocation roots.
  Scheduler-owned channel, guard and monitor edges must remain covered too. An
  active frame can no longer mean one run-wide `frames_` after true parallelism.
- Keep roots associated with the task, including any pending outcome and
  region claims. Handoff must be continuous: the former owner releases its
  roots only after another accepted root record accounts for them. The parked
  state is not a claim that roots were already published.
- A worker may acknowledge a collection epoch only after publishing its live
  references and dropping internal locks needed by the collector. The collector
  acquires all matching acknowledgements before traversing. Timer/reactor or
  blocking-service threads carry stable operation identifiers and detached
  native data, not unmanaged pointers into the VM.
- A conservative first heap must serialize mutable allocator, handle, alias,
  and collection metadata until a stronger concurrency protocol is verified.
  Do not hold the heap lock across application code, a task park, a provider
  call, or the rendezvous wait. The lock order must compose with scheduler
  objects and event commitment; global locks are not a substitute for task
  ownership, initialized slot tracking or root publication.

## First execution gates

1. Preserve the current compiler/verifier contracts at each tier. The
   [task analysis](../../src/neura-ir/task_analysis.cpp) and
   [image loader](../../src/nvr/loader.cpp) checks are necessary but were not
   evidence for host-level memory ordering, root visibility or safe migration.
   No existing C15 restriction is relaxed. Audit global initialization,
   reachable virtual calls, captured aliases and temporaries after inlining.
2. Verify a complete per-task root view at every supported interruptible
   boundary. Sparse native frame reconstruction is currently driver/variant
   dependent; native register or helper scratch roots must not be missing.
   Do not enable a tier for multicore solely because the same image works on
   the reference scheduler or `Parallel.map`'s independent heaps.
3. Validate actual shared-heap operation on Linux with forced collections,
   concurrent transfers, transition/cancellation races and repeated cleanup.
   This requires host memory-ordering checks and sanitizer-compatible builds
   in addition to the bounded lifecycle model. Compare legal outcomes and
   observable effects against the reference conformance suite, not incidental
   worker arrival order.
4. Bind observable operations to the conservative recorder at their real
   commit point. A valid replay capture must reproduce a legal outcome on one
   worker and the original worker count without repeating external effects.
   The current serial traces and the new isolated envelope/model are separate
   validation tracks, not evidence that live parallel replay already works.

Until those gates pass, the worker coordinator and rendezvous are tested
building blocks. They do not switch ordinary `spawn` to parallel execution.

## First live shared-heap interpreter slice

The next useful milestone is two ordinary scoped tasks executing interpreted
blocks at the same time in **one** NVM run and heap. Start with Linux Tier 0,
an explicitly selected internal mode, and statically resolved calls. Admit
one verified operation family: exact fixed-layout objects and homogeneous
arrays with scalar or ordinary strong-reference fields, typed allocation,
field/element access, and task-private region lifetime. Keep spawn, join,
cancellation and limits authoritative at their existing logical boundaries.
Admit immutable shared values only when the verifier can prove publication
of the entire permitted graph; otherwise keep admitted graphs task-private.
The profile is intentionally smaller than the eventual language support.
Reject incompatible images at admission. Do not quietly use a different
scheduler if a reachable operation is unsupported.

1. **Separate the real state.** Move the live frame stack, initialization
   bits, regions, block cursor, scratch arguments, and any in-flight allocation
   to an explicit continuation or worker context. The current
   `State::frames_`, `scheduler_->current`, scratch vectors and current block
   are not thread-local. Keep the immutable verified image and trace plans,
   heap, global/scheduler structures, resource counters and logical operation
   commits in the shared run. Precompute admitted trace plans before dispatch
   or give their caches explicit synchronized ownership. No helper may
   resolve the current task through ambient run-global state.
2. **Use a small heap gate, not a lock around the interpreter.** Reference
   lookup, checked entry access, metadata mutation and budget reservation run
   under one mutex. Pure graph computation and private frame operations run
   simultaneously outside it. After leaving the gate, retain typed logical
   handles, never `Heap::Ref`, `ElementView`, entry pointers, allocator
   views or borrowed kernel memory. The first profile acquires no scheduler
   object lock under the heap gate, and no thread waits for a safepoint,
   provider, scheduler lock or trace buffer while holding the gate. Workers
   on a ready round may contend briefly for it; a pending collection does
   not admit new managed borrows before acknowledgement.
3. **Split allocation at `ensure_heap_cells`.** This path can currently
   collect synchronously with borrowed state and can clear soft cells under
   pressure. Replace its admitted-tier call with a restartable reservation:
   return a bounded, task-owned allocation intent when collection is needed,
   retain initialized Builder edges and temporary roots, release all locks
   and borrows, and rendezvous at the pre-effect boundary. The continuation
   retains the already-charged logical step. After the epoch, revalidate the
   same task/operation and reserve capacity under the gate; atomically
   allocate, write the initialized result, and retire the intent. A successful
   reserve commits exactly once. An unavailable reservation, exhausted root
   capacity or shutdown must follow a documented failure path, not silently
   omit a root or publish a half-created handle. Soft/weak cells and
   background heap release remain outside this first profile.
4. **Give the collector one complete stop contract.** Reuse the frame
   `TracePlan` and Builder edge walk from `visit_roots`; move active frames
   out of its former single-worker assumption, not out of its root set.
   Publish initialized frame and region roots, call result/failure scratch,
   temporary and Builder roots with the exact task and collection epoch before
   acknowledgement. Parked/queued continuations keep a task-keyed packet until
   the new active owner has restored roots. Separately freeze scheduler roots:
   ready results, in-flight typed transfers, initialized globals/constants,
   static regions and any admitted wait payloads. No raw handles cross the
   provider boundary. A collector acquires the world lease, snapshots other
   roots without holding worker/queue locks, then takes the heap gate and
   uses the original edge tracer and sweep. Missing/stale views fail closed
   before any marks change. A physically valid typed root is not proof that
   every required root was supplied.
5. **Measure the actual boundary.** Compile and run a program where two
   ordinary workers own real frames, contend on heap operations, and both
   finish useful work. Force pressure after an allocation operand leaves an
   initialized slot but before its reference-containing Builder gets a heap
   handle. Force a separate collection while an owned continuation is parked
   and moved to a new worker. Verify survivors and reclaimed garbage with
   the production collector, same logical charges and result/trap outcomes,
   and resource checks before each effect. Add cancellation and epoch
   exhaustion, allocator failure, and opposite wake orders; run TSan and
   ASan on the exercised Linux VM targets. Compare outcomes with the
   reference and verify actual effect sequence before advertising replay.
   Generated code, pointer/storage aliases, weak/soft eviction, monitor
   interiors, host callbacks, foreign/kernel borrows and concurrent GC each
   require their own gates. Do not remove any current C15 restrictions.

The bounded model in `tests/model/test_parallel_heap_gate.py` isolates step 3:
two workers, two collection epochs, a contested heap gate, and a Builder
whose reference has no other root. It explores each reachable operation and
collection ordering and demonstrates failures for an omitted Builder root,
acknowledgement while borrowing the heap, or a stale epoch. It is an
executable specification of the handoff, not VM, memory-ordering or
production-GC evidence. Detached scalar proposals and worker-local array
parcels likewise do not establish general shared-heap execution.

### Read-only entry cut for the first two live workers

Use this narrower gate before the restartable allocation step above. It tests
actual interpreted scratch/frame ownership and the shared `Heap` access
boundary without permitting a write. Two units of detached scalar arithmetic
or a worker reading a copied array do not meet this gate.

| Admit first | Keep on the authority or reject from the worker profile |
| --- | --- |
| A bounded Tier-0 slice holding one real, strictly claimed child continuation. Graph inputs and destinations may contain only previously verified integer scalars; the sole reference operand is the array receiver slot below. Scalar assignments must not change any reference initialization bit. | Enter/release regions, any allocation or call, global access, pointer/storage aliases, host or scheduler effects, record commits, tier callbacks, hooks, and native frame execution. Spawn and ordinary join remain on the authority. |
| The actual `StateOp::ReadElement` on a previously created, exact `Array` of one non-reference integer type, initially 64-bit elements. Require a direct initialized receiver slot, no aggregate component interpretation, and one bounded scalar index from a slot, constant or proven identity lanes. Use a scalar result slot and a defined resume block. | `ReadField`, `ReadLength` on aggregate types, reference-valued loads, variable layout/type dispatch, lists and mutations. In particular, do not treat an element view or linked const binding as a lifetime proof. |
| Task-private ownership proven for both receiver handles and their backing storage by the authority before either continuation leaves. The complete typed frame/region roots stay immutable across the worker slice. | No application thread, including the authority, releases one of these regions or writes to the heap while reader claims are admitted, except the collector under a completed stop. Only allow additional heap work once its own gate and root protocol are covered. |

**Effect boundary.** The canonical sequence is `read`/`require_initialized`,
`typed_entry`/ `entry`, `checked_index`, then `Heap::element`. All lookup and
dereference, including the released-storage tombstone check, occur inside
one exclusive heap gate. A copied name is not enough to keep the object
live. Workers must not return `Heap::Ref`, `ElementView`, backing addresses or
foreign views, or call `State::fault` with ambient run-global frames. Return
only the scalar result or a typed failure with sufficient block/operand
provenance for the authority to deliver the existing diagnostic. For an
eligible array, invalid/released handle, reference type and bounds failures
must retain their reference ordering. If pre-admission cannot prove a
supported live layout, decline before moving the frames. Do not replace
invalid values with zero or weaken the bounds check. This gate does not
verify the order of arbitrary parallel traps; it commits a bounded receipt
once in the authorized reference turn.

**Root custody.** Snapshot the full initialized reference slots of the
entire continuation with `visit_frame_roots` and include every
`FrameStack::regions[*].handles` entry. The array receiver is rooted by its
trusted physical typed identity, not by a scalar scratch word that happens
to equal the handle. The frame packet is invariant here because slices
cannot alter managed slots or region membership. Publish a generation-tagged
packet before changing custody; a registered parked packet stays pinned
until restoration is confirmed, and a returned scalar receipt does not
extend the receiver's lifetime. Do not rely on rescanning only
`TaskContinuation::suspended()` after the frame has moved. The current
`task_heap_permit` inbound scan also assumes the authority sees all the
current frames; reuse it only before dispatch or extend it for every active
worker. A stale region handle cannot be accepted as a valid pin. Preserve
the reference tracer's treatment of known expired aliases elsewhere; an
inert expired name is not a replacement for a required live root.

The collector still needs the non-worker sources in `visit_roots`: the
initialized globals and constants, static storage, suspended frame/region
roots, retained task results, wait targets and typed send payloads, select
arms, stashed outcomes, timers, and any registered escrow packets. Use
`visit_scheduler_edges` for reachable channel buffers and guarded objects,
and the ordinary heap edge walk for initialized object fields and
reference-bearing collections. The first slice has **no** new Builder,
pending result allocation or provider callback; reject these paths here
rather than omitting their existing roots. Root plans, profile caches and
interpreter wiring scratch are separate from the array gate: avoid sharing
lazy `TracePlans`, `BlockPlan` caches or graph probe counters unsafely.

**Collection check.** Close new borrow admission when an epoch is requested.
A reader already inside the gate may finish its bounded load, release
its raw borrow, and acknowledge only after publishing the matching epoch's
complete root view. A fresh reader must poll or wait outside the heap,
queue and registry locks. Only a collector holding the world lease and the
gate may call the production tracer and sweep; verify every still-owning
worker or parked task is represented, and reject a stale or incomplete
packet before marking. No force-free or region teardown may race with a
reader that has not handed back its claim. Verify both directions: request
collection while one worker is deliberately between lookup and dereference,
and request it while the other continuation is rooted but between workers.
The first collection must wait for raw-borrow release, and the moved task's
receiver must survive both. Compare a real compiled load's value, bounds
failure, scheduling charge, and replay against the serial oracle; include
a stale packet and revocation case. Keep this gate explicitly experimental
until the actual VM path, not just the models, passes.

`PrivateHeapReadGate` is the isolated implementation seam for this cut. Its
strict native claim and root registry protect an exclusive, bounded
`Heap::element` observation, parked packet migration, and stop-the-world
collection on a real `Heap`. Its fixture supplies an exact scalar-array
tracer suitable only for that fixture; actual interpreter integration must
supply the production tracer and semantic root sources above. The gate
does not restore any VM frames, support nonterminal parked cancellation, or
expose a supported scheduler mode.

The gate also supports explicitly selected shared-reader leases; the
exclusive mode remains the default. The shared critical section is limited
to the constant handle-table lookup, entry kind/type and fixed metadata
reads, and one checked scalar element load from initialized W8 backing.
It does not run the interpreter's lazy caches, mark bits, allocator,
worklists, or metrics. A collection still closes admission before waiting
for both readers to acknowledge, then takes the gate exclusively.
Nothing in shared mode gives the authority or another service permission
to mutate an entry while a reader is admitted.
