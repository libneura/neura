# Owning native mailboxes for detached scalar turns

This internal building block does not change the interpreter dispatcher.
The canonical scheduler still owns task choices, task credits, roots,
managed frames, effects, and replay. There is no public or default mode.

A local fragment admits bounded, compiler-decoded numeric NVR blocks,
copies the eligible code once, and captures only explicitly typed scalar
slots. The worker owns local slots, initialization flags, cursor, scratch
and a private step allowance. It evaluates the same checked graph kernel
as the VM, resolves simultaneous writes against the old local state, and
reports the actual selected exits and local stop. Polls, traps and credit
boundaries do not spend or publish canonical VM actions. No managed
payload, active VM frame, authority scratch, channel or provider is in a
command. Unsupported block shapes are refused; an edge that leaves the
frozen fragment is a boundary, not permission to execute more bytecode.

The transport has one owning command and returned-result slot per lane.
The authority binds a stream incarnation, lane and nonrepeating serial,
and the ticket also carries the task/continuation source. No live task may
occupy two lanes, even with a different continuation stamp. One lane's
completion is independently consumable; there is no all-worker wave.
Cancellation cannot recycle a running lane before acknowledgment. Closing
rejects new work, suppresses unreturned results, and joins the started
workers; an already returned result remains consumable. Worker code
receives an owned command, not a reference to a submitting stack lambda.

The first executable acceptance gate compares two ordinary compiled
numeric bodies and a real two-block local continuation with independent
reference steps, including selected exits, local cursor/state, and exact
private stop. A deterministic held second lane proves independent
completion without relying on wall time. Its runner latch is only a test
instrument, not part of the reusable transport.

Remaining integration: connect the existing resident dispatcher's scalar
capture and normal canonical receipt/credit validation to these slots,
and prove an actual selected task progresses without waiting for unrelated
native work. This building block does not move or mutate actual managed
frames, establish collector handshakes, or prove a general parallel VM.

## Narrow asynchronous VM witness

An additional, explicit ReadySend test opt-in replaces the synchronous peer
preview for this witness only. The authority prepares an ordinary signed-32
unbuffered Send, snapshots only initialized scalar slots of the existing
runnable head, and offers one owning mailbox command without moving the
canonical frame, pinning heap custody, taking the FIFO, or issuing a strict
task claim. The real parked receiver is delivered/woken before the outstanding
command need publish a result. No normal authority wait occurs in this Send.

Only the immediately following actual canonical choice may consume the row,
under its fresh strict tenure and ordinary block entry/charge. The capsule
reports the exact checked input/output wires from one interpreter attempt;
the VM compares initialized scalar bits and wire inputs, rederives the
selector, and uses its existing normal scalar Continue commit. A wait for
the result is permitted **only for the already-selected identical task**;
no unrelated task command is drained as part of Send or FIFO selection.

A separate test controller releases the native result after observing both
the actual Send/wake and a held mailbox worker. These events need not arrive
in that order. This establishes nonblocking authority progression, not
simultaneous graph execution. A spoiled next-task identity, stale tenure,
ordinary slice return, credit stop or prior trap refuses publication. On an
API return the authority cancels/discards the packet without waiting;
shutdown closes admission and joins the resident before releasing its
owned mailbox. A late result is acknowledged, not retired. This adds
neither a default nor a broad asynchronous typed replay profile; it is not
a throughput result or a managed-frame migration.

## Reversible scalar cell port

The detached interpreter passes each NVR block's simultaneous writes
through a numeric cell port. The existing private Arena port cannot refuse
a previously verified assignment, and its original Stop behavior remains
unchanged. An independently owned port must match the exact captured
numeric/initialized preimage before execution. A port that cannot admit a
whole batch reports WriteRefused; it does not publish a program fault.

The standalone two-lane write lease model guards two distinct noncopyable
fixed scalar arenas. Each native owner may read/write only its exact
lane under the current acquisition; no pointer, reference slot or frame
header enters the capability. A bounded per-cell first-write journal
preserves both the previous raw word and the initialization flag. Journal
space and every target/type are validated before any block writes. The VM
authority cannot observe either arena until both workers return and it
explicitly settles the exact grant. A failed, abandoned or exhausted lane
prevents Commit; rollback restores both arenas and versions, while success
advances both revisions. The owner may decline an unclaimed lane on abort,
but a running owner still has to return before rollback or reuse. Stale
receipts cannot claim or settle a later epoch.

This contract owns its model storage and has no special permission to write
a real run's FrameStack, control shared roots or invoke providers. The next
integration must prove typed frame/claim ownership, canonical budget and
ordered retirement. No scheduler or trace mode is changed by this model.

### Direct numeric FrameStack window

A separate direct internal probe covers the next storage boundary, without
connecting it to ResidentScope or any actual scheduling decision. It moves
two real FrameStack allocations out of their authority owners under one
ResidentHeapAccess batch. Each worker's exact ticket and strict Claim
expose only that frame's slot words and initialization flags through the
same cell port and bounded undo code. Neither physical frame headers nor the
interpreter's authoritative PC, logical charges, heap or scheduler are
worker inputs. The two-row probe uses real NVR graph execution and checks
that the second row reads the immediately preceding in-place write.
No frame contents are mirrored; only dirty words/flags are journaled.

This window admits exactly one frame with a wholly numeric typed layout.
It refuses any managed slot (even unset), nonnumeric or invalid initialized
word, outstanding scope-local frame budget, open region, hook or native
caller metadata. This strict subset has no managed frame roots to publish.
The offered batch fences shared heap authority until both native workers
return and the authority restores both original arena owners. No
collection is allowed during the borrow; this probe checks the guard,
not execution of a production GC. An exhausted later row cannot commit
the earlier private row or the other frame; the pair is restored from its
journal after the mailbox drains. Normal scheduling, replay compatibility
and actual guest credit/commit integration are still separate gates.

### Internal q1 numeric poll adoption

The opt-in C++ experiment has no CLI/default or recording/replay policy.
It recognizes two already-live ordinary spawned tasks on the exact
canonical FIFO: active A's typed numeric top row must end in its q1 poll
or a checked trap, and next B must have a two-row nonpolling numeric
prefix. Neither the scheduler nor either worker may inspect managed
objects or execute effects during the loan. The single existing resident
arbiter seals two actual, independently owned FrameStacks and their typed
root packets; only the integer/boolean top windows are writable. Outer
compiler-spawn closure frames, headers, roots and task scopes stay fixed.

The order is select A without charging, capture both exact initialized
preimages, check capacity for one A row and two B rows, reserve the
reversible B FIFO ticket, run the prevalidated rows on the two real
resident workers, and drain. The numeric kernel reads every input and
selected assignment RHS before publishing a whole row into its private
frame. B's words and initialization flags are always restored before A
can publish. Failed work undoes both frames, restores their typed roots,
and returns the unspent B grant in the original FIFO position; the
ordinary path reproduces any A trap. Successful work retains only A's
proved physical writes, begins and charges A once, and uses the shared
canonical Continue tail without rereading its RHS. Only a real A yield
and the fresh exact B receipt may authorize B, whose already-resolved
numeric writes are applied once at their canonical block charges, without
recalculating the output or moving any poll. B's next ordinary poll still
executes canonically. A stale B result leaves B's exact original raw
continuation and credits untouched.

This profile rejects task dumps, block/scheduler/host observers, App
accounting, per-frame and live scope budgets, overlapping effects and
recording/replay. No collection runs during native custody; after both
returns the authority checks the original typed wrapper root identities.
The experiment does not prove general multicore scope support, enable
parallel heap mutation, or claim an application throughput improvement.
