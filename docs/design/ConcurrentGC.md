# Concurrent collection design

## Goal and non-goals

Reduce time spent stopped for tracing and sweeping in allocation-heavy Neura programs without changing their outputs, host effects, or resource-limit outcomes. Report application throughput, pause tails, peak process memory, startup, and CPU together. Background execution is not a promise of zero pauses or a substitute for the wider runtime speed work.

GC has two distinct jobs: deciding which handles are dead and physically returning their backing storage. Do not make either job depend on the other thread's scheduling for language-visible decisions. Preserve the serial collector as a supported policy and a differential oracle.

## Background release experiment

`--gc=background-release` moves eligible, already-detached blocks to a bounded per-execution queue. It runs in the daemon's application worker, in the direct runner's process, or inside the embedding process. Its helper knows no VM or allocator-pool state. Handle invalidation, aliased-storage accounting, task-owned resources, soft-pointer eviction, traps and all reachability stay on the VM thread. The 4 MiB bound includes one staged and one submitted batch. A full or busy queue falls back to inline free; startup failure, normal return and trap teardown do not leave detached jobs behind. The code does not release the allocator's in-use pools or run guest cleanup on a helper.

Evaluation: x86-64 Linux, GCC Release, same precompiled large-slice churn image, eleven alternating fresh process runs per mode with runtime statistics. The background mode handed off about 451 MB per run (median); exact output, steps, peak logical cells, trace, replay, and a forced HeapLimit trap agreed. Serial median was 56.4 ms versus 66.1 ms in background mode. Median p99 pause upper bound was 3 µs versus 15 µs; median maximum was 115 µs versus 116 µs. The tree fixture collected pooled objects and handed off no bytes. These measurements reject background release as a default speed optimization. Keep this experiment separate from the RC. The full daemon integration test needs a host that permits its Unix-domain socket.

## Concurrent tracing

`--gc=verify-background-mark` is a bounded differential checker, not an alternative collector. It samples a few early epochs and then exponentially spaced epochs on native top-level executions. A safepoint copies typed roots and adjacency into an immutable snapshot; an independent worker checks its reachability set against the one found by the serial collector. It can run while the VM continues, but never decides a release. Unbounded snapshots and unavailable workers are skipped; the last queued comparison is drained on exit. `--tier-stats` reports completed epochs, not attempted or skipped captures. This checks graph traversal and the exact epoch handoff; it does not prove the shared enumeration covers every root or mutation path.


1. **Share the exact visitor.** One visitor enumerates typed roots for both collectors: constants, globals, live frame slots, deoptimized or sparse native frames, region and static handles, scheduler roots, host values and launch/build temporaries. A separate typed edge visitor handles initialized object fields, active aggregate reference lanes, collection elements and scheduler-owned edges. Nil, stale references left by explicit destruction and scalar values that resemble handles must not become roots.
2. **Make the graph safe to read.** Give the tracer an epoch-stable view of handle metadata and edges. A prototype can copy a bounded graph into an immutable snapshot; it must never retain a pointer into the mutable VM heap. A production version should avoid copying the entire heap at a safepoint. Compare chunked copy-on-write or versioned edge records against a typed snapshot-at-the-beginning deletion barrier. If using SATB, publish the old references before each overwriting or deleting operation; allocate post-snapshot objects outside the cohort being reclaimed. Do not use an atomic mark bit to excuse racy reads of list buffers, field masks, pages or alias records.
3. **Complete the mutation surface.** Instrument interpreter/helper stores, native and interpreted Tier 3 fast paths, list shifts/truncation/resize/widening and bulk copies, object initialization/clearing, explicit release and region teardown, aliases, host completion, scheduler mailboxes and guards. Gate unsupported native emitters or disable those fast paths in the experimental mode until their barrier is proven. Cover both object/header and separately allocated buffer lifetime before concurrent readers can touch them.
4. **Separate scheduling from correctness.** Start work before the ordinary soft threshold, apply only a completed epoch at explicit safe points, and plan assist/fallback when allocation outruns tracing. At a hard limit use the exact current reachable set before any soft-pointer eviction or trap so conservative floating garbage cannot cause a false failure. Keeping a mark snapshot alive does not keep application handles valid after explicit destroy. Use deterministic serial collection for replay/debugger or whenever an unsupported condition is present; allow no worker to outlive an execution. If diagnostics such as `peak_heap_cells` can differ across optional policies, specify that change and prove language-level equivalence before changing the default.
5. **Budget process resources.** One helper per opted-in top-level native execution, never one per fleet member or parallel item. Cap snapshot/journal/queued bytes and adapt pacing under CPU or memory limits. Browser builds retain serial or cooperative execution unless explicit shared-memory prerequisites are met. Daemon and direct SDK runs use the same runtime policy; no long-lived supervisor may touch application roots.

### Fixed object-reference array barrier diagnostic

The private native tier-0 edge-card checker also covers literal fixed-length object-reference arrays and their checked element overwrites. The canonical array operation, including its bounds/type checks, runs first; the helper never reads the mutable array or its backing store. The authority then replaces the complete typed ID row, retaining the old row once for the exact active epoch. An array-specific witness counts overlap only when that store actually preserved its own epoch row and the verifier subsequently matched the authoritative serial result. Oversized rows cancel the whole diagnostic epoch; an unsupported or failed candidate never authorizes any reclamation.

The SDK lowers these literals to EnterRegion / RegionCollection / ReleaseRegion, even without optimization. Only lexical region custody of this exact fixed array shape is admitted: publish the copied row after canonical adoption and stack charging, and retire it before freeing the handle at lexical, frame-unwind or task cleanup. Region-owned entries contribute their existing typed continuation roots; the serial collector remains authoritative. A retirement is reported only if the exact old rooted row survives its verified cut, even when its before-image was retained by an earlier write.

The profile still refuses arbitrary region objects, repeats, transfers and static promotion, list/aggregate/resize operations, external providers, storage aliases, soft pointers, recording and replay, native tiers, and parallel application workers. The serial collector, traps, budgets and default runtime policy are unchanged. The SDK diagnostic compares real array-overwrite and trap runs against serial, and exercises cancellation from an oversized array while an earlier epoch is active. This is mutation-coverage evidence, not concurrent reclamation or a performance result.

### Quiescent current-cut receipt

The first eligible edge-card diagnostic cut is prepared before the serial mark. An owner receipt can describe the current cut only if the exact one-shot ticket belongs to this index, the whole typed root set is independently revisited and agrees (ignoring order, duplicates and nil), and the monotone copied graph revision has not changed. A successful publish, typed row overwrite (even equal) or retirement invalidates a current receipt; that same ticket may still be useful as a historical comparison. The test checks wrong roots, a foreign/stale ticket and each kind of revision change independently.

This off-by-default proof uses the diagnostic's initial helper handshake for one bounded batch. It does not wait for extra work solely to qualify a current result: a pending batch remains a historical comparison. Only an actually completed, exact candidate is compared with the authoritative serial marks before sweep. Invalid or missing candidates fall back with normal collection unchanged. It does not install mark bits, reclaim anything, generalize SATB across heap or root mutations, or establish worker/host root handshakes or an allocation-pressure policy.

### Typed deletion-log experiment

`NEURA_EXPERIMENT_GC_JOURNAL` is an opt-in diagnostic, not a collector. Unset keeps ordinary execution; `0` uses checked store helpers without recording; `1` through `4096` bound the per-execution log in handles. It records old values from initialized, typed reference fields, globals, scalar or aggregate collection positions, and soft cells before replacement or removal. It never interprets a numeric value as an edge. The entries are mutator-local; no worker consumes the log or uses it to free memory. Serial mark and sweep still make every reachability and heap-limit decision.

Overflow discards the whole log. Host exits, explicit frees and region release reject the current log; scheduler, callback and fleet executions do not provide complete logs. Isolated parallel items, browser runs and tier checker runs do not enable the experiment. Tier 3 uses a distinct Journal variant for both diagnostic arms, even with a zero capacity. A fresh object and an appended list slot contain no old reference, so they retain the ordinary inline insertion paths and their slow fallbacks. Field, global, element and component overwrites, including stores that widen a buffer, still go through the typed helpers. The IR verifier rejects raw overwrites in this variant; a cached ordinary program cannot stand in for it. A cloned callee, even inside another clone, uses the caller's write policy. Native frame entry checks still apply, and a run only caches direct calls to its own variant. Profile and tier-check variants retain their original restrictions.

`--tier-stats` reports aggregate foreground mark and sweep durations separately from total GC pauses. The split excludes snapshot checking and post-sweep bookkeeping; neither duration includes time spent freeing on the background worker. Build and run the independent reachable-set fixture and interpreter/native parity case with `ctest -R '^backend-gc-journal'`. The parity case checks output and runtime counters, actual reference-write counts, forced overflow using capacity two, and a tight-heap trap.

Before the Journal variant, both diagnostic arms used the Checkable variant, disabling fast allocation and append as well as inline stores. Twelve counterbalanced, single-core-pinned Release samples per mode used the same precompiled images and agreed on output and runtime counters. Each sample was a fresh SDK runner launch, not a warmed daemon request. The inputs ran 60,000 iterations of the overwrite fixture and 100,000 iterations of Collatz, respectively.

| Case | Ordinary serial, wall / CPU ms | Checked stores only, wall / CPU ms | Checked stores + 4096-handle log, wall / CPU ms |
| --- | ---: | ---: | ---: |
| Reference overwrite | 31.3 / 30.9 | 50.0 / 49.6 | 51.1 / 50.6 |
| Scalar Collatz | 64.2 / 63.9 | 64.0 / 63.7 | 64.2 / 63.9 |

The overwrite case recorded 180,000 non-nil handles. For this workload, the log added about 2% wall time relative to the inactive control; switching off fast paths accounted for most of the slowdown. Median peak RSS across the three modes stayed around 19.4–19.6 MiB for overwrite and 22.0–22.1 MiB for Collatz. These are measurements of the diagnostic and fallback, not a throughput or pause claim for concurrent tracing. The figures above are a historical baseline, not measurements of the Journal variant.

## Allocation latency

The fast allocator already uses size-class free lists and bump ranges backed by 64 KiB chunks. Native Tier 3 serves eligible allocations inline; creating a chunk, growing the handle table, allocating a large buffer, or collecting can take a slow path. Moving every allocation across a thread or process would put a handoff in front of that fast path.

- Measure fast/slow allocation counts and add refill, page-table, large-buffer and heap-pressure breakdowns before changing the allocator. Compare against the same image with the existing allocator.
- For objects whose lifetime is proven by escape analysis, prefer frame slots/scalar replacement or a bounded activation region. Track returns, storage aliases, closure capture, host calls, spawn, aggregate embedding and JIT deoptimization before moving an object off the heap. Do not let speculation put an escaping object on the stack. Preserve language-level stack/heap limits, pointer behavior and observable failure order, or formally specify any change.
- For escaping objects, try one bounded reserve of untouched or pre-touched chunks per native execution rather than predicting exact object lifetimes. Refill on a helper when the reserve is low; at an empty reserve either allocate synchronously or honor the deterministic resource limit. The helper prepares backing memory, while the mutator still initializes entries, publishes handles, and charges cells. A high watermark, RSS and CPU budgets, small-run controls, and idle reclamation are necessary to avoid trading pauses for runaway memory.
- Keep this in the worker/SDK runtime. The daemon supervisor can manage process admission and cache immutable artifacts, but should not own, page in, or publish application heap memory. An SDK execution without a daemon needs the same fast path, and a tiny or single-core run may be better off with no helper.

### Handle-table reserve experiment

`NEURA_EXPERIMENT_PREFETCH_PAGES=1` on this branch preallocates at most three future handle-table pages after the first 4,095 handles, capped by the configured handle limit. Reserve pages carry no live entries, do not become roots, are not scanned by collection before their first handle is assigned, and never change logical cells or handles. This tests a bounded reserve in the mutator, not an off-thread allocator.

Eleven alternating single-core-pinned Release samples used each same precompiled image in both modes. Runtime metrics and stdout agreed. The binary-tree case took substantially fewer native slow exits but regressed on elapsed and CPU time, so the experiment remains off by default and out of RC2.

| Case | No reserve, median ms | Reserve, median ms | Native allocation slow exits before → after |
| --- | ---: | ---: | ---: |
| Binary trees, 16 | 2141.7 | 2423.9 | 59,317 → 15,425 |
| Object churn, 1000 | 313.6 | 262.1 | 1,632 → 642 |
| Hash map, 200000 | 307.1 | 296.4 | 0 → 0 |
| Collatz, 100000 | 90.5 | 91.9 | 0 → 0 |

## Acceptance

- Exact collector as oracle in deterministic paired tests. Check acyclic objects, cycles, nil, stale aliases, initialized flags, aggregates, reference lists, widened backing buffers, soft pointers with and without owners, explicit releases, region/stack aliasing, monotonic handles and one-cell-below-limit failures.
- Exercise nested callbacks and host-held results, parked tasks, channels, timers, guards, cancellation, reentrant/failed host operations, trap and forced daemon-worker shutdown, and sparse JIT frame recovery. Cross-check interpreter, JIT, SDK embedding and direct/daemon flows. Run ASan, UBSan and TSan on supported hosts; do not treat tests of only the reclaimer as coverage of tracing.
- Record input hashes and outcomes for paired, interleaved Release runs with CPU affinity and no concurrent builds. Use warmed in-process samples and cold launch independently. Report p50/p95/p99/max pause, total marking/sweep time, warm throughput, cold elapsed time, peak RSS and GC CPU on allocation churn, retained/incrementally mutated graphs, small-program control, text and request-driven workloads. Require a repeatable latency benefit without a material throughput, memory or cold-start regression before graduating the experimental policy.
