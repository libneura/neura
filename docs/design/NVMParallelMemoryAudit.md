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
