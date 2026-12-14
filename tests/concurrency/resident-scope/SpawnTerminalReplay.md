# Exact ResidentScope Spawn/terminal replay qualification

This is the acceptance plan for a future VM hook, not a test of an enabled
replay mode. The independent receipt table has executable tests now.

## Supported image

Compile `spawn-terminal-replay.nra` with both SDK optimizer settings, without
rewriting the resulting NVR. Use no host bindings and no provider or effect
registry. The root performs one ordinary Spawn and an uncancellable plain
Join. Its child returns a signed int32 loop result: 34,441 with no arguments
and 47,563 with one synthetic argument. These are independent calculations
for seeds 5 and 7: start with the seed and repeat `total = 3 * total + i`
for `i = 0..7`. Bind exact NVR bytes and exact argument values, scheduler
quantum, admitted frame/heap/task/step budgets, runtime/protocol version and
policy in each manifest. Physical worker identity and the selected topology
are diagnostics, never replay input. Start with reference authority and one
actual ResidentScope worker, Tier 0, JIT off and a quantum of one. No
prepared-Spawn proof, provider, native stores or H1/GC proof combinations.

## Required VM cuts

| Operation | Authoritative candidate | Before any of these mutations |
|---|---|---|
| Ordinary Spawn | Current parent, top owned scope, next logical child ID, logical tick, NVR function/block and target, checked arity and joinability; ordinary transfer/capacity/frame/heap checks have succeeded | Incrementing the child ID, inserting the task or publishing either runnable queue, changing the scope's live-child count, returning the task handle |
| Final child return | Exact issue receipt, same logical child and scope, actual numeric return bits, logical tick, and its actual live strict claim | Releasing frame charge or regions, popping the last child frame, finishing the strict claim, publishing child completion or waking the joining parent |

Check the terminal at the outer-child path in `return_from_frame` after
ordinary legality checks, not at the later `finish_task` entry: the latter
has already popped the child's final frame. Guest computations and charges
prior to the candidate are not retroactively rolled back. Hold enough
credit for both records at Spawn preparation and stage any potentially
allocating authority publication before commit. If the canonical transition
and its strict mirror cannot both publish, no complete archive is allowed.
A post-publication `TaskObserver` cannot stand in for either cut.

## Required results

1. For each SDK mode and input variant, capture one real VM Spawn and exact
   child terminal, close only at the normal VM root result, and verify both
   records against the compiled site and independent integer result. Require
   real ResidentScope counters for a submitted child, resident numeric
   graph work, a parked and woken Join, clean worker stop and no provider
   interaction. Compiler versions can lay out different NVR sites; those
   archives are version-bound, not interchangeable.
2. Reexecute each captured archive in a fresh worker/coordinator incarnation.
   Replay the same VM Spawn and one terminal, require matching scope/order,
   correct join result and one genuine resident worker. Compare separately
   to the workerless reference result where supported. Never reuse physical
   task/claim generations from the original run.
3. Reseal a valid-shaped archive with wrong child ID, parent/scope, site,
   target or joinability, and independently omit the issue or its expected
   terminal. Confirm refusal before publishing either runnable queue.
   Actual precommit inspection must compare next child ID, live-child count,
   canonical task registry and native issued slot count (not just the exit
   code). Give the recording exactly zero or one available record,
   and check the same unchanged state with no complete archive.
4. Keep structurally valid issue records and change the typed result,
   terminal tick or live owner/tenure. Confirm refusal before frame cleanup,
   strict terminal, result publication or Join wake. Inspect the actual
   current child remains owned, final frame/charge/regions are intact at the
   cut, and the parent is still parked on its original Join registration.
   Preserve previous legitimately accepted operations. Reject stale,
   duplicate or reordered terminal events instead of reconstructing them
   from a generic observer.
5. Abandon after the actual Spawn, abandon after terminal preparation but
   before canonical publication, and inject native-phase refusal after
   the precheck. None may export a complete archive. A fresh run can reissue
   work using a different strict incarnation; an old task/lease cannot
   complete it or change its result. Run unchanged legacy and admission
   checks separately.

If the canonical prepublication phase does not expose the live state above,
add a copied read-only diagnostic for it before claiming these negative
checks. Do not infer unchanged state merely from a trap or an incomplete
trace. This qualifies only one scoped Spawn/terminal pair, not other wait
types, arbitrary effects, general parallel replay or a public v5 archive.
