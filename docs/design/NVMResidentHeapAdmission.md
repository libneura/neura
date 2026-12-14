# ResidentScope heap-authority seam

The internal ResidentScope dispatcher uses one strict worker claim and
a synchronous mailbox per graph. A scalar worker can briefly own the
actual FrameStack. The reference authority waits for its return,
restores that frame, and retires the exact root packet before a real
allocation, collection, result commit, or task transition. Numeric graph
evaluation does not invoke the managed allocator.

Running a second task's borrowed frame while the reference authority
allocates would invalidate that ownership model. In particular, an
already busy physical worker must not acquire or impersonate the
next queued task's canonical scheduler claim. A forced collection
during the current mailbox borrow would not be a legitimate program
safepoint.

## Separated access modes

`ResidentHeapAccess` is a reusable single-authority, one-resident
guard. Only its bound authority may acquire heap access or issue
tickets. The native enrollment is thread-bound and has its own
lifetime; an unrelated thread cannot acquire either worker tenure.
The canonical authority may nest an allocation receipt with the
collection receipt triggered by that allocation.

A frame loan follows **offered → owned → returned → retired**. All
three live stages exclude authority heap access. An unclaimed offer
may be revoked; that enters the returned state but still excludes the
heap. The caller must restore the actual frame, then retire the ticket.
A worker returning, failing to start, or leaving its enrollment
does not itself reopen the heap. Admission is checked before allocation
or collection effects, not after publishing a managed object.

The independent detached ticket instead carries a bounded sealed copy
of Boolean, signed-integer or unsigned-integer operands, verified by
the authority against the loaded image. A worker receives no original
frame, Heap object, managed-object reference or heap lease, and the
canonical task remains on the reference-ready queue. It can calculate
from the copy while the reference authority retains heap authority.
It is one resident's speculative receipt, not a scheduler Claim.
Scopes with more than one eligible candidate may not infer execution
order from which detached computation completes first.

Every ticket includes one run, monotonic issuance, and the source
task, readiness generation, frame epoch, function and block. A
detached result may be considered only after the exact ticket returns
and the authoritative source is revalidated. A stale result can be
discarded without writing any frame. The caller must separately
validate types, real queue selection, remaining budgets, graph exit,
traps and the real semantic commit. This guard does not commit results.

## Integration order

1. In ResidentScope's existing synchronous frame handoff, issue the
   frame loan before moving any frame storage. Claim it only in the
   enrolled worker with the current strict claim. Restore the real
   frame and retire its root packet before relinquishing the loan.
   Refuse allocator and collector entry before any side effect
   if authority heap permission is absent.
2. At a real authoritative allocation exit, allow a separately
   validated pure scalar copy from an eligible queued task. Do not
   lend its frame or canonical scheduler claim. The actual authority
   allocation is still the only way to trigger GC in this experiment;
   no artificial sweep or extra runtime work is a qualification.
3. Verify natural allocation/GC, exact source revalidation, stale
   and revoked result rejection, trap parity, and join/drain behavior
   on the actual internal dispatcher before coupling output to a
   later canonical turn. Default scheduling and all existing
   feature-exclusion rules remain in place.

The current guard test uses one real enrolled native thread and an
actual managed Heap allocation bracketed by pure work on a sealed
copy. Offered, owned, returned-but-not-restored, and revoked frame
loans all reject before a heap handle is minted. The test does not
install the guard into ResidentScope or exercise a VM collection;
it does not qualify general parallel mutation or concurrent GC.

## Existing one-resident attachment

The internal ResidentScope path enrolls its actual mailbox thread and
binds the canonical authority to the thread starting the execution.
It offers a loan for each already-published frame packet. Its native
claim verifies the current strict task claim before taking that loan.
After the existing synchronous graph mailbox returns, the authority
restores the exact frame, retires its root packet, and finally retires
the loan. Detached tickets are not used by this dispatcher.

The object's canonical allocation path and nested serial collection
each check heap permission before changing the heap. The SDK pressure
fixture drives ordinary allocation and collection, compares exact
collections and outcomes with the reference path, and exercises
handle exhaustion. A foreign thread cannot advance a live execution
before the established authority's next turn. This remains a
one-worker internal reference-authority mode, with no native access to
a shared heap and no new allocation or collection policy.

## Paired frame loans

The independent W2 handoff profile enrolls exactly two distinct
physical worker indices under one authority. It does not use one
heap gate per lane: that would allow one gate to incorrectly approve
an allocation while the other held a raw frame.

Both exact offers are checked and published under the same mutex, or
neither is published. A ready offer names its physical index; an
enrollment cannot claim the other worker's ticket even if it has
the complete numeric source stamp. One returned (or revoked) loan
does not admit heap access while the other is outstanding. The
authority must restore both real frames and retire both root
packets, then retire the ordered pair together. There is no partial
frame retirement or copied-input mode under W2.

The paired guard fixture uses two real workers and an actual Heap.
It covers partial enrollment, duplicate task identity, wrong worker,
stale generation, partial return, one-side revocation with the other
worker still owning its frame, and refusal before any new handle
is minted. It does not attach W2 to the VM; it preserves the current
W1 dispatcher and leaves runtime overlap to a separate qualification.
