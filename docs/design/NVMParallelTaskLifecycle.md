# NVM parallel task lifecycle

**M1 design and bounded model, not an enabled execution mode.** The
[language contract](../lang/Concurrency.md) governs observable behavior.
Keep the reference scheduler for conformance, schedule exploration and legacy
replay. Its runnable FIFO is not a program guarantee; FIFO among eligible
registered waiters on one object **is**. No new syntax or isolation exemption
is required by this protocol. The plain join token is wired into the reference
machine; it consumes a child completion once and installs the result before
enqueue, at the original root and Wake boundary. This is not a parallel
handoff: the reference owner can still write suspended frames. It does not
change select joins or any provider. The token is a short-lived typed view
of the existing wait fields, not additional per-task storage.

## Boundary in the reference implementation

In [machine.cpp](../../src/nvm/machine.cpp), `Scheduler::current`, `polls`,
`deciding`, and the active `frames_` represent one executing task. `park`
moves that stack to the task, and scheduling moves the selected stack back.
`complete_parked` and `commit_select` can write a continuation directly.
`cancel_wait` distinguishes a cancelled operation from a request to cancel
host work. `finish_task` publishes a result needed after frame release.
None of this gives a second thread permission to enter the same execution.

The first integration boundary is **wait registration through result delivery**:
route a single kind of wait through a token and result slot, first on the
reference path in differential tests. Keep its chooser, ticks, scheduling
points, ordering, diagnostics and recorded results unchanged. Do not have a
reactor call `make_runnable` or mutate the active frame. Before parallel use,
convert *all* wake sites (including scope drain, joins, guard handoff, timers,
started requests and host completions) and cover all root locations. A mixed
direct-write and token path could deliver one operation twice.

## Reference continuation inventory

The reference machine publishes a suspended task's stack through
`TaskContinuation::publish_from` and restores it through `restore_to`.
These are the future synchronization seams for frame ownership, not parallel
synchronization themselves. They use the existing frame arena move and clear
operations, with no extra per-task fields. Root scanning and diagnostics
read the suspended stack through the same continuation. Serial delivery can
still write a parked continuation; a parallel notifier must use a separately
rooted result slot and never borrow a worker's frame buffers.

| Existing state | Ownership now | Before parallel dispatch |
| --- | --- | --- |
| Frame headers, slots, initialization flags, return destinations, regions, call budgets | The active machine leases the current task's stack; its continuation owns the suspended stack | Publish register/temporary roots at safepoints; synchronize the lease transfer |
| In-flight class-hook events | Active frames; existing move/clear behavior is unchanged | Audit eligibility and hook lifetime across every migration boundary; do not assume the frame move transfers hook events |
| Scope stack, select cursor, wait key/slot, stashed result, deferred fault, overlapping provider state | Individual task record | Commit once under transition protection and keep each pending value rooted |
| Current task, quantum count, active block and tier inputs/outputs, assignment/argument scratch | One reference scheduler turn or the machine that executes it | Make these lease/worker-local before admitting simultaneous turns; publish roots before any scratch can be reused |
| Non-overlapping pending response and current request sequence | Shared reference machine | Split per-task reply state from run-wide request identity assignment |
| Run budgets, deadlines, task and waiter registries, recording cursor, verified image and metadata | Run | Keep identity, cancellation and resource commits synchronized; audit tier caches separately |

## State and authority

- The run owns verified images, scope and task registries, object queues,
  budgets, replay coordination and root registration. A worker owns scratch,
  local queues, temporary credits and the currently claimed execution context.
  A task owns its continuations, poll and select counters, cancellation context,
  scope, operation identity, result and any suspended roots. Migration must
  leave no borrowed reference in worker scratch.
- A wait key is `(run incarnation, task slot, task generation, operation epoch)`.
  Arms share that key and carry distinct arm indices. Never reuse an epoch
  within a task; retire exhausted slots rather than wrap. Late notifications
  contain values, not raw pointers. Resolve a key under registry protection,
  pin the record, then revalidate under the transition lock. Logical trace and
  public identities are separate from physical slots, queues and worker IDs.
- A queue ticket owns a strong reference. Exactly one worker may exchange
  the ticket for an execution lease. A pending result is rooted and immutable
  until consumed once by the owner. Wait reason (channel, joining, host, etc.)
  is metadata, not a separate ownership state.

Each row commits under the synchronization policy below. Unlock publishes
prior writes; the next lock acquisition observes them. A parked operation can
have one winning outcome, not separate ready, cancellation and timeout wakes.

| Transition | Actor and linearization point | Ownership, queue and cancellation |
| --- | --- | --- |
| Created → Runnable | Spawner publishes initialized task after resource and scope admission | One ticket, no worker. An inherited cancellation does not suppress first entry. |
| Runnable → Running | Dispatcher or thief removes the sole ticket and installs its lease | One worker, no ticket. Acquire published frames and consume any pending result before application execution. |
| Running → Runnable | Owner saves roots and continuation at an eligible turn boundary and exchanges lease for a ticket | No owner after publication. Never preempt in the middle of a language operation. |
| Running → Parking | Owner checks readiness and registers all waits as one transaction | Retain lease, no ticket. Observe pre-existing cancellation according to operation semantics. A ready operation can commit without parking. |
| Parking → Parking with permit | Winning notifier commits result and retires competing registrations | Owner still holds lease; no enqueue and no write to its frames. Later notifiers lose. |
| Parking → Running | Owner consumes an early permit or resumes the continuation at the scheduling boundary | Same lease, no ticket. Charge the logical scheduling point even if no physical switch occurs. |
| Parking → Parked | Owner publishes suspended roots and releases lease only if still unresolved | No worker or ticket. Recheck permit in the same transaction as release. |
| Parked → Runnable | Winning notifier commits result and inserts the reserved ticket | No owner. Route via local or bounded injection queue; signal an idle worker. |
| Running → Completed | Owner commits terminal result after required structured cleanup, relinquishing lease | No ticket or further wake. Notify joiners and scope via their own wait keys; retain the result until released. |
| Completed → Retired | Registry closes lookup, drains pins and detaches the record | No owner, ticket, live waiter, join/result consumer, provider, GC, trace or diagnostic reference. Only then destroy storage. |

An ordinary cancellation request publishes a signal, not a terminal state.
A running task observes it cooperatively. A channel or timer may resume **to
report cancellation**; a completed task cannot resume. Preserve already
committed writes and partial byte counts. A plain join and scope drain cannot
be cancelled. A started request may be asked to cancel, but its wait drains
the actual response; logical cancellation does not release the provider's
buffers or terminate OS work. A held application guard retains its documented
ownership rules across task suspension; it is never an internal scheduler lock.

## Synchronization and linearization

Use a conservative, auditable first implementation. Pin stable records and
reserve bounded commit storage (including the future wake ticket and lossless
trace space) before entering a transition. If preparation fails, release
reservations without changing application state. Replay eligibility is checked
outside the lock set; revalidate the event cursor inside, retrying outside on
a mismatch. Never wait for a predecessor while occupying a worker.

1. Acquire the run transition mutex. It protects registry linkage, wait
   outcomes, cancellation publication, commit accounting, and the observable
   event cursor. It does **not** serialize isolated application computation.
2. If separate object locks are needed, acquire the deduplicated affected set
   in stable run-local object order. Include the other arms of any affected
   parked select. Discover the set under transition protection; if reserved
   scratch is insufficient, drop locks and retry with bounded additional
   storage. Never acquire a lower-ranked object from a higher-ranked one.
3. Acquire affected run queues in stable queue order, including injection.
   Claim, steal, enqueue and requeue use this same order; a speculative queue
   peek is not a lease. Never enter the run mutex from a held queue lock.
4. Publish the transition and corresponding record under that exclusion;
   the commit sequence is assigned **at** the mutation, not before competing
   for it. Release in reverse order. Notify workers, free detached payloads,
   run diagnostics and flush traces outside the locks.

No application execution, foreign callback, I/O, unbounded allocation,
worker sleep, blocking trace flush or incompatible collection rendezvous
inside this lock set. Use bounded batches for fan-out: publish close or scope
cancellation first, preserve waiter order and make later operations observe
that publication even before cleanup drains. Pins that can be acquired
outside the run lock require a separate reviewed reclamation protocol.

For a buffered channel the commit is insertion or removal. For rendezvous it
is the paired sender/receiver outcome and transfer, never one side alone.
Close publishes the closed state. Registration appends after checking the
predicate; withdrawal invalidates the key while preserving other eligible
waiters. No arrival may skip an earlier eligible registration. A select
evaluates operands once in source order, retains per-task rotation and checks
ready arms before default before cancellation. Preserve timer arming on
default. Duplicate objects share a lock but not an arm index; do not match a
select with itself. Commit one winner and invalidate all losing registrations
before exposing effects. A join or started-request arm is not a cancellable
channel arm. For a host operation, route the actual completion through the
same transition, respecting provider affinity and recorded effect ordering.

The lock chain must establish the visibility edges in §5.4, including spawn,
join, channel transfer, close, cancellation and protected state. Preserve
public atomic ordering; do not infer weaker semantics from carrier migration.
An H1 collection must observe each live root throughout handoff: register the
destination before releasing the source, include pending result slots and
provider-owned roots, and acknowledge safepoints only in a published state.
No collector may wait for a worker while holding a lock it needs to publish.

## Liveness and bounded execution

An idle worker arms a sticky notification **before** its final queue check.
Under the publication protocol a producer either publishes before that check
or deposits a permit for an armed worker. A wait consumes a permit atomically
or sleeps until one arrives; always recheck work after waking, including
spurious wakes and steals. Wake one eligible worker per new unit of parallel
demand, not every idle worker. Service global and older work after bounded
local turns; bound steal attempts and park on exhaustion. Use one concurrency
budget for nested parallel operations; a waiting parent must release capacity
for its children.

Progress assumes eventual worker service, cooperative boundaries, and an
eventual resolution for waits that require external input. Idle workers alone
are not a deadlock witness. Report internal wait cycles separately from
pending providers, timers, budget starvation and replay dependencies.

## Detached channel core

[ParallelChannel](../../src/nvm/parallel_channel.hpp) is an experimental
single-channel synchronization core. It is not called by the machine.
Its constructor allocates a fixed-size buffer and a fixed number of waiter
records; it never allocates from an operation under its mutex. The buffer is
FIFO; registered waits are served by non-reused registration sequence, not
physical slot order. The initial implementation scans at most the configured
wait bound rather than claiming a queue complexity or throughput target.

The mutex serializes each linearization point:

- An immediate send commits by inserting into the buffer or storing its
  value and success in the oldest receiver's outcome. A receive commits by
  popping the oldest buffered value (refilling from the oldest pending sender
  in the same transaction when possible), or by committing with the oldest
  pending sender when the buffer is empty.
- Registration claims a free record only after checking readiness and the
  caller's cancellation indication. Nonblocking operations never register.
  Waiter-limit or sequence exhaustion fails admission without a partial
  registration. An unconsumed outcome remains charged to the waiter budget.
- Cancellation changes only a matching pending record. Close disables
  sends, commits closed outcomes for pending waits and leaves buffered
  records alone. Close cannot undo any committed send or receive. A closed
  channel drains its buffer before reporting closure to receives.
- An outcome is taken once by (channel incarnation, registration sequence).
  Taking a pending record does not consume it; taking a completed record
  clears it. Physical record reuse cannot make a duplicate ticket valid.

Values are detached scalars only. No VM handle, transfer graph, hidden root,
callback or worker is stored. The core neither schedules a wake nor blocks
a worker on a channel condition. Plain matched operations return a peer
ticket; close has bounded fan-out but no notification hook. Callers must
arrange eventual result consumption and destroy the channel only when no
call can still reach it. They must provide lifetime-unique incarnations for
the completion routing domain. Before NVM integration, coordinate scope
cancellation with registration, reserve ticket and trace capacity before
commit under the run transition lock, use a rooted result representation,
and translate readiness to generation-validated scheduler wakeups outside
the channel lock. Multi-object select needs an outer commit protocol; the
standalone methods cannot atomically select across multiple channel locks.

The standalone [channel tests](../../tests/model/parallel_channel.cpp) can
be compiled with `c++ -std=c++20 -O2 -pthread -Isrc tests/model/parallel_channel.cpp`.
They enumerate all orders of close, cancellation and a competing transfer
for sender/receiver waits at capacity zero and one, and run those races
with real threads. These checks are bounded and do not verify actual task
routing, replay, system shutdown, memory ordering outside the channel
mutex, or managed object lifetime.

### Reference select registration

The reference scheduler now tags parked channel, timer and started-request
select registrations with the task's pre-commit select count. A commit
retires all arms for that owner and generation, without disturbing other
waiters. A queue entry must still name a selecting task, the current
generation and a valid arm before a receive/send moves a value or a wake is
applied. An old provider answer can still become available in its request
record, but it does not write into an unrelated continuation. Immediate
selects keep their existing readiness scans and outcome order.

The reference VM remains serial; it has no concurrent timer, provider or
channel notifier. This refactor adds no task fields, does not change the
logical resource limits, and does not make the existing wait containers
thread-safe. A parallel implementation still needs admission/reservation
before publishing registrations, race-safe task and root publication, and
one transaction spanning all affected objects.

### Detached multi-object select

[ParallelSelect](../../src/nvm/parallel_select.hpp) uses a single transition
mutex for its private channel and virtual timer domain. Plain operations
use one arm. There are no separately accessible object locks or sequential
commits to already-mutated channels. This is a separate experimental
shared-domain layer, not a wrapper around independent try-send/receive calls.
It reserves waiter slots and per-slot arm arrays at construction. It
validates all arms and checks capacity before publishing a new registration.
Each parked select has a domain-incarnation/sequence key and a single
outcome; completing that record makes all its arms ineligible at once.

- Immediate checks consider arms in rotation order, then default, then
  cancellation. Closed is ready, and a buffered receive drains data before
  reporting closed. Preparation is read-only. Only the selected arm changes
  a buffer or commits with its peer. A rendezvous or refill commits both
  participating operations under the domain mutex.
- Parked waiters are chosen by registration order; duplicate references do
  not allocate or acquire duplicate locks, but retain source-arm positions.
  Ties within a parked select use source order. A select cannot rendezvous
  with itself. Close processes senders before receivers, following the
  reference to preserve the outcome of duplicate mixed arms.
- Registration and default arm eligible timers, as in the reference
  language. The domain neither reads a clock nor invokes a provider. A
  supplied virtual fire commits only on an armed, not-yet-fired timer.
  A fired timer remains ready. Cancel, timer fire, close and matching
  compete for the same registration, never for independent arm outcomes.
- A replay caller may gate commitment outside the mutex and pass an expected
  immediate arm, status and scalar value. A mismatch reports divergence
  without consuming any data, arming any timer or settling any peer. A
  matching expectation does not make an unready arm legal. Provider
  virtualization, trace reservation and asynchronous wake sequencing
  remain the outer runtime's responsibility.

The domain is bounded and deliberately conservative: FIFO lookup scans
reserved waiter records and fan-out currently repeats that bounded scan.
Before integration, supply bounded wake routing for close/timer fan-out,
connect scope cancellation to atomic wait publication, and test replay
dependency revalidation under the run transition mutex. Do not pass VM
handles through scalar payloads. Join and host-provider arms are not
implemented here; their noncancellable semantics must not be inferred from
the channel/timer kernel.

Build the standalone [select tests](../../tests/model/parallel_select.cpp)
using `c++ -std=c++20 -O2 -pthread -Isrc tests/model/parallel_select.cpp`.
They include every order of a competing send, timer fire, close and cancel,
plus actual threaded races, duplicate arms, buffered refill, and invalid or
divergent replay decisions.

## Experimental scalar continuation lookahead

An internal Tier 0/native-only opt-in evaluates **bounded scalar slices
for two ordinary runnable tasks** behind a two-worker start barrier.
It is a limited NVM integration, not a parallel scheduler mode. The
reference dispatcher is still the sole owner of real task continuations,
shared state, step charging, cancellation, trace and provider effects.
No CLI switch or default mode is added.

The dispatcher copies only the scalar slots and initialization bits from a
ready task's top frame into a private scalar frame. Before dispatch it
verifies up to four NVR blocks and resolves immutable inputs, selectors,
and scalar assignments into a bounded profile. A scalar branch can advance
only to another included block, and each block is visited at most once.
Polls, traps, host effects, managed state, calls and scheduler exits are
never crossed by the copied
cursor. A worker receives neither a VM frame pointer nor an execution,
managed handle, callback or provider. It evaluates the approved graphs,
updates its scalar slots as simultaneous assignments, and advances its
private cursor. It returns the evaluated prefix, including the input/output
wires for each block and any graph failure. Workers arrive before either
starts graph evaluation. A bounded per-run `ParallelWorkers` coordinator
owns two native workers and two ticket slots, separate from `Parallel.map`.
The reference authority waits for both leases to be returned.

The authority consumes each result at most once, and only at the captured
task's actual reference dispatch tick. It checks depth, function, block
and input bits against the normally prepared step. Standard step charging
and call budgets run before this check. For a non-poll scalar continuation,
the worker returns the chosen exit, next block, simultaneous writes and
the pre-state of assignment-only slot reads. The reference owner validates
that scalar read set and the proposed exit/target before installing the
delta directly. Thus the worker can prepare a complete pure transition
without the authority evaluating its exit again. Polls, traps and any
unapproved transition still take the ordinary path. If a boundary or
mismatched state interrupts the slice, the unused suffix is dropped
without changing the runtime or an external effect. A deliberate bad
resume proposal in the test exercises rejection and ordinary fallback.

The experiment caps each run at eight two-worker batches and 64 capture
attempts with up to eight candidate queue entries per scan. Each scalar
frame has at most 128 slots, and each worker evaluates at most four blocks
per batch, further bounded by its remaining call allowance and a share of
the run's remaining step budget. Each graph is limited to 1,024 input/output
lanes, 4,096 nodes and 16,384 edges. This bounds speculative kernel work
to 1,048,576 edge visits per run and roughly 320 KiB
of wire buffers per batch, excluding bounded descriptors, private scalar
slots, the two native worker stacks and launch overhead. The coordinator admits only the current batch, and neither
worker can outlive the execution. Shutdown closes admission, releases any
startup/batch gates, and joins the workers at the terminal boundary or when
a caller abandons the execution after a slice. Failed partial startup joins
any created worker and disables lookahead for that run. Task cancellation
remains cooperative: the workers never observe or act on cancellation
themselves, and speculative calculations carry no effect into a cancelled
or trapped continuation. All native CPU and memory costs belong to the same
resource budget; this is not an application speedup claim.

### Queued scalar ownership experiment

An additional internal option admits detached scalar jobs to 1–8
persistent workers. The synchronized two-worker path remains the
fixed replay/evidence mode; the release default enables neither. The
reference authority stages a snapshot for another runnable task and runs
its real turn while the queue's workers evaluate snapshots. The runnable
queue is not reordered and no speculative ticket claims a real task.

Each queued packet occupies a bounded slot until its generation- and
incarnation-tagged worker ticket finishes. On actual dispatch the
authority binds a matching completed packet to the real task's tick, or
revokes the ticket and falls back without waiting if it is late, missing
or cancelled. Revocation prevents a result from installing anywhere,
but does not release a packet until its worker relinquishes ownership.
Finished/revoked packet storage can then be reused for another generation.
Already running workers touch only detached input and output storage.
Shutdown discards admission, wakes blocked workers and joins before
destroying any packet or image reference.

The queue is bounded by worker count; the run admits at most 32 queued
packets, each with the same four-block and graph limits. Up to 2,097,152
speculative edge visits therefore remain inside the execution's native
resource envelope. Test-only barriers can prove simultaneous in-flight
worker leases and force a late result to arrive after revocation. The
normal queued mode neither waits for a result nor guarantees one will be
usable. No native code addresses, managed roots, shared operation results
or real effects travel in these packets.

### Exclusive scalar continuation lease

A separate Tier 0 experiment uses a single worker lease instead of
lookahead. After the normal reference dispatch, the authority verifies
the current scalar frame and a bounded non-poll prefix. Before publishing
its detached packet, it places the real frame stack in caller-owned
escrow. The task remains logically running on the same dispatch tick but
the authority has no active frame to inspect, mutate, or reuse until a
generation-tagged terminal return. Even scalar task execution may have
caller frames holding managed references: these stay in escrow, never in
the worker's packet. No collection, callbacks, other task dispatches or
provider progress happen during this initial blocking handoff.

The lease reserves no more than four verified blocks, limited by the
currently available run/active-scope step budget, the current call's
remaining budget, and the caller's slice allowance. The worker alone
evaluates that scalar prefix. It stops before poll, host, managed or
scheduler operations and returns the evaluated prefix, including any
terminal failure witness. After reacquiring the frame, the authority
retires the actual executed steps with the normal step accounting and
publishes checked deltas or the original trap at its actual block.
Unspent credits are returned, not charged. A bounded failure path drains
or revokes the worker ticket before restoring the authoritative frame.
Each execution admits at most 16 such leases in this experiment.

The installed-SDK tests compare ordinary scoped task effects, budgets,
deadlines, traces, trap locations and one-step slices against the reference.
The worker executes selected private continuations, but this remains a
blocking serial authority: it does not establish same-heap worker
concurrency, independent poll delivery or a performance gain.

### Dual exclusive escrow

The separate dual mode leases the normally selected frame and at most one
other ordinary runnable frame. It moves **both real frame stacks** into
authority-owned escrow before publishing their scalar packets. The bounded
two-worker coordinator uses generation-tagged leases and a start barrier:
both workers acquire independent detached jobs before arithmetic begins.
No task frame, root, provider, observer or clock is accessible to either
worker. The dispatcher does not run other instructions or collect while
the native workers hold those leases.

When both tickets have returned, both frame stacks reattach to their
original owners. The already-dispatched task can retire its certified
results immediately. The peer's result waits under a single dual-escrow
generation, task identity, and originating reference tick. It does not
make the peer runnable, decide a scheduling position, or advance its frame.
Only its actual later reference dispatch can bind the proposal to a new
tick and retire steps, after fresh cancellation, step, frame/input and
slice checks. A trap in the primary task, invalidated input, cancellation
or a reduced available allowance discards or shortens the deferred
proposal; unused credits return to the authority. Both initial grants
together fit the then-current run allowance and neither exceeds its own
call allowance.

This is a bounded two-frame ownership experiment, not a general shared
heap scheduler. It validates legacy trace and external-effect ordering
without scheduling any independent collector, provider or third task
during the two-frame escrow.

## Executable check and limits

From the repository root:

```sh
python3 -B -m unittest discover -s tests/model -p test_parallel_task_lifecycle.py -v
```

The [finite model](../../tests/model/test_parallel_task_lifecycle.py) explores
one reused slot, two generations, two possible claimants, a channel/timer
wait followed by an uncancellable join, sticky cancellation and two delayed
pins. It checks stale and duplicate notifications at every reachable state.
Registration assumes neither arm was initially ready. The independent idle
model covers one worker and one injection before, during or after suspension.
Safety checks include ownership, ticket count, completion order and lifetime.
Liveness uses a least fixed point: every maximal path of state-changing edges
must reach retirement or a successful claim. Infinite retries without state
change and indefinitely absent child or provider responses are excluded.
Negative controls deliberately drop a permit, double-publish ownership and
retire a pinned record.

This checks abstract transitions, **not** C++ memory ordering, production
queue or provider code, multi-task FIFO, replay, collector correctness or
throughput. Before enabling parallel execution require implementation-level
interleaving and weak-memory tests, differential conformance at one and many
workers, sanitizer and pressure runs, cancellation and shutdown fault
injection, and cross-worker replay validation. This model alone closes no
production qualification gate.


### Independent authority turns during detached continuations

The internal Tier 0 overlap profile leaves the current task in the reference
interpreter. An internal width of two, four, or eight permits that many
*other* runnable tasks to enter generation-tagged escrow, with their actual
suspended frame chains removed from the scheduler's mutable continuation slots. The scalar evaluator owns only verified copies of
non-poll NVR blocks and scalar inputs. The authority registers and pins both
frame root packets before moving either frame and restores each actual frame
before retiring its packet. A worker never shares frames, mutable heap access,
provider operations, timers, or observable effect commitment with the authority.

Each slot is vacant, fenced by the authority with its roots pinned before
submission, or bound to a specific native worker ticket. Native completion is
not a VM wake-up and does not change application scheduling. The fixed authority
slot and native packet can both be reused after exact settlement even while
older continuations still have outstanding tickets. The original runnable
queue and chooser do not change. On the chosen task's
actual dispatch, the authority acquires that task's exact result ticket,
restores the original frame before recording Start or entering application work,
and validates its current cancellation, source cursor, inputs, remaining call
budget and legal step allowance before retirement. Other retained tasks cannot
commit out of order. Normal third-task work can proceed before this handback,
including ordinary serial collection over the published roots. The verifier
checkpoint can hold the configured workers inside detached jobs *after*
each has evaluated a real graph and lets the authority commit an unrelated
step while those leases remain live. It is correctness evidence, not a speed benchmark.

The probe caps each prefix at four steps and issues at most sixteen leases per
run. Reservations leave credit for the current interpreter step. If its hard
limit would consume those reservations, or a nested parallel-map operation
needs the same execution budget, the authority settles/revokes detached work
before continuing the reference operation. Shutdown joins before returning
outstanding frames and credits. A fixture covers identical reference scheduling,
output, task events, trap identity and byte-identical legacy recordings, plus
one-step suspension, hard budget revocation, partial worker startup, and cleanup
of two live suspended task frames at abandonment.

This remains a proof mode, not the production parallel scheduler. Selection,
polls, cancellation, exceptions, safepoints, scheduler-object operations and
external effects are still serialized by the reference authority. At its actual
reference dispatch a chosen task can wait for its detached ticket; no later task
can bypass it simply because another worker finished earlier.

### Native locality of a detached prefix

In the optional locality profile, a native worker may finish one verified
NVR graph and yield the remaining pure cursor to its local queue. It does
not allocate a new task or obtain new step credits. The coordinator keeps
the exact task/incarnation/generation/payload identity while issuing a new
execution tenure on each acquisition. A stale tenure cannot publish or
complete the job, even when the same native thread later reacquires it.

The mutex order is pool packet publication, then the native coordinator;
the worker queue releases its own lock before acquiring the packet lock.
Once the local requeue succeeds, the relinquishing worker never reads or
writes the detached job again. The next worker reconstructs its visited
blocks from the exact executed prefix, does not re-evaluate earlier graphs,
and publishes one terminal result. The same reference authority still holds
all managed roots and settles the original logical task at its unchanged
dispatch and budget boundary.

The verification option makes the first yielding owner wait for a peer to
take that exact local-queue ticket. It counts a verified steal only when
the peer actually runs a subsequent NVR graph. This wait is an opt-in test
witness and is released on shutdown; it is not the scheduling policy or a
performance claim. No interpreter poll, provider operation, or language
scheduler event is introduced by a native yield. The production reference
scheduler's default and the user-visible CLI remain unchanged.

The native coordinator chooses its ownership API when constructed. Legacy
task-runner instances still use their existing bare Task and park/wake path.
Resumable scalar pools use the strict Claim API exclusively. Only the
coordinator can mint a Claim; a stable Task
can identify a packet but cannot complete it, arm or notify a wait, or
enqueue local work using a bare worker index. Strict Claim operations are
likewise unavailable to legacy pools. A dedicated one-worker probe yields
a real NVR cursor to the same native worker, then tries the old tenure and
bare Task operations before resuming with the current tenure. Rejection does
not retire any steps or change trace bytes.

### Worker-prepared scalar channel rendezvous

The optional native Tier 0 channel profile can transfer a verified signed
32-bit send from a worker-owned scalar cursor to the reference authority.
The worker gets copied scalar inputs and the terminal operand encoding, not
a managed reference, channel identity, receiver identity, or ability to wake
a task. A standard-library wrapper may enter at a call poll: its preceding
empty graph is staged without the channel reference, and the authority
still executes the actual field read normally before the send.

Admission requires an open zero-capacity channel and an eligible FIFO
receiver. The authority-only permit records the channel identity, the head
task's parked-arrival tick and, for a select, its exact receiving arm and
registration generation. At the sender's real reference dispatch, the
authority revalidates that permit and the frame operand, then uses the
worker's scalar value in the existing authoritative rendezvous, including
the original dequeue, selected-arm commit, notifications and observer order.
No callback runs between permit validation and the ready FIFO dequeue.

A different FIFO head, cancelled participant, completed registration,
closed channel or changed frame does not use the saved permit. The
reference operation handles the current state; no stale registration may
consume a value or publish a wake. A scope or callback ceiling tightening
under in-flight leases revokes excess reservations before the next spend.
This is one authority-committed wake operation, not a parallel shared
channel implementation, new language mode, or performance claim.

### Worker-returned scalar child result and plain join

The opt-in Tier 0 plain-join profile lets a native worker evaluate the real
signed 32-bit scalar return graph of a child whose parent is already parked
in an ordinary join. The run-local receipt matches the child and parent
IDs, owning scope, parked-arrival tick, and the parent's destination slot.
Native work receives no task ID, suspended parent frame, heap reference or
right to wake another task.

Only the reference authority can install that scalar return at the child's
real dispatch. It rechecks the exact receipt and the current operand.
The ordinary return path still releases roots and stack storage, reports
Finish, consumes the parent's one-shot JoinWait, writes the result, and
makes the parent runnable. If the compiled child trampoline has a separate
return step, the authority alone retains the scalar receipt through that
step; it does not combine steps or cross a poll. The checked trampoline
only forwards the exact child's scalar return slot.

A stale receipt falls back before setting any result or wake state. A
cancelled native lease is also relinquished, but the plain join remains
uncancellable: the reference child may still finish and publish the legal
result. The native cursor reproduces no host call, guard transition, or
external effect. The test compares both the legacy recording and a bounded
typed lifecycle journal; the latter does not claim general v5 replay.

### Explicit authority ownership of channel turns

A reference scheduler effect borrows one explicit task ID, task record and
active frame stack together. Channel send, receive, close and ready select
arms use that borrowed actor for writes, observations and any publication
of the active stack into the task's parked continuation. The detached
scalar-send receipt acquires the same authority borrow only after native
handoff. Waiter discovery, result delivery and typed publication order do
not change.

The borrow is local to the serial effect and never goes to native workers,
across a host return, or into a queued wait. Selection still installs the
reference VM's single active frame stack; heap and scheduler objects are
still serial-authority only. This separates actor identity from one set of
interpreter effects without making the active stack safe for shared mutation.

### Actual checked private array read with authority suspended

The internal `WorkerHeapReadEvidence` diagnostic can transfer one actual
Tier-0 `ReadElement` dereference to a strict native worker. Only an already
selected ordinary child task with a verified identity input graph and an
exact private scalar W8 region array qualifies. The argument reads and
logical block charge still occur in the ordinary interpreter. All complete
live typed frame/region roots are published; the narrower inbound-alias
permit must cover the requested receiver. The actual frame stack and regions
move out of the authority. The strictly claimed worker resolves the receiver
and index in its own scratch from initialized frame slots or a verified
constant, then borrows the real Heap through the read gate. It cannot change
the frame cursor, root values or logical credits. No managed result or raw
Heap reference is returned. The thread drops the raw borrow and retires its
root publication; the authority restores the original stack and checks its
budget, cursor and operand identity before releasing escrow and writing the
scalar result. A bounds receipt or a declined profile follows the ordinary
interpreter trap path. For older NVR, any open hook stack moves with the
owning frames and is cleared in the relinquishing stack; an already open
hook is neither completed nor re-entered during the transfer.

This is a serialized one-operation custody transfer, capped at 32 eligibility
attempts per run, not a general worker interpreter or an optimization. It does
not overlap with authority GC, live timers, pending host requests or other
worker proofs. It has no CLI/default setting or trace format change. Actual
multi-reader and concurrent-collection integration still needs end-to-end
VM verification of the collector's other roots and legal poll/dispatch
ordering while a worker can hold the borrow.

### Paired managed readers (internal proof)

The separate paired-read diagnostic may pair the currently charged read
with an already-runnable child stopped exactly at another eligible
`ReadElement`. It examines at most four queued identities, requires
distinct proven private arrays, nonzero logical credit for the second task,
and publishes both complete root packets before either stack moves. Each
strict native claim owns a distinct real continuation and its own scratch.
The two-reader probe opens only once both workers hold their read-only Heap
leases at the same time. Mutations, another authority turn, collection,
provider calls, and timers are excluded until both threads return their
leases and both frame stacks are back in authority custody.

The first scalar returns to the already charged reference step. The second
is an uncommitted scalar receipt, not a completed task step, exception, or
new scheduling choice. It can survive only task-local `Continue` steps and
return at the immediately following authoritative choice, for the same task,
block, exact array operands, and collection epoch, after normal precharge.
Any intervening effect, different choice, limit trap, or mismatch invalidates
it. Unsupported or bounds outcomes continue through the canonical
interpreter. It never runs under scoped App host/budget policy. The overlap
probe proves two simultaneous real frame and Heap borrow owners, not
physical core utilization or service throughput.

The VM proof does not run collector and workers concurrently. The
standalone shared gate verifies that a collector waits for both borrows and
valid root acknowledgment; integrating that stop into real VM collection
still requires a complete, stable view of non-worker root sources and
verified legal safepoints. The paired demonstration does not authorize
arbitrary compiled blocks, shared writes, scheduler effects or provider calls
on workers, and changes no CLI or default.

### Stopped-world collection of the paired reader frames

The additional collection proof preflights the canonical non-worker root
set with both authority frame locations empty and their exact typed packets
registered. After the two live loads, both claimants release their raw Heap
borrows and wait for the same announced stop epoch. Both publish their
complete packets and acknowledge in the shared gate. The authority waits
for the world lease and runs the production mark/sweep with the two packets
and canonical other roots. The collector does not dereference or rescan
either transferred frame. This keeps ordinary parked frame and wait roots,
buffered channel edges, guarded values and all other canonical sources.

This diagnostic stop does not force early reclamation, weak/soft expiry, or
change the regular allocation-triggered threshold. It declines when a
preflight predicts reclamation, or when a soft cell or a GC journal could
make an extra collection observable. The sweep must leave the expected
survivors and both typed packets intact, increment the collection epoch
exactly once, and release the world before the authority restores the two
stacks. A post-stop secondary receipt uses the new epoch and otherwise
follows the same exact ordered chooser and normal precharge. This is a
bounded stopped-world proof with two readers, not a collector running
concurrently with mutators or a general authorization to collect mid-block.

### One exclusive private W8 store

A separate Tier-0 diagnostic can give the already chosen and charged
`WriteElement` operation to one fresh strict native claimant. The authority
must prove task-owned region membership and reject inbound or storage
aliases before registering the full frame roots and handing off the actual
stack. The claimant resolves the same initialized receiver, index and
scalar replacement in its own scratch. A one-shot authorization names the
exact queue generation, initial tenure, physical array type, handle, index
and replacement. It cannot move to a resumed claim, migrate, be requested
under a shared Heap lease, or be spent again under another borrow.

The mutation runs only under the unique Heap lease and only on an existing
exact 64-bit scalar region array with physically eight-byte elements. It
writes existing backing bytes without allocation, widening, layout or
handle changes, new reference edges, GC/log barriers, or application
callbacks. The authority performs no Heap access, collector request or
scheduler work while the worker owns the stack. A declined or out-of-bounds
operation has no effect and follows the ordinary checked interpreter.
After a successful write the authority restores the stack and advances
through the same opcode without repeating the store; an internal custody
failure is fatal to the diagnostic, not a retry of an irreversible effect.

This does not admit simultaneous managed mutators, a shared Heap writer,
allocation in a borrowed worker, or coexistence with paired read/collection,
native providers, task hooks, and the scoped App host budget. Future
independent writers need a separate per-region storage ownership protocol
and audited coordination for any shared allocator or tracer metadata. There
is no CLI setting, default change or throughput claim.

### Disjoint W8 stores (standalone ownership proof)

Two initial native claims can hold separate writable capabilities in a
standalone Heap test. Each names a distinct generation, exact typed region
array, scalar word and index. Before admission the authority checks that
neither target has a storage alias, both are already physically W8, and
their complete backing address ranges do not overlap. A claimant cannot
register the other writer's private array in its typed frame roots, migrate
the permit, or consume it more than once. The only mutable per-job metadata
is its own spent flag. Existing Heap lookup and array shape checks read
frozen metadata; the write itself is an in-place scalar byte copy with no
allocator, shape/widening, reference publication or shared counters.

Both writable leases can coexist under a shared **world fence**. This lock
only excludes the collector; disjoint physical storage and the generation-checked
strict tenure are the write-exclusion proof. A requested stop closes future
write admission permanently, allows already borrowed bounded stores to
finish, waits for both raw borrows to drop and both typed views to
acknowledge, then acquires the exclusive Heap lease. The test reads both
real mutated arrays and unchanged neighbors after that sweep. This is a
standalone ownership proof; it relies on the enclosing authority to keep
non-gate pointer/Heap operations out of the phase and to prove complete
frame roots and managed alias ownership.

The VM still admits only one actual native store at an already chosen and
precharged opcode. It must not speculatively mutate a not-yet-selected
sibling. Concurrent commit of independent VM stores requires a separately
proved scheduling/step-credit and trap/effect-order contract. There is no
new source syntax, default setting, or throughput claim.

### Precharged two-turn boundary: what still blocks a VM grant

A runtime grant cannot be derived from two runnable handles alone.
`State::decide` invokes the optional `ScheduleChooser` on the live tick and
queue **after** the preceding task parks; it can first deliver a cancel,
timer, or provider Poll event. It then resets the selected task's poll
count, restores its frames, and can close a waiting scope or materialize
a deferred fault. `State::poll` may leave the same task running when its
quantum has not expired (or when it is the only ready task). Calling a
stateful chooser twice in advance also changes when, or whether, the
second chooser invocation occurs. Consequently speculative pure read
receipts are not authority to mutate a second task.

The smallest reference-compatible candidate to implement next is a
specialized two-turn batch at the **pre-decision** boundary, with no current
frame and two already-started ordinary children at the head of the FIFO:

- Exclude a custom chooser, block/task observers, task dumps, replay
  publication callbacks, open hook/scope-budget interventions, host/timer
  work and cancellation, deferred faults, and close-on-wake. Freeze the
  exact ready prefix, task identities, frame cursor/initialization, and
  queue generation. An incompatible profile continues serially.
- Begin with quantum one. Verify a bounded, deterministic fragment in
  each actual frame: for example, one exact authorized private scalar
  store followed by a single unconditional `Continue` with `poll`.
  Nothing may fault, call, return, allocate, open refs, generate another
  scheduling event, or branch away from the terminal poll. Verify initialized
  slot and identity-lane operands, exact root ownership, real array bounds,
  and disjoint backing before the irrevocable decision. Do not weaken the
  reference interpreter's trap checks to make a block eligible.
- Reserve all logical steps against the caller's `advance_slice` allowance,
  cumulative ceiling, and both actual frame-local call budgets. Reserve
  non-allocating publication for queue/state/tick/log updates. Current
  `park` appends to a `std::deque`, `decide` may append to a schedule
  vector and invoke callbacks, and `prepare_step` may initialize profile
  and block-plan storage; these are not an allocation-free retirement
  contract. One option for a narrowly gated FIFO batch is to preflight
  all publication capacity, use a fixed two-turn receipt and rotate existing
  queue slots (no deque growth), then verify the exact A-dispatch,
  A-park, B-dispatch, B-park order. A bounded caller with room for only
  A must not see B mutate before returning.
- Resolve each actual frame through immutable descriptors and its own
  bounded scratch and root packet. The reference singleton
  `State::inputs_`, `outputs_`, `wires_`, assignment/argument buffers,
  `active_block_` pointers, and lazy graph/trace caches may not be loaned
  to two workers. Any generalized fragment plan must own or preinitialize
  those inputs without mutating reference planner state on a worker.
- Only after both current native loans are fully armed and every reservation
  is secured may the authority grant the pair. Before the grant, any
  refusal or shutdown abandons both without touching application bytes.
  After the grant there is no serial retry and no user-visible partial
  success. Each store uses fixed byte storage and cannot decline a normal
  check; loss of an already committed worker is an internal runtime failure.
  Retire the authority transitions and logical charges in A-then-B order.
  Keep everything else on the reference scheduler until independently
  qualified.

The standalone disjoint Heap gate now tests the irrevocable **backing
operation** boundary, not the earlier VM decision: both actual workers
validate and arm a write while holding their independent loans. Only their
creating authority may grant the pair, once, and only after both ready
publications. Two real writes follow a grant; two genuinely armed writes
leave both arrays unchanged on abort. Worker action after the grant needs
no allocator or additional scheduling operation. This does not yet prove a
VM queue retirement or reserve application instruction credits.

### Actual reference reservation diagnostic

The Tier-0 reservation diagnostic now inspects the live ready deque before a
decision and takes only its first two already-started, independently rooted
ordinary children. It verifies the exact W8 store and its direct,
unconditional empty-graph poll successor, resolves initialized scalar
operands, checks physical bounds and disjoint ranges, and excludes the
external effects and dynamic state described above. Each child must have
two remaining frame-call credits and both the cumulative budget and
caller's slice must offer all four steps. A per-run limit bounds the
admission attempts.

The four logical credits remain with the authority. Before publication,
the diagnostic reserves space for both schedule entries and initializes
profile counters as needed. The admitted store's graph only transports
the three checked operands; the empty poll has no operands. Neither
requires planner caches or dynamic scratch. Dispatch and park reuse the
reference state/tick/frame operations. Between the two, the current
turn holds its original deque head slot privately. Parking rotates that
slot to the tail instead of growing the deque. No collector, provider,
observer, chooser, or other task may intervene at that boundary.

The authority still performs each actual W8 write serially, after that
instruction's own charge. Every turn then charges and retires its
unconditional poll. The two turns preserve exact task order, ticks,
call budgets, profiles, and both resumed frame PCs. Allocation
interposition checks that the committed window performs no C++
allocation. Capacity failure or forced rollback leaves scheduling,
frame ownership, and logical credits unchanged. Ineligible code, an
alternate chooser, and a short slice still go through the ordinary
reference interpreter. The general deque and ordinary scheduling path
are unchanged.

### Opt-in dual native stores on reserved turns

The optional native proof attaches only to the prequalified reference
FIFO pair. The authority publishes both complete typed root packets
before detaching their actual continuations. Each strict initial native
claim resolves its exact frame and operands and arms one one-shot byte
store against its distinct physical W8 array. There is no heap lookup
beyond this bounded checked operation, and no widened storage, worker
allocator, GC, provider, or concurrent general NVR execution. The two
claims must be ready and still hold their loans before the authority
makes the four reserved credits irrevocable and authorizes the stores.

Both loans stay held until both stores have completed. After both
workers settle, the authority restores the original frames, releases the
root packets, and retires the exact two turns in reference order. It
does not issue a redundant authority write. No application effect or
observer may run between authorization and retirement. Scope, deadline,
host, callback, custom scheduling, collector, shortage, and unproven
frame/operand conditions remain excluded. The ordinary reference mode
and its defaults are unchanged.

In the injected withdrawal case, both real loans first arm, then the
first owner's loan is dropped while the second remains held. The grant
must fail, the current destination and neighboring words in both arrays
must be unchanged, and the original four credits and turns must be
available to the reference fallback. Losing a worker or any required
invariant after a successful grant is fatal instead of a serial retry.
The test checks outputs, timeline, task/function accounting, legacy
trace bytes and cross-replay, zero and high words, and both surrounding
words under an allocation fence covering authority and workers.
This is a deliberately bounded write-and-poll profile, not general
parallel mutation, general scheduling, concurrent collection, or a
speedup claim.

The opt-in proof uses two resident operating-system threads per
execution and a single generation-tagged mailbox. Both must start and
park before a wave may enter. Every payload remains pinned until the
matching native receipts drain and both workers wait again. Old wave
completions cannot acknowledge a newer mailbox, and a resident's real
previous strict claim cannot manipulate the new wave's task ownership.
A failed second worker start joins the first without issuing a wave.
Normal completion, traps, and dropping the execution join both idle
residents. The pool owns neither application scheduling policy nor
general NVR execution, and does not broaden the admitted store profile.

### Opt-in resident scalar fragments

A separate diagnostic profile grants consecutive reference FIFO turns
at quantum one for a narrow pure fragment: two or three verified
Tier-0 scalar graph blocks with unconditional, nonpolling continuations,
followed by an empty ordinary poll. No store, read, host operation,
call, branch, shared transition, or managed input/destination belongs to
these fragments. Both complete real frames are root-escrowed before
moving. Each native worker copies only admitted initialized integer and
Boolean slots into bounded scratch and evaluates its own dependent NVR
graphs. A rendezvous after the first actual graph demonstrates overlap
between the two worker-owned continuations. The workers neither write a
live frame nor read or mutate the shared heap.

The authority reserves the exact step count across both turns, including
both polls and both frame call budgets, before issuing work. Both worker
receipts are verified, frames are restored, and only then are the scalar
slots and continuation PCs retired in order, without re-evaluating the
graphs. Cancellation, external interaction, unmatched receipt, or a
dynamic graph refusal means no speculative scalar slot is installed.
The ordinary interpreter reports actual faults, including checked
arithmetic, nonbinary graph outputs, scope behavior, and exhausted step
budgets. The separately qualified private-store option is not mixed
with this profile. There is no change to the default scheduler or
performance claim.

The scalar-only profile accepts an explicit resident width of 1, 2, 4,
or 8, separate from the two-writer profile. One wave selects that many
distinct ready tasks from the real FIFO head, never claims a prefix of
an unsupported wave, and checks every frame's call budget and the
cumulative and caller-slice ceilings before native admission. An
ordinary terminal poll requires at least one other runnable task, even
at width one. Any cancellation, allocation failure, incomplete typed
root publication, or refused graph receipt declines the whole wave
before changing real slots. Retirement rotates existing FIFO slots in
order and allocates no storage.

The resident pool starts once per execution at its admitted width.
Every worker blocks when no mailbox generation is available; a
separate condition reports completed, parked workers to the authority
without waking idle peers. A startup failure joins the started
subset before any frame moves, and a different width cannot reuse a
live pool. The profile does not add support for general bytecode,
concurrent shared-heap mutation, or deployment as the default
scheduler.

An independent internal locality probe divides a resident wave into
donors and peers. Each worker finishes its first real graph; the
first-stage barrier ensures the injection queue has drained. A donor
publishes its still-rooted task and bounded graph cursor once into its
own worker-local strict queue. Peers finish their current tasks first,
then take available peer work through the coordinator's nonblocking
steal operation. The resumed native claim must be the next exact
tenure of that logical task and a former claim cannot complete it.
The receiving worker revalidates the unchanged frame and typed root
packet and the first graph's local delta against actual scalar frame
slots before running the remaining graph. Donors no longer access that
payload after publication.

Peer queue order is a physical scheduling choice and has no bearing
on the admitted reference FIFO retirement order. A graph refusal
leaves all real scalar slots untouched. Width one exercises the same
admission without stealing. The explicit donation policy is a proof of
bounded live work migration, not a production scheduling heuristic or
a throughput claim.

### Whole turns at small quanta

The scalar profile can reserve a whole turn at quantum one through four.
Its checked authority trail contains two or three scalar graphs and
exactly the selected quantum of empty polls. The worker evaluates a
graph-only cursor; the authority separately retains the real PCs and
charges each graph and poll in order. Interior polls do not relinquish
the running task; the final poll alone publishes its frame and rotates
the FIFO head. Every selected task must have a complete such turn and
enough call budget, and the cumulative and caller-slice budgets must
cover the entire wave. A larger quantum falls back to the ordinary
reference scheduler.

Calls, joins, cancellation handling, heap access, and other effects stay
outside these admitted turns. The ordinary scheduler performs them
between verified waves. An empty poll cannot conceal a store, callback,
or observer. The compiled proof uses ordinary scopes and joins, checks
all intermediate polls and physical steals against reference output,
timing counters and replay, and declines cancelled or underfunded turns.

The separate disjoint W8 profile can also reserve complete turns at
quanta one through four, but its admitted shape remains exactly one
checked private write followed by that many empty polling blocks per
task. It accepts no scalar graph or effect between the write and those
polls. Both owners arm before the authority makes both whole-turn
budgets irrevocable; loss of a prepared owner returns the complete
reservation with both old words intact. The authority alone retires the
write charge and the intervening poll charges, rotating only at the
terminal poll. No worker count above two, alias-bearing buffer,
arbitrary shared mutation, or production default is enabled by this
profile.

### Pre-arm writer migration

An independent option exercises a single peer handoff for each of
the two verified W8 continuations. Both complete typed frame packets
remain pinned under their logical tasks. The original strict owners
verify the actual detached frame and exact handle, index and word, then
publish their continuations to their own worker-local queues. Their
peers can take only those queued continuations. No writable gate,
borrow, or armed store exists during the transfer.

The authority opens the gate only after both new owners report the
immediately following strict tenures for the same tasks. Its immutable
seals record the old and selected claims and the two physical owners.
The old claim and any subsequent tenure cannot use this gate. The
new owner must still present its exact rooted array and checked
operands. This option disables collection in the migrated gate and
does not migrate an armed loan.

The fault-injection case actually returns one migrated claim while its
peer remains current. Gate construction must refuse that incomplete
pair before arming; both old cells and neighbors remain unchanged, and
the reservation is returned to ordinary FIFO execution. The existing
post-arm owner-loss check remains separate. A successful pair performs
both real stores on the new owners, while the authority retains exact
write/poll charges, FIFO order, and replay semantics at the bounded
quanta. This is not general cross-worker managed mutation or a
production scheduler mode.

### Ordinary plain Join park and resume

A separate resident scalar profile can end a verified pure prefix at
the actual plain Join operation of an ordinary scoped parent. The
authority alone inspects the initialized child handle. It must name a
still-runnable, joinable direct child of the parent's live scope; the
parent's task-handle slot is excluded from worker scratch. Before
retirement the authority rechecks the ready queue, child and scope
identity, nonfinished result, exact scalar result slot, complete caller
and call budgets, and the absence of pending requests, deadlines or
cancellation. An immediate or unproven Join follows the ordinary path.

After the verified prefix retires, the existing Join handler registers
the wait and parks the real parent. This dispatch removes the FIFO head;
it does not rotate a runnable slot. The subsequent canonical child
completion writes the result and wakes the parent. A bounded private
receipt checks the exact parent, child, scope, delivered slot and value
through that wake and the parent's subsequent dispatch. No worker runs
the Join operation, creates a task, wakes a waiter, or uses a managed
child reference. The compiled fixture verifies real q1/q2 parks, wakes
and resumptions, immediate and cancelled refusals, and rejection before
commit with exact legacy replay.

The peer fixture releases an ordinary waiting parent cohort with a
canonical channel close before their Join prefixes. This produces
adjacent eligible parent tasks in the real FIFO; it does not bypass the
queue or admit a missing or finished child. A peer can steal the pure
prefix before authority retirement, but only an accepted complete wave
registers the Join waits. In the injected refusal, workers may have
performed a valid bounded steal while the authority has not installed
any of that wave's Join waits.

### Internal resident ordinary rendezvous

`ResidentScopeChannels` is a separate, one-native-worker diagnostic
execution policy for verified host-free Tier-0 scoped images. The authority
owns scheduler records, wait queues and channel effects. The worker owns a
bounded frame loan for eligible scalar graph evaluation only. It returns
the frame before any channel effect can commit or park.

The policy admits ordinary signed 32-bit integer sends, receives, takes and
closes; it does not admit select, timers, buffered or try operations, or
host or replay-observer effects. Image validation checks scalar types.
Compiled generic channel constructors can compute capacity, so the
checked open rejects any nonzero decoded capacity before publishing the
channel record. The reference policy retains its original channel
operations; the two-resident policy remains channel-free.

A strict native wait mirrors the published suspended continuation. The
task ID, park decision tick, direction and channel handle must still match
before the authority consumes the registration. A turn can park only once.
Handoff and close use canonical FIFO order; cancellation removes the
exact member without reordering the remaining waiters. The authority
writes the outcome and transfers any value into canonical state before the
strict wait publishes readiness at the injection tail. A spent native
receipt cannot resume a task after reacquisition. Stop joins the worker
and retires pending waits without repeating the language operation.

The separate internal `ResidentScopePairChannels` policy composes the
ordinary rendezvous above with the existing two-frame numeric overlap at a
quantum-exhausting poll (quantum 1 or 2). It does not admit a scheduler
operation into either worker graph. Both workers settle their frame loans
under the single shared heap arbiter before the authority can retire the
primary graph, enqueue a waiter, transfer a value, publish readiness, or
charge and retire the secondary graph. The authority still requires the
same exact canonical FIFO head, resume state, cancellation state and
logical credits. A trap in the primary revokes the secondary reservation
without spending it.

The diagnostic pair witness follows each original channel park, its
canonical outcome and exactly one fresh strict acquisition (including the
refusal of the spent wake receipt). It follows subsequent verified yields
of the same task, but is replaced or cleared at the next park and discarded
at termination. It is never used to choose the FIFO head or decide the
language result. A source-level regression requires two distinct previously
parked and woken tasks to overlap on real native nodes, then verifies each
task's subsequent send and the application values against the reference
scheduler. It also requires a genuine overlapping primary arithmetic trap
and the corresponding unspent peer at both supported quanta. This does not
qualify arbitrary concurrent channel operations, replay-observer
integration, or a public runtime mode.


The ordinary resident channel path stages a bounded wait result before native
readiness. The authority checks the park identity, scope, direction, suspended
frame cursor, and result slot. It then writes the canonical outcome and
initialization bit; a delivered Receive alone may stage the checked signed
32-bit word already published to the task's stash. A Send, Close, or Cancel
does not stage a received value. The exact strict wait is moved to the spent
state before notification. A new strict claim authenticates that wait and
rejects the old owner, but only the actual canonical choice consumes the
receipt. A native preclaim alone is insufficient. A stopped run retires any
unused receipts without reporting a selected delivery.

This does not loan a frame while parked, consume the application stash, move
`Take` or the channel wrappers' managed operations to native workers, or
introduce a replay event or execution policy. It establishes a result
publication boundary, not a worker-owned continuation across channel effects.

An internal q1 resident diagnostic also admits two independently owned copied
numeric graph commands on the **same physical resident pool**. A borrowed
frame wave and copied commands are mutually exclusive: a borrowed wave still
waits for all participants to return and may not take a copied command's
storage. Copied commands own bounded verifier-generated descriptors and
initialized numeric inputs. They carry no mutable frame, stash, heap
capability or scheduler authority. Management of strict task choices and
queue operations stays on the authoritative thread during the copied cut.
A returned physical command does not choose or spend a task. The primary can
commit while the peer is inside its graph on another resident thread. The
peer may be used only for the exact next canonical choice after checking
scope, tenure, cursor, available credit and actual input/selector bits.
Otherwise it is discarded, with no additional application step. Terminal
shutdown releases and drains copied commands before the exclusive wave that
retires physical heap enrollments.

The diagnostic exercises ordinary compile-generated channel tasks but leaves
all channel effects, selector commitment and guest credits on the VM
authority. An internal graph checkpoint witnesses independence; neither an
outstanding ticket nor a residency counter is treated as multicore speed.
It grants neither general worker-owned task frames nor replay support.

A separate internal copied-only window uses one persistent resident pool of
1, 2, 4, or 8 threads and one logical FIFO authority. It does not start the
borrowed-wave pool or enroll its copied workers for heap access. Each slot
owns at most one bounded numeric descriptor/input and an exact generation
ticket. A physical result, including an out-of-order result, cannot choose
which task runs next. After actual task selection the authority validates the
fresh claim, scope, exact initialized numeric preimage, cursor and remaining
allowances. Missing/stale/unsupported results run canonically on the
authority, without draining unrelated physical work. Running cancelled
copies retain their slot until acknowledgment; scope/slice invalidation
revokes logical work without waiting. Teardown alone closes admission and
joins every started worker. Native preparation/copy work also has a separate
cumulative budget that is not refunded for failed or revoked proposals; it
does not spend a guest step.

This path grants no worker heap rights, no new replay or public policy and no
nested worker pool. Ordinary q1 runs can use slots without a diagnostic
rendezvous. The internal hold only demonstrates a later physical completion
before an earlier canonical fallback. Capacity eight is not a claim about
eight simultaneous eligible application turns.

The reference interpreter makes the current frame and Tier-0 workspace
explicit when it prepares a block, materializes inputs, selects an exit and
publishes a Continue. The workspace owns graph and preimage scratch; the
frame borrow owns neither the scheduler nor the heap. Existing tier and
prepared-step adapters reuse the same authoritative workspace. Plan decoding
and kernel caches still belong to the run; a decoded plan does not reserve a
different workspace's scratch. Before a Continue commits, it resolves all
right-hand sides from the old frame, writes the resulting values and
initialization bits, updates the cursor, then services any poll. Allocation,
budget admission, observer order, traps, scheduler effects and typed managed
validation remain on the authority. This refactor does not grant a worker
any frame, heap or effect ownership.

### Shared resident task-frame capsule

The existing one- and two-worker policies use the same checked native
frame kernel. The authority offers an indexed `FrameTicket` under the
existing shared heap arbiter, with an exact escrow root packet already
registered. The move-only `TaskFrameLoan` holds the original frame arena;
the worker sees only a const view of that arena, verified scalar operand
descriptors and immutable graph code. It only reads the authorized
initialized scalar slots. Managed closure and channel references stay
traced in the escrow packet, not loaded as graph inputs or dereferenced
by the worker.

Each worker writes to its own `TurnWorkspace` and returns a
`TurnReceipt` carrying the same arbiter ticket, the full strict claim
(incarnation, logical task, slot generation and tenure), and a checked
graph fault node if one exists. This adds no second tenure counter. A
receipt for another slot or a prior tenure cannot authorize retirement.
After the resident dispatch has drained, the original frames are restored,
their exact roots are unregistered and the shared arbiter retires the
loans. Only the authority may validate and commit graph outputs, trap, or
publish an effect. Scope, cancellation, waiter and host state, root plans,
mutable graph plans and credit accounting remain on the authority.

The installed-compiler regression uses four actual scoped children with
three different captured closure bodies (branching, linear, and early
return). It checks correct application sends, rooted child custody, actual
overlap between different functions in the two-worker profile, no overlap
with a one-step limit, exact old replay and reference equivalence. It does
not add worker-side managed mutation, multiple-block execution, new
worker widths, or a new collection policy.

### Bounded same-frame scalar reduction

`ResidentScopeReduction` is a separate internal one-worker policy; the
reference, one- and two-worker profiles, and typed capture/replay
admission stay unchanged. It puts at most four prevalidated pure Tier-0
blocks from a single frame into one existing strict frame loan. Scalar
slots and constants may contribute; managed references, application
objects, host operations and scheduler records may not. The worker only
changes a local scalar overlay and private per-block wires. Simultaneous
assignments read the pre-block overlay before any destination is changed.
The original frame and escrow cursor are never mutated while loaned.

A private branch path stops at its first poll, checked fault, trap, missing
successor, unsupported operation, repeated block, or exact available
credit. It cannot execute a call, return or effect. The authority restores
the frame and releases the registered roots under the same arbiter before
retirement. For every reported block it checks the actual frame/cursor,
run step, canonical initialized graph inputs and selector, and charges the
same logical step before using the normal commit path. Any selected poll,
trap or later shared operation occurs only on the canonical authority.
A one-block slice never grants reduction; global and per-call step
limits are independently enforced, and cancelled tasks do not start a
reducer loan. This qualification is not a multiworker reducer or a
performance claim.

### Atomic strict injection-prefix reservation

The internal coordinator may reserve up to eight exact injection entries
for unique idle worker indices in one transaction. An entry names the full
task ticket and its exact previous strict claim (or no claim only for a
never-acquired task). The authority passes empty caller-owned result
slots. One locked read pass validates the complete FIFO prefix, worker
availability, uniqueness and tenure capacity. Nothing is assigned,
dequeued, signaled or re-tenured unless every entry matches. The second
pass grants normal strict claims in FIFO order without allocation or any
change to worker-local fairness debt. A task ticket alone is not a
continuation generation.

The existing resident W2 path uses this operation for its one pending FIFO
peer. Its shared pair arbiter, complete frame-root publication and
canonical effect retirement remain unchanged. Native ownership is not a
VM scheduling decision, and no runtime width or effect eligibility is
expanded. Direct coordinator tests separately verify an actual four-entry
grant and final-entry failure, overlapping stop/grant requests, stale
same-task tenure, wait cancellation and generation-safe re-acquisition.

### Shared frame-batch escrow

The resident dispatcher uses one shared arbiter. It may offer a bounded
set of distinct physical lanes and exact root generations in one locked
transaction only after validating the entire set. A failing last offer
cannot block heap access. The authority carries one complete batch
receipt; individual frame tickets allow workers to borrow only their own
frames and do not authorize partial batch revocation or retirement.

The scoped VM escrow publishes every root packet before detaching any
frame. If strict FIFO reservation fails, all unclaimed offers are revoked
without moving the frames. Otherwise it drains the exact workers, revokes
any unclaimed offers as one operation, restores the original arenas,
unregisters their roots, and only then retires the complete batch and
allows canonical effects. Offered, Owned and Returned members all keep
the shared heap closed until that final step. The original pair adapter
remains for existing compatibility tests.

A direct authority test holds four bounded loans on distinct real native
threads and verifies last-offer refusal, partial return, owned/unclaimed
revocation races and stale receipts. The actual VM still admits only its
existing two-worker pair. A wider pure FIFO wave additionally requires
verified full-turn yield or terminal branches for every preceding peer,
and a no-growth canonical queue publication path. The current canonical
deque push after a poll does not supply that guarantee.

### Prepared canonical poll requeue

Before a qualifying resident pair takes the next strict FIFO claim, the
authority builds both exact successor deques. The primary is already
absent from the live canonical queue. Its successor appends it to the
current tail. The peer's successor removes the exact old head from that
preview and appends the peer. Both transitions and the claim/credit
stamps are validated before using the recipe; a stale final recipe
declines before any native grant. The peer's live queue is rechecked
against its preview before the authority charges the second step.

At an actual quantum-exhausting poll, the authority checks the logical
task, tick, step, exact live claim and complete prior FIFO. It then uses
the ordinary task suspension and root publication, swaps in the prepared
same-allocator deque without growth, yields the native claim to the
injection tail and marks the canonical decision. No callback occurs
inside this interval. The allocation tripwire observes ordinary compiled
positive polls and ends before the external Park event, which retains
its prior meaning and order. This is not a no-allocation promise for
graph execution, general scheduler effects, diagnostic or trap assembly,
or observers.

Reference scheduling and ordinary unprepared parks are unchanged.
The pair remains the existing bounded two-worker profile; no incomplete
whole-turn declaration authorizes a larger native suffix.

### Selected q1 turn receipt

The private one-worker reducer can verify that one already selected
ordinary task reached a real turn boundary. The authority records the
full strict claim, scope, tick, step, frame depth and exact cursor at the
canonical decision, before the first block begins. A reducer entered
after any earlier block of that turn may compute a safe prefix but may
not certify a whole turn.

The worker reports the checked bounded scalar path and an endpoint:
poll, trap, invalid output, uninitialized input, exhausted credit,
unprepared next block, or repeated cursor. The VM restores the frame,
then rechecks the original ticket and actual step inputs and selectors
while charging each ordinary block. It seals a yield witness only after
a q1 poll actually suspends the task, restores strict injection-tail
readiness and preserves the entire old FIFO before its appended task.
An uncontended poll is not a yield. A call, return or other deferred
effect remains unexecuted by the worker; the authority still processes it
according to the normal rules. A checked trap retains its original
position and outcome, and never produces a yield witness.

The installed fixture checks actual multi-block branches, call and return
boundaries, canonical channel closure, an arithmetic trap and short
credits, plus cancellation and byte-identical legacy replay. The witness
is diagnostic evidence of the completed selected turn, not permission
to reserve a peer or admit a larger native wave.

### Reversible native injection prefix

The strict coordinator offers a bounded, private reservation distinct from
the existing immediate prefix acquisition. One authority may reserve one
ordered block of up to eight exact injection heads. Every request names a
unique idle worker, the full task identity, and the exact preceding tenure
(or a never-acquired task). A reservation may also name the exact current
incumbent. Validation includes the final request and requires enough tenure
space to issue the grant and still reacquire after rollback. A failed request
does not change any FIFO link, grant, worker ownership, or tenure.

During the reservation, fresh acquisitions and steals cannot bypass an
unspent prefix. Producers and authorized owners may still append work. The
opaque coordinator-incarnation and batch serial are checked together with
full worker/claim identity at settlement. Unspent claims own native custody
but cannot complete, arm a wait or yield; the authority may authorize only the
next grant, and only after the exact predecessor no longer owns its claim.
Authorization does not certify that the predecessor yielded, that a
canonical poll occurred, or that a guest effect is legal. That decision
remains with the VM authority.

An authority abandoning work restores its physical continuations and roots
and waits for all affected native readers to leave before calling rollback.
Rollback accepts only the exact complete unspent suffix. Under one mutex it
checks all claims before prepending their existing intrusive slots in
original order, ahead of work appended during the reservation. Those slots
already count toward capacity, so even a producer filling the last free slot
cannot force a late allocation or leave a partial restore. The abandoned
tenure is not rewound; later acquisition must name it as predecessor. An old
wait receipt cannot become valid again. Canonical wake provenance stays in
the VM: an adapter must not treat speculative ownership or rollback as a
genuine canonical dispatch. Releasing the last restriction wakes waiting
consumers. Terminal stop invalidates the batch, discards runnable slots, and
leaves exact held owners able to drain their claims.

The standalone native fixture covers wrong and stale final receipts,
predecessor liveness, slot exhaustion, full and partial-prefix restoration,
concurrent blocked acquisition, stop races, and coordinator-address reuse.
This is coordinator behavior, not a VM activation. The existing resident
W2 and reference paths do not use the reversible API. A wider VM cohort
still needs whole-turn receipts, complete rooted frame returns, canonical
poll/requeue and credit validation, and ordinary fallback for a rejected
unspent suffix.

### Private q1 resident cohort

The private VM cohort uses three bounded resident workers and one shared
frame arbiter. It cannot be selected in the CLI, and does not change the
reference, W1, or W2 modes. The admission profile is host-free Tier 0,
ordinary FIFO, quantum one, and no external observers, chooser, or custom
heap mode. It does not add general parallel guest effects or collector
execution while a frame is loaned.

An eligible wave starts at a freshly selected child and the exact next two
already-started runnable child continuations. Before granting ownership the
authority checks all three identities and scopes, reserves caller/global/call
credit, prepares decoding and scratch, stages FIFO successors, and offers
all three typed root packets. Workers hold three real, separate frame loans
under the same arbiter. They may evaluate up to four verified same-frame
scalar graphs using a private overlay; captured managed values remain rooted
and are not dereferenced. A first-checked-node barrier measures actual overlap,
not elapsed time or a throughput gain.

Only the authority applies worker results, one checked graph at a time under
the original block, input, selector, step and schedule semantics. A later
turn is authorized only after the previous turn reaches its actual
quantum-exhausting poll and publishes the expected FIFO successor. A checked
trap terminates the run without applying any later proposal. Effects,
inadequate credit, or an unsupported endpoint cause the unspent native suffix
to be restored before ordinary execution resumes. Every physical frame and
root packet is restored before either kind of settlement. Unbuffered scalar
channel operations and cancellation remain serial authority operations; none
run inside a worker proposal.

Installed compiler fixtures cover diverse captured closures, actual
three-way graph work and ordered retirement, stale receipts, unsupported
effect and short-credit restore, canonical first- and middle-turn arithmetic
traps, and unchanged reference outcomes and legacy recordings. This is an
internal scalar subset, not general three-worker scheduling or typed parallel
replay.

### Private quantum-two resident cohort

Quantum two has a separate internal cohort profile. It accepts only the
same closed, host-free, observer-free scalar eligibility as the earlier
resident cohort. Unlike quantum one, the initial checked poll retains the
current strict owner and leaves the canonical selection tick and ready FIFO
unchanged. Only the second checked poll can publish the staged ready
successor. A subsequent cohort member therefore cannot begin canonical
retirement merely because its predecessor completed the first poll.

A frozen graph descriptor may be revisited after the first poll. The
bounded worker result storage is indexed by evaluation ordinal, not
descriptor identity, so one graph's later inputs and outputs cannot
overwrite its earlier result. Each worker has at most twelve checked
scalar blocks, reduced further by the real caller slice, global and
per-call budgets. Native workers keep a private scalar overlay; no managed
resource or application effect crosses the native boundary. All original
frame and root packets are restored before retirement or abandoned suffix
publication. Ordinal scratch belongs to the current proposal and is
destroyed on either retirement or rollback. No new allocation is needed
for the existing canonical poll publication.

Authority retirement validates the same task, claim tenure, frame cursor,
input bits, selector and charged ordinal as the canonical step. After the
first poll the same frame must remain active and its FIFO unchanged; after
the second, the exact saved continuation and preallocated successor must
be published. A checked arithmetic trap terminates at its actual ordinal.
An insufficient or unsupported proposal does not advance any later task.
Reference, W1, W2, and the previous quantum-one cohort remain separate
compatibility paths. The typed W3-to-W1 transcript is still precisely
quantum one and refuses the new profile before attachment. This is a
bounded experimental scheduling capability, not support for arbitrary
access to shared memory, external work, or scheduling-policy changes.

### Private quantum-two authority helper bridge

In a separate helper profile, a selected task may cross a real direct scalar
helper Call and Return and then resume bounded native scalar work under the
same full logical claim. The helper has a fixed, acyclic, poll-free shape:
scalar parameter, result and locals, ordinary local branches, interior
return or checked arithmetic trap, no other calls, heap/scheduler effects,
hooks, foreign code or external resources. The operand and result slot must
match the loaded image. Ordinary task compilation emits a poll on the Call.
Only an actual transition from zero to one poll can cross the bridge; a
Call from an already consumed poll remains on the ordinary path, which
pushes its callee before yielding at the exhausted poll.

The bridge does not acquire B/C preclaims for the helper segment. The
authority runs the original checked Call, push, helper body and interior
Return. Frame shape and exact return slot/resume are checked on real stack
state. No original frame proxy or root packet survives push/pop. Ordinary
frame allocation and serial collection are allowed with no borrowed arena;
caller and parked sibling roots remain visible to the canonical walker.
The helper's step/frame ceiling and surrounding step limits keep their
canonical precedence. Short slices stop with an ordinary still-owned
continuation; they retain no bridge state and borrow no detached frames.

After Return the current task, scope, claim, tick and one spent poll must
still match. A fresh typed caller root packet and exclusive physical frame
loan can then evaluate a bounded same-frame scalar suffix. That suffix
must have multiple blocks, read the real initialized returned word, and
end at its one remaining poll. Each native row is rechecked and charged
through the existing dispatcher. Only the real q2 exhausted poll publishes
the preallocated FIFO successor. Unsupported shapes and short residual
credit continue ordinarily from the already completed Call/Return; no
computed suffix is applied. The closure's managed state stays rooted and
never enters detached scalar evaluation.

Ordinary compiler fixtures exercise the full bridge, a second-poll call
that really parks its newly pushed callee, slices ending inside the
canonical segment, and arithmetic or call-limit faults before return.
With pressure from ordinary managed allocations, the helper Call itself
causes a real serial collection and the checked caller and sibling values
still survive. This is not collection while a worker owns a frame.

The legacy q2 recording remains the oracle for charged steps, poll
decisions, arithmetic/call-budget failure and final results. The existing
typed v5 transcript still admits only its exact q1 resident profile; it
does not attach to either private q2 mode. No public/default change or
generic cross-call parallel scheduling guarantee follows.

### Resident pair local stops

The existing rooted two-worker resident pair may now return a local
`Continue` or `Trap` stop from inside its exact FrameStack custody interval.
Each actual resident worker uses its lane's preallocated Tier-0 workspace:
graph wires, exit selection and up to 128 simultaneous scalar assignments
are computed from the original initialized frame cells and verified image.
The worker cannot read through a managed handle, touch State's heap, mutate
a frame cell or cursor, charge a block or publish a poll, effect, or trap.
The complete typed root packets remain pinned throughout the loan. A graph
failure carries its exact graph node; unsupported/nonbinary/unchecked
scalar exit materialization instead hands raw graph outputs back to the
canonical path, preserving checked error precedence.

Only after both original frames are restored and their root leases retired
can the authority consume a stop. An exact selected task, FIFO position,
fresh strict claim and ordinary step accounting still authorize each row.
The authority runs the same selected-exit observation and materialized tail
as the reference interpreter, consuming the successful lane's already
resolved preimage directly. No saved peer words are written if it is not
selected, its receipt is stale, its scope is cancelled or the primary
traps. Canonical channel effects still occur separately, never while a raw
frame is loaned. This narrows the worker/authority protocol on the existing
internal pair path; there is no new scheduler policy, replay format, or
concurrent managed-heap execution.

### Closed parked-root inventory at the collector safepoint

The running frame walker, the runnable or parked task frame walker, and
resident frame-escrow publication use the same typed continuation source:
initialized reference slots and each live task-owned region's handles.
The scheduler separately owns results, waits and their payloads/targets,
select arms and delivered stashes. Reachable channels and guards trace
their own payload edges. Provider answers are copied host data, not heap
roots before conversion. During canonical conversion the allocation's
temporaries and unpublished builder edges are part of the authority's
root source; only the initialized destination owns the final managed word
before the waiting task is made runnable.

The parked HostWait, provider conversion/Join, reference root-audit and
resident-worker checkpoint collector paths use an explicit closed
inventory at the existing rendezvous. The native checkpoint now parks a
named continuation instead of an anonymous worker-index view. After the
collector lease ends the worker reacquires and confirms the exact key
before leaving the checkpoint; its canonical frame remains separately
rooted by the authority's escrow. The scheduler supplies the exact run/task/slot/version key of
every detached packet, in slot order. After worker acknowledgement and
while holding the collector's stop lease, the collector verifies exact
identity and completeness; anonymous parked worker views, duplicate,
foreign, missing, stale and extra keys cannot reach the other-root
supplier or tracing. Rejection releases only the collection lease so
the owner can retry a fresh epoch with the correct publications. Physical
root types are checked separately, and complete root contents still depend
on the source walker. The protocol neither acquires VM frame ownership
nor admits extra heap readers or mutators. No public scheduler or
collection policy has changed.

### Opaque receiver moves through the resident graph boundary

The ordinary internal resident dispatcher may loan a real, rooted frame
for a graph that has both numeric work and a verified opaque move. For
example, the stock virtual-call converter emits numeric tag dispatch and
a direct 64-bit projection of the original receiver. The worker has the
complete frame loan but its operand mask substitutes zero for the managed
input without reading that slot or loading the handle into graph wires.
No node may consume its lanes, no selector or scalar result may use them,
and every managed graph result must be a full ordered copy at the same
type. A direct Call receiver may use the selected implementation's
subtype, which is still validated by the authority's normal typed read.

The authority checks ordinary input initialization and live exact escrow
roots before dispatch. After full claim and original-frame restoration
it rechecks the opaque words and reconstructs the unchanged move from
that restored storage. Canonical ReadTag, typed handle validation,
Call, heap effects, publication, poll, budgets and traps are not moved.
Unsupported shapes or pre-grant root refusal fall back to the already
begun canonical graph; no second step is charged. This adds no managed
read/write permission on workers and does not extend pair speculation,
closed typed replay profiles, already retained numeric previews, or
public/default execution modes. It is not general managed parallelism.

### Exclusive resident scalar-field load

The bounded ordinary resident authority may loan a real child frame for
one checked ReadField with an initialized slot receiver and a fixed scalar
destination. Only an exact live object root in that frame's escrow and a
compatible physical layout/field can create the single-use permit. The
resident worker reads the object's actual field initialization flag and
scalar cell through the arbiter while the authority holds no heap lease
and is stopped until the solo frame returns. A wrong ticket, stale
generation, second load or unadmitted type cannot read. No Heap::Ref,
native pointer, object/view, reference word or shared mutable access
leaves the bounded worker load.

The authority checks the same task, schedule tick, charged block count,
collection epoch and frame slot on return. No collection or allocation
may cross that sole reader's custody interval. The existing ReadField
tail still publishes the scalar or raises the canonical uninitialized
field trap after the frame and roots are restored. Nil, unsupported type,
and pre-loan refusal use the canonical operation; nothing is charged
twice. Tests use a real compiled mutable private class and changing
scalar values, and a separate real Heap guard tests rejection and
uninitialized storage (ordinary source requires constructor initialization).
This grants neither concurrent writable heap access nor a new scheduler,
replay policy, effect or performance claim.

### Closed v5 global step denial

A separate internal manifest binds the ordinary q1 W3-to-W1 resident
cohort to a fixed 1,024-step global limit and its exact host-free input.
The VM selects its normal next task and, at the actual Tier-0 budget
check, records the selected task, logical cursor, tick, spent count,
ceiling, and denied one-step demand. The row is checked before raising
the canonical StepLimit and before terminal cleanup. It never charges
that attempted block. Replay independently reaches the same hard limit
on a fresh W1 VM, rather than taking a recorded trap as instruction.
A mismatched live resource row or full journal refuses terminal
publication. Capture seals only after the exact canonical trap and
ordinary worker drain, and only after a genuinely retired overlapping
three-worker cohort. The physical cohort evidence is a recorder
qualification, not a virtual operation in the archive.

This reuses the v5 envelope without redefining any old phase or manifest.
Successful completion, other denials, function and scope budgets, and
host/provider effects are outside this manifest. Existing successful
and trapping FIFO archives and legacy recordings retain their previous
meaning. A supported resource-denial tape is not general multicore
replay, nor a provider virtualization or performance claim.

### Ordinary HostWait ownership before resident replay

A plain overlapping host request selects its success and error continuation at
the verified Host exit, then parks with its own suspended stack. The copied
provider response does not own that stack. On delivery, the authority resolves
the exact pending sequence, task, scope, import and parked frame descriptor
before consuming the pending entry. A stack held in the diagnostic persistent
root registry stays held during this check. The authority restores that stack
before conversion. It consumes the exact pending entry once, converts the
copied response under the existing conversion-root protocol, and only then
makes the task runnable. A conversion trap reports the actual parked task and
does not publish a wake. The request-start mode and late delivery to a finished
run remain separate paths. A cooperative cancellation notice does not spend the
provider response: an already-ready success or the provider's cancellation
result still settles the original wait exactly once.

This is a production reference-path ownership boundary, not host support in
the resident scheduler or a new trace profile. Three further cuts are required
before combining a virtual provider with resident FIFO recording:

1. **One resumable wait owner.** Admit exactly one reviewed, typed overlapping
   import in an internal profile separately from all existing manifests. Its
   ordinary HostWait must own an exact strict coordinator wait after canonical
   stack publication. Pair the same sequence/descriptor with that wait and
   prove exact one-shot wake and cancellation/terminal disposal. Do not keep
   an active worker frame loan or pass managed handles to the provider.
2. **One ordered archive.** Reserve issue and terminal journal capacity before
   exposing the copied request to the capture provider. Use the resident
   journal and replay cursor for both events; never attach a second
   ObservableStream. Key settlement to the current canonical driver boundary
   (including its Poll/Waiting observation ordinal), guest step and tick,
   pending request and frame descriptor. A tick alone does not identify the
   boundary. Replay validates the exact still-parked owner and obtains only the
   copied bounded typed answer from the archive. It then performs ordinary
   canonical delivery without a real provider or real clock. A bad record must
   fail before erasing the request, restoring its diagnostic held roots,
   publishing a result, or notifying the coordinator. An unresolved request or
   a refused issue/delivery cannot seal the archive.
3. **A nonallocating initial commit.** Start with a void or fixed-word host
   success and preflight the canonical FIFO append before the authorized
   publication. Do not hold the leaf journal lock during root reclamation,
   heap conversion, provider calls or observers. Managed completion
   conversion can allocate, collect and trap; supporting it in a replay
   profile needs its own resource and fault contract. Timers, callbacks,
   process exit, started/orphaned requests and unknown imports remain excluded.

The first executable composition should use ordinary SDK-built scoped child
functions: three actually overlapping pure child turns that retire canonically,
then one genuine child host park, an independent ready action before the
driver settles it with a local stub, and an ordinary join observing its result.
Require the old successful archives unchanged and an independently executing
one-worker replay with no provider invocation. Perturb a valid settlement
sequence, descriptor and delivery boundary, and exhaust terminal reservation
before provider access. Also check a duplicate after delivery and teardown with
an unresolved wait. The current cohort refuses when an external request is
outstanding; a prior cohort in this initial fixture would not prove computation
overlap with the pending provider or general host virtualization.

The internal strict coordinator HostWait fixture now exercises the first of
these cuts on actual ordinary compiled tasks. Only the private test facade can
admit the single fixed i32/u32, no-argument stub import; there is no bound
provider, clock, observer, alternate recorder or production admission change.
One resident worker and four task tickets are allowed, with one outstanding
request and fixed step/heap limits. The authority retains the real suspended
stack and its managed roots. Its exact host wait receipt binds the request and
frame descriptor to the coordinator's old Claim and ClaimWait. A cancellation
notice is not a wake. The authority validates the copied scalar reply and
prepares the bounded canonical FIFO append before consuming the request. It
then materializes the existing scalar result, builds the ready stamp, appends to
canonical FIFO without allocation and notifies the exact strict wait. There is
no provider work, heap allocation or application callback in this publication
interval. Canonical selection checks the actual initialized result, target PC
and frame identity, then consumes the stamp under the fresh strict Claim;
premature, duplicate or stale inputs do not reissue it. This is a host park/
resumption prerequisite, not a resident host recording or multicore replay
claim. The remaining single-journal and driver-boundary requirements above
still apply.

The private scalar HostWait transcript now uses the same bounded resident FIFO
journal and its sole cursor for canonical selected/block rows, host submission,
cancellation notice, typed settlement and completion. Its manifest binds the
exact NVR image (including the one no-argument import signature), exact
input strings and fixed runner/resource policy. A real verified Host exit
reserves all three lifecycle tickets before the driver can observe a request.
The exact ordinary cancellation notification may spend its own ticket but
does not wake the task. A reply must be delivered at the first real
`Waiting` event for this request, with matching canonical tick, charged step,
scope, sequence, issuer and parked operation. There can be no earlier reply,
second Waiting, timer or second in-flight request in a replayable run. These
constraints remove the need for a separate boundary clock or synthesized
time sample in this profile.

Capture uses one copied local scalar result, never a guest object or provider
resource. Replay is not given a provider or supplied host result: the one
cursor returns a checked typed word only after the authority validates the
exact live strict wait and prepares the canonical FIFO append. Actual
settlement materializes it through the ordinary frame path, publishes one
wake, and the later canonical take verifies its initialized result and new
Claim. The original archive grammar/manifests remain separate. A resource or
arithmetic trap and a missing or unresolved environmental row cannot seal
this normal-completion-only profile. This demonstrates real W1 recording with
fresh physical W1 virtual replay of the closed stub; it does not cover
arbitrary host behavior, a live service provider, resident multicore
execution during a provider wait, or other production replay policies.

A separate private W2-capture/W1-replay policy qualifies useful native sibling
work while the one scalar stub request is still parked. It keeps the ordinary
external Poll before the next scheduler choice. The certificate does not
carry a live frame, managed heap reference, provider handle, or raw native
workspace across that Poll: both frames and their root packets are returned
first. It retains a fixed numeric input/output copy and the exact preclaimed
strict FIFO head. The actual next canonical selection must still supply the
same frame, scope, claim, logical credits, initialized input bits and
collection epoch, and the same one pending host sequence/ClaimWait and
cancellation state. A changed frontier, premature host delivery or terminal
event cannot publish the copied result. A non-poll scalar Continue resumes the
current task normally; only a real polled exit publishes the staged bounded
FIFO append.

The capture must witness two independently rooted physical worker graphs and
a successfully retired distinct sibling row with the actual host wait still
unsettled. The logical blocks and real Poll/Waiting/cancellation order replay
through a separately constructed W1 using only the same journal's virtual
answer. Physical overlap and receipt provenance qualify the recorder out of
band; they are not invented by replay or encoded as guest effects. This
policy is not support for arbitrary host providers, overlapping physical
provider work, a live heap loan across a driver boundary, or general
multicore replay.

### Resident disjoint scalar field reads

The internal q1 resident pair can lease two ordinary selected/runnable frame
stacks for actual reads of disjoint managed objects. The sole authority first
publishes both complete typed root packets, verifies each exact initialized
receiver, real object layout and fixed scalar field, then atomically offers
both worker-indexed capabilities. Retained-storage aliases, equal physical
entries, non-scalar or ambiguous fields, incompatible modes and unavailable
FIFO heads refuse before the native wave. Each physical owner can only load
its one pinned field; no raw reference or writable view escapes. The two
short claim checks use the arbiter mutex, but the const loads do not. Heap
allocation, field writes, marking, sweeping and reclamation remain excluded
until both owners have released their reads and the original frame stacks
have been restored and their complete root packets retired.

The authority reverses the speculative peer claim using the exact unchanged
FIFO suffix before returning the primary read. The peer's copied scalar
cannot independently publish a frame, spend a hidden step or select itself.
Its receipt is eligible only through the original actor's bounded no-write
corridor: ordinary frame-local Continue or a strictly local Return without
scope/region/hook teardown. Any other authority operation, including a
WriteField or collection, invalidates that frontier before proceeding.
Canonical consumption requires the exact next FIFO turn, fresh strict
successor tenure, expected typed initialized receiver, unchanged descriptor
and write frontier, and the real already-begun ReadField. The original field
op, scheduling and accounting handle all refusals. q2 retains the checked
solo path rather than crediting work the bounded q1 corridor cannot retire.

Canonical collection still happens outside this paired raw-read interval.
Existing root inventory and GC rendezvous work is separate; this is not
concurrent managed mutation or collection. The compiled test compares
representative private class operands across both compilation modes
(optimized and unoptimized), ordinary effect/cancellation/step-cap
refusals, canonical post-wave collection, and fresh FIFO charges and results
against Reference. No default mode, public API or replay policy was expanded.


### Retained backing publication

Retained storage creates a second handle to exactly the same physical
backing. At the canonical Heap retain, reserve the next handle and finish any
fallible alias-group bookkeeping first; then set a sticky backing bit before
installing the new handle. The handle store cannot allocate. Failure before
that cut does not revoke an eligible backing or expose a new alias. The bit
uses existing header storage; neither the original handle nor a retained
handle to that backing can subsequently mint a resident scalar field loan.
Sweeping every storage alias does not clear the bit. Only a newly constructed
backing starts with an unset bit. A refusal concerns that backing, not
unrelated objects. The correctness check and native-code masks respect the
existing layout.

The narrow unrecorded resident path may perform the existing
RetainObjectStorage operation under the sole heap authority, never on a
worker, after the normal type, region, scheduler-object and handle-limit
checks. Both original frames must already have been restored and their loan
retired; the existing effect frontier revokes any copied scalar result before
this exit. Offered, owned or returned-but-unrestored frame loans still deny
all canonical mutation or collection. Record/replay and public/default
admission are unchanged. Compiler-produced UniquePointer closures exercise
retained fields under canonical fallback while unrelated closures still
retire paired reads.

This covers a physical backing publication, not general thread ownership.
A transferable object may have multiple copies of its original handle:
ordinary Spawn, send/Take, guarded or global storage and provider posting
must still use the canonical authority. Transferability, scope attachment,
a typed frame root, and differing numeric handles do not prove an
exclusive writable reachable graph. Ownership under those publication and
teardown paths still needs a compiler/verifier certificate or a bounded
revalidated runtime capability before concurrent mutation is admissible.


### Bounded resident field continuations

The same rooted q1 pair may offer up to four ordered scalar fields of one
exact receiver per worker. Each extra row must be a verified same-function
ReadField successor, with no graph computation, polls, cycles, receiver
overwrite or managed result. Compiler-emitted pre-row scalar slot moves
must use initialized words and cannot target the receiver. The worker
neither runs the moves nor changes initialization, cursors, scheduler state
or credits. It can only fetch the sealed ordered field list; an uninitialized
field stops that lane before the following load. Admission validates the
entire list under one heap arbiter, with aggregate available step credit.
Frame and root restoration precede any result consumption.

The authority consumes an owned result only on the real charged row for
its exact strict claim and canonical cursor. The peer additionally requires
its fresh exact FIFO selection and successor tenure; each further row
must be the next charged row under that same selection. A managed effect,
new selection, cancellation, collection or terminal trap can discard an
unspent tail; it cannot consume a credit or let that tail publish. There
are no physical loans across those boundaries or any caller slice. An
ordinary compiled test covers both directions of typed field order, actual
local and peer retirement and distinct values, write invalidation,
pre-cancellation, step denial and natural collection; unchanged reference
and old replay paths remain separate. This is bounded read-only continuation
preparation, not arbitrary managed execution or writable graph ownership.


### Ordinary paired scalar object writes

The internal reference-FIFO reservation also has a separately enabled
host-free q1 rule for ordinary managed scalar-object stores. Its original
three-row case was a scalar branch, one direct typed WriteField, and the
scalar update and natural backedge Poll. No compiler- or fixture-inserted
poll is necessary. The authority now certifies the actual scalar rows and
their assignments before publication; a trap, invalid initializer,
unsupported effect, caller credit, or insufficient task budget leaves
the whole candidate prefix to the ordinary interpreter.

Before publishing either physical claim, a bounded census requires that
each target is present only in its exact suspended owner's frame roots.
Initialized global, constant, external, other-task and scheduler roots
and every live heap or guarded/channel edge are checked. Even a second
path through a field of the same task's own object refuses. The two
original targets must be distinct physical scalar-only objects; retained
and region entries, unresolved provider state, and ambiguous roots are
excluded. The existing exact writer loan pins both complete original
frame packets and prevents allocation, collection, destruction, and
posting effects through the irrevocable grant. Both resident physical
workers store their exact scalar word and its own backing's initialization
bit. A missing owner before grant cannot mutate either field.

After all loans return, the authority charges each proven logical row
and retires the original scalar selections, field exit and Poll in FIFO
order through the existing no-grow publication. It uses prevalidated
numeric results and cannot evaluate a potentially trapping suffix
after publication. There are no shared references in the admitted
scalar objects or a writable capability after that boundary. Recording
and replay refuse the experiment at attachment; earlier reservation
profiles, ordinary reference paths and defaults are unchanged. This
does not authorize general mutable graphs or concurrent collection.


The same rule admits an internal configured width of two through four.
The authority either certifies the entire contiguous oldest FIFO prefix
or admits none; it does not skip a middle task, substitute a later one,
or wait when the prefix is ineligible. Each member follows its actual
decoded control flow to the first q1 Poll, not a syntactic loop pattern.
The fixed receipt admits at most eight non-repeated rows, eight scalar
assignments per row, and one or two ordinary scalar field stores. They
can target distinct offsets of one exclusively owned object or one word
on each of two independently proved private objects. Every target's true
physical backing must be distinct from every peer's target. Each worker
receives one ordered physical write list, including the typed roots of
both backings. No field, including its init bitmap word, can change before
the entire cohort is armed and granted. The authority checks the complete
physical preimages on failed two-word loans and the expected writes and
all unchanged fields after success.

All graphs and simultaneous assignments are checked against a copied
scalar projection; the managed receiver and each original-frame store
value may not change before their store. Intermediate scalar results
initialize only copied slots until retirement. A checked trap,
unsupported effect, duplicate offset on one backing, third store,
repeated pre-poll PC, unknown operand, or bound exhaustion declines the
whole prefix without publishing.

Before any worker can arm, each task must supply its exact row-count
credits, complete rooted frames, and a physically distinct eligible
backing. Logical escrow is the sum of those row counts, not a constant
multiple of width. After the physical stores, the authority applies the
certified scalar results and charges every original row in FIFO order,
then publishes the canonical Poll without rereading already-written
objects. The old two-array writer and its pre-arm migration stay
separate. No ordinary object writer gate ever permits a collector.

The optional writer-prefix diagnostic freezes a bounded scalar frontier and
the initialized numeric frame preimage. The same persistent native pool
computes the chosen scalar prefix and the compiler's checked WriteField RHS,
including graphs whose selected terminal exit is the store. Workers do not
receive managed handles, frame pointers, or a Heap or scheduler reference.
They return before the effect. Authority verifies the original FIFO task,
scope, frame, preimage, immutable graph identities, and ordered exact exits,
then uses the returned scalar assignments and RHS without evaluating those
graphs again. It still certifies the remaining suffix, validates typed
backing ownership, reserves exact credits, and uses the existing irrevocable
writer grant. A worker trap or unsupported input is not published; ordinary
reference execution establishes the actual error or effect. Dropping an
unspent projection cannot consume a task transition or a result. This does
not enable managed reads in the worker graph, asynchronous retirement,
recording, or production scheduling. The optional overlap witness is a test
checkpoint, not required by the normal internal command path.

A separate bounded snapshot option admits one direct, non-polling initialized
scalar ReadField before that worker's first WriteField. The readonly authority
captures only the field bits, typed result destination and verified successor
for the worker, retaining the physical identity, current reservation generation
and collection/handle frontier privately. The selected numeric result must
carry data from that read to a store on the same proven-exclusive physical
object. The exact read slot, initialized bits, collection/frontier, typed
receiver and backing are verified on return and before the single writer grant,
while all other native owners can only be armed. This uses the existing
cross-owner backing/alias and root checks, not logical handle inequality.
The read's original row is charged and its result initialized during ordered
authority retirement. Uninitialized or unsupported reads, different or
published backing, changed snapshot, or checked failure leave the whole
cohort to the oracle. The worker gets no raw managed references in numeric
preparation and no authority graph reevaluation or early mutation occurs.

One bounded physical pool executes all admitted native writes. The
coordinator binds exact logical task claims independent of physical
worker index; the shared grant cannot commit until all original field
loans are held. Failure, including a lost middle owner or partial pool
startup, restores every original unspent continuation without moving its
FIFO position. A granted cohort restores every rooted frame before any
authoritative retirement and rotates exactly the certified FIFO prefix
by its full width. Tests use ordinary separate functions in a single
structured scope, with writes to differing scalar fields and a real
later-path inbound alias and arithmetic trap. The fixed small cohort
rule is not a general mutable graph scheduler, guarantees no throughput
improvement, and adds no supported recording mode.

### Private typed writer replay prerequisite (no runtime admission)

The native ordinary writer projection is **not** admitted to an existing
replay policy. The older resident FIFO Block record compares the chosen
exit and a digest of the graph's output wires. Slot and constant exit
operands need not appear in those wires, and a checked WriteField still
needs its actual receiver, layout, field, initialized preimage and scalar
result. Similarly a ReadField's initialized result is produced after
the pre-exit Block hook. A successful old Block is not a field commitment.
The native writer also physically publishes on the worker grant before
the authority's no-throw FIFO row retirement; appending old-style records
after this grant cannot make a short journal safe.

The prerequisite is a pair of exact shared rows under a **new policy
manifest domain**. For a verified initialized, single-field signed i32
WriteField in the actual NVR image, the first row binds task, function,
block, charged logical step, tick, non-reused logical allocation handle,
layout and field. The second binds the same logical site and allocation,
selected exit ordinal, old signed i32 bits, the verified field type and
the new signed i32 bits. They are exact fixed fields, not graph-output
digests; neither a native pointer nor a worker/lane ID is serialized.
The encoder checks immutable exact-layout NVR shape; it does **not**
prove object identity, absence of aliases, privacy, GC, initialization
or scope lifetime. These are checked by the already responsible VM
authority before calling it. Nothing here exposes a trace value as a
guest input or virtual provider answer.

A bounded journal shared batch reserves the entire row count before any
irreversible transition, publishes contiguous rows under the journal leaf
lock without an effect callback, and returns every unspent reservation
on abandonment. Reservation order is not publication order. A separately
manifested replay authority can compare a known selected shared effect
group before publication: any unmatched suffix refuses the entire group
without passing earlier comparisons through to the runtime. This is not
a replay chooser and cannot substitute for canonical task eligibility.
It has no provider operations and does not change previous V5 wire bytes.

The next VM cut must preserve full per-row selected/Block provenance
(including every canonical retired prefix/suffix row), prove typed
preimages while heaps and borrowed frames are still rooted and quiescent,
reserve/stage exact selected/Block/effect rows before releasing every
armed writer, and reject stale input, a missed FIFO choice, an alias or
budget/transport failure before that point. The existing authority must
unconditionally own the ensuing no-fail, no-grow ordered retirement; if
that cannot be guaranteed the capture fails closed without a grant.
An eventual fresh single-worker replay must independently run all canonical
rows, recompute exact typed field operations before its own single write,
and never run native duplicate effects. Recordings with traps, unsupported
operations, real host effects, or incomplete capture must remain refused
until separately qualified. The compiled fixture currently qualifies only
the codec against the real NVR read-dependent writer shape plus atomic
recording and checking of its prospective effect rows, not a recorded
managed effect or multicore replay.

### Fixed serial evidence for the canonical field-effect fence

One independent private diagnostic tape can now observe an actual pair in
the ordinary Tier-0 Reference interpreter. Its manifest binds the exact
verified host-free image, its exact read/write sites, empty arguments and
the bounded single-authority runtime policy. A selected initialized i32
ReadField copies the canonical word and reserves the entire four-row
journal cut before installing its result. No store is authorized by the
read. The actual selected successor uses its original canonical checked
graph/operand materialization; a same-task, same-tick, next-charged-step
WriteField independently verifies the same initialized backing and old
word, then commits the cut immediately before the ordinary heap setter.
This excludes retained storage aliases, polymorphic receivers, extra
exit assignments, resource-dependent scheduling, foreign operations and
nonadjacent sites. There is no worker ownership or managed mutation
permission in this tape. Capture and replay both do their own sole actual
write in separate executions; no replay input is substituted for a guest
value. Checked guest traps still remain guest traps and do not yield an
exportable successful capture.

The ordinary compiled one-child fixture still checks the real written
value and its neighbor. An independently framed wrong logical allocation,
old or new word, or short operation group refuses before the setter,
with the charged logical step retained and the initialized heap cell
unchanged. After such a refusal that VM cannot continue. Partial capture
cannot seal, including a capacity refusal at the read or abandonment
before the successor. This is actual Reference-to-Reference capture and
replay of one fenced managed effect, **not** general recording of all
runtime events or native cohort replay. The prior native-writer trace
refusal remains until full projection/retirement evidence can be staged
and guaranteed before its indivisible write grant.

### Whole audited native writer rows before the irrevocable grant

A separate diagnostic capture may carry the full bounded **binary output
vector** from each selected row of a proven ordinary private writer turn,
including selectors, assignment/result lanes, and the real ending poll.
The worker produces the vector from its already evaluated immutable graph
once; the serial suffix authority only captures its own independently
necessary rows. A nonbinary or over-capacity vector never becomes a partial
digest. The turn's output lengths and selected exit are checked again
against its immutable image, and the actual first store's numeric lane
must be recoverable from the selected vector without evaluating that
graph again. Empty graph vectors and nonempty selectors are distinct
evidence, even when the final store depends on earlier rows.

The closed audit is limited to an actual initialized i32 ReadField
snapshot feeding one fused numeric WriteField on the same proven private
backing, with a complete bounded quantum-one FIFO turn. The authority
adds checked read/write effect words, exact task/scope and selected
function, per-task tick, global step, graph and exit to every row while
all native owners are armed but still revocable. The existing census,
full root packets, same-physical-backing checks, no-grow turn accounting
and freshness checks remain mandatory. No worker receives a journal,
authority pointer, raw outside frame data, or a substitute trace value.

An independent ordinary single-worker Reference run observes the actual
full selected graph outputs and actual initialized field words. The
diagnostic gate compares every offered row to this oracle and tests a
bounded all-lane journal reservation. A changed wire or short reservation
revokes all armed workers; the runtime verifies unchanged actual target
and neighboring words, no credit expenditure, and uses the ordinary
Reference path. The test gate releases its reservation even for a valid
wave: **this is an all-worker recording preflight prerequisite, not a
published native trace**. Native recording stays closed until one policy
can combine all non-wave canonical rows, selected/Block/typed effects and
legal terminal events with exactly one no-grow pre-grant sequencer, then
validate the same archive from a fresh serial authority.

### Sealed native writer component publication

An authority-only scoped token now acquires `Open → Sealed` only when
every exact physical loan is armed. Neither sealing nor preparing journal
space makes any heap write legal. A worker may cooperatively withdraw an
armed loan before the seal; that decision aborts the whole wave. A stop
before sealing does the same. After sealing, the live rooted owners
cannot lawfully be withdrawn: a cooperative withdrawal refuses without
dropping its arm, and stop may stop future work but cannot break this
decision's custody. Dropping a live sealed loan outside this protocol is an
invariant failure rather than permission to skip an accepted effect.

The authority calls only a bounded, already-staged publisher while the
workers still cannot write. The publisher receives no VM, heap, frame,
or worker data/pointer from the grant. The journal's contiguous
`SharedBatch::commit` is the logical publication point for the component:
it either makes the entire group visible or refuses before publishing any
row. Only that outcome makes the token set `Committed` or `Aborted` via
a single release store. There is no second fallible arm/owner operation
after publication. Workers additionally wait on the original command
and require the published state before their exact one-shot setter.
A publisher must not wait for a worker or re-enter the VM. A moved-from,
foreign, spent or re-entered token cannot run the publisher. Destruction
without publication abandons the seal; a successfully consumed token
cannot discard an accepted journal segment. Existing unrecorded calls
retain their original direct single atomic grant and cannot bypass a
sealed decision.

The genuine ordinary W3/W4 probe exercises one actual exact journal
component covering real selected output vectors and initialized i32
read/write effects. It demonstrates accepted publication before physical
effects, a journal closed **after sealing** refusing all physical writes,
and loss of an armed owner before sealing refusing that candidate's
publication. This test journal is deliberately not a native execution
archive, never receives a completion footer, and cannot be replayed as a
whole VM. A future separate policy must still bind every non-wave
canonical row, exact scheduling readiness, whole-run accounting, legal
terminal state and fresh Reference replay before native recording can
be admitted.

### Closed ordinary writer timeline: one native W3 cohort to fresh Reference

This internal diagnostic closes one **normal-completion, host-free,
quantum-one** writer transcript. Its manifest binds the complete verified
NVR image bytes, policy, fixed resources, empty arguments and interpreter
tier. It is not a CLI recording mode and cannot compose with other
recorders, externally supplied graph output, a virtual clock, managed
storage aliases, or provider/native callbacks. The scope/spawn/join and
small State operation whitelist is enforced on actual selected exits;
unknown operations and nonbinary or over-capacity wire vectors refuse
before publishing that transition. This does not authorize general replay.

One sequencer stages normal authoritative choices with exact ready count
and charged logical cursor, then records every selected ordinary Block
with its entire bounded binary output vector. Non-wave materialized
operands and actual typed global and field writes are checked before their
canonical effects. Initialized field reads and writes bind their actual
logical allocation, layout, field, type and preimage, including the
initialization status; no physical backing identifier goes on wire.
Deterministic allocation, frames, calls, scopes and lifecycle effects
still run in the ordinary VM from the bound image. The terminal records
the independent outcome, charged steps, scheduler ticks, actual collection
count and heap peak. Trap, unsupported paths and incomplete capture
cannot seal a successful normal-completion archive.

At most one exact bounded native cohort in this policy supplies the same
Selected/Block/field rows that Reference would produce, including each
real q1 poll. Its entire journal group is reserved while native loans are
still revocable. A short group capacity declines the whole grant, checks
the preserved heap and queue, then stops this capture without spending, or
canonically proceeding past, that denied cut. With all owners sealed, the
only commit point is publication of the entire matching journal group
before the native release command. There is no rollback after accepting a
physical effect and no duplicate ordinary callback during native
retirement. Pre- and post-wave execution record through the ordinary
authority on the same timeline.

Fresh one-worker Reference recomputes the complete trace from the
original image, without starting native workers or reading any tape value
as a guest input. Wrong early or later effect records fail before their
associated heap setter, not before unrelated earlier legitimate work.
The compiled opt/no-opt fixture checks a real contiguous native group,
ordinary prefix and suffix, independent byte-identical recordings,
ready/field/terminal mismatches, and a denied group whose three actual
initialized field words remain unchanged. Claims are confined to this
strict closed profile; arbitrary managed data, unsupported effects and
general multicore replay remain outside it.

#### Two distinct sealed waves on one timeline

A separate private manifest binds exactly two W3 native writer groups
with genuine canonical Reference retirement between them. The original
one-wave manifest, event encoding and replay remain unchanged. This new
policy neither changes worker admission nor infers a physical group from
a serial replay. Capture proves distinct actual grants, fixes each group's
first journal ordinal, exact charged step interval, and preceding ordinary
block count while the group is revocable, and accepts its journal
publication only at that exact still-live frontier. A second adjacent
native opportunity simply takes the ordinary path until there has been
an actual separately retired Reference block. Both groups use the same
sequencer, same typed canonical cut, and unchanged no-wait sealed
publication barrier. The private v2 archive binds start and end evidence
to the group sequence, actual canonical choice and the independently
counted closing block and charged span. Replay independently validates
three distinct logical tasks, consecutive ticks and stable ready count,
one matching initialized private read/write pair per task, legal polls and
at least one actual intervening ordinary block. Markers are metadata only:
they never supply a guest value or choose the next runnable task.

A one-row-short **second** reservation does not roll back the first valid
journal group or its writes; it preserves the ordinary prefix and all
three actual initialized second-wave target words before aborting without
advancing the later charged step, writer grant, or journal ordinal. A
mismatched old word or missing final row of a later field event (including
a syntactically framed shortened capture) refuses before that actual
field store on Reference, not before unrelated earlier valid effects.
An actually truncated archive fails decode. The test independently
repeats both waves, verifies exact whole-run terminal and compiled
optimized/unoptimized behavior, and rejects attempts to use the other
manifest for either version. Host effects, more than two groups in this
profile, arbitrary traces, and public/default recording are not enabled.

#### Four owners and an actual change in the ready inventory

The separately manifested private v3 policy can admit exactly two
nonadjacent four-owner writer waves with different ready counts. It does
not reinterpret the original v1 or v2 policies, bytes or archive limits.
Both cut sizes must fit the already bounded journal and exact typed
effect proof before the irrevocable grant. An eligible-looking candidate
with the same ready inventory as the previously accepted wave simply
falls through the unchanged ordinary Reference path; it cannot serve as
v3's second proof or discharge the terminal requirement.

The ordinary source fixture uses four real task-local objects. Its parent
initially remains runnable while its children begin processing, and
later actually parks on Join while those same four children remain ready.
The first sealed wave starts with five runnable tasks and the second
with four. Capture and fresh W1 independently validate the actual full
Selected FIFO order/ready counts, each marker, all typed read/write
preimages and results, and the computed terminal accounting. The second
wave's malformed or truncated field event cannot publish that actual
effect, and a one-row-short reservation for it preserves all first-wave
writes and their committed prefix while leaving every second-wave target
unchanged. No input, choice or result from the archive drives guest
execution. This is a private host-free normal-completion compatibility
profile, not a generalized native recording mode or capacity claim.

### Sender-first observable rendezvous (internal Reference only)

The closed sender-first V1 policy adds two V5 phases, SendWait and
HandoffReceive, under a separately identified host-free manifest. It
admits only ordinary signed-i32 unbuffered blocking channel operations
where the sender parks before the receiver executes. It does not change
previous observable policies or private writer manifests. Scope
cancellation, select, buffered/try/close operations, host activity and
resident worker execution are outside this profile.

In the real scheduler exit, the Reference owner stages the sender FIFO
successor and wait-map node, or the exact runnable successor for a
receiver completing the oldest sender. It does so before consuming
record/replay authorization or changing the resume PC and wait/wake
state. SendWait binds stable channel, the exact task and wait generation,
scheduler tick and computed scalar. HandoffReceive rechecks the live
sender, registration, context, queue position and saved result slot;
its payload comes from the real parked sender, never the tape. The
checked canonical reverse-handoff tail writes the sender's outcome and
receiver's stash, preserving the original FIFO and event order. This
authority interval has no attached observers, managed allocations,
resident wakes or externally callable guest code. An unavailable
journal slot or mismatch abandons the run before the associated
registration or handoff; preceding ordinary evaluation and earlier
valid exchanges are not undone. Only a computed matching terminal with
drained wait registrations and a real completed handoff can seal.

The intended installed test compiles the same ordinary scope/spawn
source in optimized and unoptimized modes, records a two-round exchange
to disk, and runs independent cold one-worker Reference replay. Short or
logically corrupted later records must leave an absent new registration
or the unchanged exact parked sender and receiver stash respectively.
This is an implementation/test contract, not qualification of general
V5, native channel publication, cancellation or external replay.

### Shared Reference rendezvous publication

Forward HandoffSend and reverse HandoffReceive now use one lexical
PreparedRendezvous authority transaction. Both verify the live plain FIFO
head, wait registration, suspended destination and absence from the ready
queue, then build the exact runnable successor before reserving a record or
validating a replay row. The active resume cursor and result, parked wake
result, stash, registration and runnable queue are published only in the
authorized interval. That interval uses the original directional tails
and swaps the prepared queue rather than growing it; it does not grant
a native wake token. Ordinary unrecorded channels and the wait-arm, close
and cancellation policies retain their distinct canonical paths.

Forward bad-record and short-capacity checks inspect the real parked
receiver's FIFO entry, registration, result and stash across refusal.
The existing reverse cold replay checks the analogous live sender and
unpublished receiver stash. Neither the event format nor policy manifests
change; this is not native recording or general replay.

### Strict coordinator wake reservation

The internal ParallelWorkers wake permit closes the gap between checking
a parked claim and notifying it. The coordinator construction thread is
the only minting/settling authority; only one move-only permit is live at
a time. Under the coordinator mutex, reservation validates the exact
already-parked task incarnation, tenure and wait operation, then excludes
competing notify and cooperative cancel for that operation. It does not
change FIFO contents or publish result/heap state. A dropped unsealed
permit restores the old notification path. After sealing, the authority
must explicitly settle; it may certify that no effect was published and
abort, or publish readiness using the existing intrusive queue without
allocation. No callback or effect runs under the coordinator mutex.

Terminal stop revokes an unsealed permit. If stop follows seal, it does
not reclaim the exact parked slot before authority settlement; publication
returns SuppressedByStop and does not allow new custody or enqueue after
stop. Caller-owned payload teardown must be downstream of settlement.
Neither coordinator destruction with a live permit nor abandoning a
sealed permit is a substitute for settlement. Existing legacy/strict
notification, including a notification retained during Parking, is
unchanged without a permit. This is a coordinator prerequisite only; no
VM, journal, capture or replay calls this permit API.

### Reserved resident forward send

The existing unrecorded ReadySend path may reserve the wake of an
already parked ordinary signed-i32 receiver. The authority confirms that
physical frame loans are back, holds the heap authority lease, and
verifies the exact prepared wait/predecessor, suspended result slot and
park revision, and staged runnable successor. It takes and seals the
coordinator permit before changing the exit cursor, unlinking the
receiver or writing stash/results. The canonical handoff initializes the
receiver's result and spends that exact wait before the sealed native
enqueue. Stale or stopped authorization refuses before these changes;
there is no retry through ordinary notify. A deliberate open revocation
in the diagnostic runs ordinary notification only after observing the
same unmodified parked receiver and live wait.

Retained/detached peer processing, legacy trace-driven task execution
and all other channel operations keep their previous route. In this cut,
terminal stop cannot intervene while the advancing authority holds the
lexical permit; suppression is not a VM wake. No trace format, default
scheduler or broader native recording behavior changes.

The refusal regression briefly holds a test-only open permit for the
actual target wait. The real second reservation call must then refuse.
After revoking the diagnostic permit, the authority verifies the same
live parked FIFO, frame value and initialization, stash, wake provenance
and ready state, and faults before the first send publishes. This tests
an API refusal, not a simulated terminal stop or a stale proposal in
preparation.

The same restricted resident authority can reserve the complement:
an ordinary active receive on an open unbuffered signed-i32 channel
whose eligible FIFO head is already a strictly parked producer. The
typed offer remains in its actual suspended task until exact wake
authorization. The shared preparation verifies the sender/receiver
direction, outcome slot, wait generation and owner, active frame and
staged ready order; the reserved reverse commit installs the active
stash and the producer's canonical result before native publication.
A real denied API reservation leaves both result slots, the producer's
offer and parked state, the receiver's stash, and FIFO/ready state
unchanged before faulting. Unsupported directions, buffered/try
operations and observer/legacy/retained-peer routes stay on their old
paths. This is not a new recording or scheduler policy.

### Exact strict park permit (coordinator prerequisite)

One authority-owned move-only ParkReservation pins the existing running
worker claim and reserves a never-reused native operation identity. This
does not release physical custody, expose a ClaimWait, or change a FIFO.
A refused reserve or seal authorizes no guest change; an open permit
may be destroyed or explicitly revoked. The ordinary arm, completion,
yield and generic park commit cannot take over the same permit. The
existing reversible injection batch and this park permit are mutually
exclusive.

Seal exposes the exact native wait identity while the old worker still
owns the frame. Producer notification or cooperative cancel may latch,
but no queue entry or new claim is possible until the authority has
published the suspended frame/roots and committed. An explicitly aborted
unsignalled seal restores the prior coordinator slot fields without
rewinding its operation identity. After a signal wins, abort is refused:
the caller must finish the already-authorized no-grow commit. Abandoning
a sealed token is an invariant violation. Terminal stop before seal
precludes seal and leaves the old owner available for cleanup after
abort; stop after seal cannot reclaim the in-flight slot until exact
settlement, which never enqueues after stop. A signal that won before
stop is suppressed by the normal terminal rule. The coordinator does
not commit language close/cancel, carry logical trace ordinals, take VM
roots, or authorize any actual VM park in this change.

The coordinator permit is used by one existing unrecorded ordinary
resident operation: a valid blocking signed-i32 send that finds an
open unbuffered channel without a receiver. The advancing authority
checks the exact active frame, result slot, owner and heap/root custody,
stages a bounded sender FIFO successor, then obtains and seals the
native permit before changing cursor, frames, task wait metadata or FIFO.
The sealed interval moves the exact continuation into the task and
publishes its resident park receipt before directly committing the
native slot. No worker callback runs in this interval. Terminal stop and
other VM operations cannot enter the single-authority interval;
unexpected native readiness/suppression here is not a successful VM
park. Unsupported, retained-peer, observer and legacy tape paths are
unchanged. There is no provider delivery or tape ordinal in this path.

The installed mixed FIFO source exercises actual prepared parks and
genuine later receive, cancel and close; API refusal and open revocation
inspect the still-owned live frame/result and preallocated FIFO before
faulting or using the existing canonical route. An exact budget trap
after park drains a genuinely parked sender without waking it. The
separate coordinator tests cover concurrent early signal and stop;
the VM regression does not simulate an illegal reentrant stop.
