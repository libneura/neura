# Resident scope: prepared delivery to an ordinary FIFO receiver

`ResidentScopeReadySend` is a private Tier-0 proof using the existing one-worker
resident runner. It does not change the CLI, the reference scheduler, buffering,
or the semantics of ordinary channel operations. There is no throughput claim.
It uses the ordinary compiled `Sender<int>.send` wrapper, not a new bytecode
operation or an optimized replacement channel.

## Commit boundary

The sender is already selected and its step is already charged when the
authority resolves the real exit operands. Before it advances the PC or
writes any exit value, it may prepare a delivery to the existing FIFO head.
Preparation only applies to an assignment-free `ChannelSend` on an open,
zero-capacity signed-32 channel with no buffered data or queued senders. The
head must be an ordinary `Receiving` task with the exact park tick, object,
suspended frame, destination, and live strict wait receipt. Both contexts
must be uncancelled for preparation. The victim must not already be runnable.
The authority prebuilds its exact runnable successor with the receiver
appended to the tail. Any refusal leaves the actual operation to the usual VM.

The lexical prepared receipt cannot cross the scheduler operation. The actual
ordinary direct handoff consumes the head, stashes the scalar, writes the
parked outcome, installs the staged runnable order, and notifies the exact
strict wake. It cannot allocate in this interval and wakes only once. The
receiver is never loaned while waiting. The worker has published/returned its
actual rooted frame before the authority reads a field, stages the queue, or
commits the handoff. No sender PC, channel, shared heap, task record or queue
is owned by the worker. Existing Send/Receive/Wake order is maintained by the
shared handoff routine. Observer callbacks and alternative authorities are
excluded in this profile. No message or heap cells are charged on direct
delivery; unrelated canonical checks and accounting remain in force.

## Explicit measurement boundary

The fixture ties a real rooted native arithmetic result to the source slot of
the actual polled call, then to the actual wrapper parameter used by the raw
channel exit. A single canonical interface-tag read may occur between the
numeric write and the call; the real wrapper field read remains authoritative.
Provenance is validated by exact same sender claim/tick, frame/PC and operand
identity, not just equality of integer values or execution of an empty wrapper
graph. This provenance is diagnostic, not authorization to send. It does not
retain a different task's native outputs across the operation.

The differential tests cover a ready FIFO with two parked receivers, negative
and positive native-produced scalars, injected stale preparation, blocked
senders and reverse rendezvous, cancellation/close, arithmetic failure, and
an exact step ceiling. They compare the observable result, trap, FIFO schedule,
steps, resource use and legacy trace to the ordinary reference run. The test
uses ordinary optimized and unoptimized installed SDK compilation.
Neither the typed FIFO nor the typed Spawn/Close replay profile admits this
mode. A dedicated typed semantic handoff event is future work.

## One same-advance pending turn

An independent, explicit test opt-in on the existing q1 mode permits two
resident lanes. At an admitted ready send, the authority may preview one
non-polling numeric block of the *already runnable* FIFO head, not the
receiver. The preview uses the same prepared reduction packet as the W1/W3
reducers. Its arena and root ticket return before the send; the reversible
queue claim is restored to the original physical FIFO, with its tenure
consumed. The normal logical queue was never changed.

The actual checked handoff seals the detached result. Only the first later
canonical choice can admit it, for the same scope, dormant site, and exact
new strict tenure. The ordinary block entry still charges the real step and
checks the frame inputs and limits. That selected block may consume the saved
numeric graph outputs rather than run the graph again; the original exit
commit still runs. Loss of the candidate never prevents ordinary dispatch
and never refunds a charge. A different choice, bad tenure, earlier trap or
budget, collector epoch change, unsupported sender epilogue, and API return
all expire it. The basic ready-send mode has no pending slot enabled.

The ordinary proof uses two distinct tasks plus a parked third receiver and
shows the exact sender wake before the peer's genuinely selected retirement.
It is **not** simultaneous shared-effect execution, full scheduler
qualification, typed replay of the new operation, or a performance result.

## Blocking Join uses the same pending turn

A ready Send and an ordinary blocking Join are narrow authority adapters to
the same preparation, sealing, deferred choice, and retirement mechanism.
Join requires the exact scoped, joinable signed-32 child already at the
runnable head. Neither an immediate Join nor one with another runnable head
previews work. A canceled scope only disables the preview; it does not change
ordinary Join's uncancellable semantics.

The ordinary Join publishes its real suspended parent frame and strict wait.
Only step/park/scope/child/destination and exact live wait identity can seal
the detached row. The parent does not run again until the normal child
terminal path writes the result and wakes that same wait. A diagnostic copy
of the wait can correlate the actual return slot, scalar result and wake
with the earlier consumed row within the same advance; it cannot notify a
waiter or write a frame. Simply previewing or applying a row never signals a
Join. In one control a later real child trap leaves the parent unwoken even
though the saved first row was used successfully.
