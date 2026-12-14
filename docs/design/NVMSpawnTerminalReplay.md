# Exact ResidentScope Spawn/terminal replay qualification

This is the acceptance contract for the internal one-child VM hook.
The SDK fixture runs in `nvm-resident-vm-spawn-replay` with no public
scheduler or recording flag. The wider receipt-table tests remain
independent; no generalized ResidentScope replay mode is enabled.

## Supported image

Compile `tests/concurrency/resident-scope/spawn-terminal-replay.nra` with both
SDK optimizer settings, without rewriting the resulting NVR. Use no host bindings and no provider or effect
registry. The root performs one ordinary Spawn and an uncancellable plain
Join. Its child returns a signed int32 loop result: 34,441 with no arguments
and 47,563 with one synthetic argument. These are independent calculations
for seeds 5 and 7: start with the seed and repeat `total = 3 * total + i`
for `i = 0..7`. Bind exact NVR bytes and exact argument values, scheduler
quantum, admitted frame/heap/task/step budgets, runtime/protocol version and
policy in each manifest. Physical worker identity and the selected topology
are diagnostics, never replay input. Use reference authority and one actual ResidentScope worker, Tier 0,
JIT off, a quantum of one, two live VM tasks including task zero,
100,000 steps, and the default frame/heap limits. No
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


## Mandatory attachment checks

- **Decide before publishing task zero.** Check the exact manifest and the
  bounded issue/terminal grammar using an owned `AdmittedArchive` without
  a VM or strict coordinator. Then bind that capsule once to the fresh
  actual coordinator incarnation. Do not derive the binding from archive
  data or re-read a caller-owned byte buffer afterward. Refuse missing or
  extra rows, invalid scope ownership, missing children, parent terminals
  before their still-live child, and failed outcomes before attachment.
- **Use explicit authority capabilities.** `LiveIssue` describes checked
  canonical ownership; its booleans are not a capability or a substitute
  for the ordinary NVR checks. Establish current language task and live
  top scope ownership, exact reserved next ID, bounded slots equivalent
  to normal admission (the VM budget includes task zero while the table
  counts children), actual transfer validation, and prepared task/queue
  storage. Bind the ticket returned by the current strict submission,
  never a cached or caller-supplied substitute. Do not expose a path
  that can publish irrevocable queue state and then discover archive
  capacity or a receipt mismatch.
- **Keep the worker return borrow closed.** The terminal hook runs only
  after the worker has handed its original frame and roots back, while
  the canonical owner still holds the exact live strict claim. A mutex
  snapshot from `owns_claim` alone does not prove the task is in the
  right VM state; no parking, yield, new worker claim, concurrent
  collection/capacity transition, or callback may intervene. Validate
  before removing frame charge, releasing regions, retiring the
  native claim, writing the child result or waking a Join. A truthful
  successful native retirement plus the real VM commit is required
  before publishing the terminal record. Archive data cannot supply
  the missing result or authority.
- **Keep the identity promise narrow.** The present issue row describes
  site, target, argument shape, joinability, parent/scope/child and tick;
  it does not carry argument values. For the first fixed fixture,
  validate the actual scalar operand (5 or 7) against its exact bound
  input and verify the target returns the sanctioned signed int32.
  For broader use, version and bind typed operands where independent
  execution or effects can change them; a fixture checksum or metadata
  equality is not that proof. The same image/profile manifest must
  include the effective resource limits and execution guarantees.
  It is a compatibility check, not cryptographic signature verification
  or permission to run an untrusted effect.
- **Keep unrepresented paths closed.** First admit only the isolated,
  host-free Tier-0 fixture and known scheduler/return operations. No
  unrecorded host/clock/device effects, replayed foreign operations,
  alternate chooser, prepared Spawn, or GC authority/worker diagnostics.
  Operating-system thread counts and coordinator incarnations remain
  out of the trace. Seal only after the verified normal VM root outcome
  and complete canonical/strict lifetime drainage, with no held
  uncommitted terminal credit. Stop or abandon on any trap, lost
  claim, failed bounded preparation or unsupported operation.


## Current internal implementation boundary

The fixture compiler lowers Spawn's scalar argument to a transferable
one-field invocation envelope. The hook reads the initialized signed-i32
field under the returned heap authority and checks the seed before preparing
the logical issue; it does not serialize a managed handle. Canonical Spawn
first stages its map node, frame, scope vector and runnable queue. The
receipt table reserves its issue and terminal before the strict child
ticket is accepted. The new exact strict ticket, not an observer, publishes
the record after both queues and the returned task handle are committed.

At the outer-child Return, the hook checks the original strict claim,
restored frame packet, live joining root, returned i32 and staged root wake
before removing any frame storage. Normal native retirement and canonical
Join wake consume the staged result; only then is the terminal published.
The actual VM exposes a copied rejection cut with both scheduler task and
queue identities, scope count, native issue/retirement/wake counts, frame
and heap accounting, pending Join slot and its value, plus logical ticks.
The test compares those values before and after refusal. An injected
pre-submit grant refusal and abort after terminal preparation are diagnostic
scenarios, not simulations of OS thread creation failure.

The embedding owns immutable NVR and explicitly binds the argument form
and fixed profile to the internal protocol manifest. Replay's owned capsule
is checked before an Execution or strict coordinator exists. Physical
incarnations intentionally differ between capture and replay. The independent
reference mode and the existing v1–4 archive remain unchanged.

### Two issued siblings, one strict worker

The next internal profile admits exactly two ordinary root-owned,
joinable siblings in one scope, with one ordinary Join per child. It
still uses strict W1 Tier-0 at quantum 1, without native providers,
channels, capture of general scheduler operations, or a public option.
It has a separate manifest and phase from the one-child archive.
The manifest includes the owned NVR bytes, fixed execution limits and
length-delimited argument bytes. A Spawn row records the actual i32
bits inside the verified compiler envelope, along with the exact
site, target, scope and next task identity. It never records a managed
handle or a process-local worker generation.

Each Spawn reserves its own terminal credit, regardless of when the
other task completes. A typed terminal checks the retained logical
receipt and the coordinator's exact current physical claim before the
frame, result, live-child count or queues change. If root is parked on
the other child, the returning sibling saves only its canonical result.
It cannot wake the root, consume the other child's receipt, or change
that other Join. The normal immediate Join later reads the retained
result. If it completes root's exact parked Join, its wake queue is
staged before the terminal and published through the normal Join path.

A wrong archive row aborts at its own pre-effect cut; previous, valid
transitions are not undone. Tests compare actual task and runnable
identities, frame counts, subscribed parent wait/result, sibling
results, strict counts and owner, scope counts and steps at that cut.
Whole and sliced paths must preserve the same archive and outcomes.
The profiles do not provide cross-worker-count replay, W2 admission,
external effect virtualization, public trace v5, or general M6 coverage.

### Private two-worker capture / one-worker replay prerequisite

The close cohort owns one unbuffered signed-i32 channel and exactly two ordinary
siblings in a root scope. Each sibling waits on the same channel; the root
closes it, both wake in FIFO order, run numeric workloads and return results
through ordinary Joins. Explicit capture uses the two-native-worker channel
scheduler. Replay starts a fresh actual one-worker channel scheduler and
reexecutes the same canonical FIFO semantics. No physical worker identity or
native capability is an archive input. Hosts, clocks, sends, buffering, select,
cancellation, arbitrary tied wakes and alternate scheduling are excluded.
A compiled receiver's unused value branch may contain Take, but executing it
fails at the checked boundary.

The separately bound protocol puts each Spawn and its held terminal credit,
channel open, two parks and atomic close+two wakes into one bounded journal.
Each invocation's scalar operand is bound by value; its compiler-generated
receiver wrapper must reference the one actual open channel. Root Joins retain
canonical semantics under the one-Join-per-sibling gate. Logical ABI, image,
quantum and limits are bound; full FIFO lifetime grammar is admitted before
creating workers.

Before a channel operation can change the decoded assignments, cursor, closed
state or wait queues, the authority reserves and validates all its rows,
including the complete close suffix. It checks the exact native waits and
stages the runnable tail before exposing either wake. Workers only evaluate
scalars; original frame loans return before authority channel effects.
Incomplete or inconsistent capture is never sealed, and neither is a run
without actual two-worker overlapping graph retirement. This is not public
v5, general multicore replay, or M6 qualification.
