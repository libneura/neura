# H1 managed-root ownership at an ordinary host completion

When a provider delivers a value, the provider owns only copied
`HostValue` data. The reference VM owner converts that data into managed
objects on its own thread. Each object already built during a recursive
conversion is a temporary strong root until its parent is published. A
later text allocation can collect while those references exist only in
the conversion's temporary vector. A provider must not hold a
`Heap::Ref`, a frame address or a managed handle to implement this path.

A plain joining parent is parked on a **numeric task ID**, not a heap
object. Its suspended frame retains its typed managed values. Its child's
finished typed result remains rooted in the existing task record until
destination assignment and scope retirement. The reference owner alone
writes the destination frame. This experiment does not change join wait,
wake, assignment, cancellation, or retirement ordering.

The opt-in VM root audit (`NEURA_VERIFY_VM_ROOTS=1`) has a narrower
native Tier-0 addition (`NEURA_VERIFY_H1_HOST_ROOTS=1`, `--jit=off`).
It looks for a real ordinary overlapping host completion, at a normal
serial allocation safepoint, while its actual parent is parked on that
child's plain join. The normal request map entry is already consumed.
The borrowed conversion authority is the exact task, scope, request
sequence and import, tied to the still-suspended `HostWait` continuation
before delivery makes it runnable. No other request can reuse it.
The borrow ends after frame commit, or while unwinding a conversion
trap. It is not a persistent pointer or side effect capability.

At a witnessed cut, three bounded root packets distinguish the parked
parent's frame, the provider-conversion temporaries and the remaining
authority roots. Other scheduler and global roots remain separate.
A helper claims and returns copies of the two published numeric identifier
packets without borrowing actual frames or values. The production serial
mark/sweep takes the exact registry span; re-reading the original
temporary vector or either frame is not a fallback. It must agree
with the pre-sweep root-audit reachability walk. The audit additionally
requires both parent-only and provider-only roots and rejects stale
task/scope/sequence origins and retired packet tickets.

The fixture binds a normal typed local pending provider, advances real
structured tasks, and compares identical output, execution step and
collection counts for good and malformed responses. It tests stale
delivery before conversion, reuse after, and borrow destruction both
on success and on a conversion trap. No delivery thread accesses the
VM. Started requests, native callbacks, aliased storage at the cut and
live soft-cell eviction are outside this profile; started replies
ordinarily remain unmanaged until Take. Build-time refusal tests cover
started requests and incompatible runtime profiles. There is no
cross-worker managed heap or concurrent sweep in this change.

## Persistent custody before the completion

The private native Tier-0 fixture can also select
`NEURA_VERIFY_H1_PERSISTENT_HOSTWAIT=1` with both audits. On an ordinary
overlapping host wait, a per-run owner
publishes the typed root packet alongside the real wait registration,
then takes custody of the parked frames **before emitting the host
request to the provider**. The task record's frame storage is empty
until the authoritative owner accepts the matching host completion.
Provider code still has only host data and a request identity.

The owner holds at most four packets of up to 256 typed roots each.
If publication cannot represent the complete frame, the original
serial continuation stays in the task table. An actual collection
uses the published packets plus disjoint ordinary roots for serial
marking. A separate audit reads the held frame under the reference
owner and checks both the packet contents and surviving handles. It
is not an alternate source of roots for that collection.

On exact completion claim, the authority restores the frame before
retiring its packet, without a safepoint between the two. Recursive
host-value conversion can then allocate normally. Whole-run trap
or destruction restores and retires outstanding packets before
ordinary cleanup. Neither an old request nor an old packet
generation can reattach a frame.

This profile deliberately excludes started requests, timer objects,
other scheduler objects, native execution, explicit regions,
aliased storage, soft references, scoped App credits and tracing
hooks. Fleet admission rejects the experimental profile before the
member starts or acquires a root packet; ordinary fleet runs are
unchanged. It does not add a worker, move heap objects or sweep from a
concurrent mark. It exercises a real shared-heap root handoff on
the reference scheduler; parallel mutators still require their
own safepoint, publication and revocation proofs.

The capacity test holds five ordinary provider waits simultaneously.
The first four use published custody, the fifth uses its canonical
continuation, and the scheduler collects while all five are parked.
Real provider readiness is delivered in reverse order. A subsequent
wait reuses the slot of a retired packet and verifies the old ticket
cannot claim the fresh occupant. The test also rejects old public
completion sequences when a fresh request is resident and checks
that every retained frame supplies its own managed value after
collection and resume.

### Structured cancellation and deadlines

A scope cancellation revokes the App-facing permission immediately,
but does not destroy its suspended task or erase the canonical
request registration. A matching response must still write the original
frame and let the task observe cancellation at a legal boundary.
Keep the published typed roots until the owner accepts that one
response. A copied terminal provider result is not managed root
storage, even if already physically detached from the provider.

The fixture compares explicit cancellation with virtual scope
expiry, including the last time tick before expiry. Both use the
real pending-operation lifecycle. If a response was already ready, it
wins the final readiness check and is consumed as success;
otherwise the provider reports the ordinary cancellation error.
The fixture withholds only copied host data after owner cleanup and
observes real collections with revoked scopes still rooted until
their response commits. It rejects stale/duplicate delivery and late
provider notification. No general timer inventory, trace format or
stock default changes.

## Natural collection with actual resident scalar workers

A separate opt-in proof extends the existing overlapping scalar
escrow. A resident claims a real copied scalar graph job, enrolls
before evaluation and publishes its complete immutable numeric root
view at its first actual graph checkpoint. The resident's real
FrameStack remains in authority-owned escrow. The resident never
dereferences that stack, the managed heap or the provider.

While the gate is closed, another real reference task advances
normally. A natural allocation can invoke serial GC. The collector
checks the stable native ticket and escrow generation for each
parked resident. It takes the real root-registry lease and marks
from resident packets plus the other ordinary sources, without
marking a duplicate copy from the parked escrow table. An
independent serial frame/graph oracle checks the complete survivor
set and identifies managed objects that would become unreachable
without the resident publications. Region allocations alone do
not qualify that reachability witness.

Only after the real sweep lease is retired can a resident re-enter
and continue its copied work. The gate opens before any ordinary
dispatch needs a held claim, after the bounded diagnostic wait,
or on rollback. Declined graph work or incompatible heap state
does not qualify a resident collection. Neither the production
collector default nor language-level scheduling order changes.
True parallel managed mutation still requires authoritative
stack/register root publication, barriers and lifetime validation
on every participating tier.

The fixture suite qualifies two resident workers with the original
authority pressure shape and four/eight with a separate matched
eight-child shape. Its shorter transient allocations preserve the
same 900-cell ceiling. With eight children, only the parent can
own an allocating turn while all eight worker slots can be
physically checked in. All widths compare against the unchanged
serial reference with that width's own image and the same
heap, scheduling, and execution limits. This is correctness
coverage, not parallel GC throughput evidence.
