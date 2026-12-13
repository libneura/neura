# Concurrent edge cards: a bounded SATB prerequisite

The edge-card component validates the handoff needed for a helper
to traverse a graph while its authority continues to change edges. It is
never authorizes reclamation. An explicitly opted-in VM shadow test uses
it alongside the normal collector; all default modes remain unchanged.
No performance improvement is claimed.

The existing background mark verifier copies a bounded whole graph at a
safepoint and compares a helper's mark with the serial collector. Native
block release moves deletion work off the authority after the serial
sweep detaches dead storage. Neither does live concurrent marking. The
typed mutation journal is an overwrite diagnostic, not a synchronization
barrier for a helper reading raw object fields or list storage. An epoch
it rejects must not be treated as covered.

## Ownership and epoch cut

One authority publishes complete rows of typed, numeric references. Rows
have stable, non-recycled identities and at most 16 edges. Nil and
expired issued identities do not mark a live target; unissued identities
are refused. The authority's root packet and highest issued identity
define the cut. The helper starts from that bounded packet; no graph
row is read or copied by `begin`. Each row is locked independently. The
first mutation or retirement of an included row in the epoch saves that
row's previous version before updating its current version. Further
changes in that epoch do not overwrite that saved view. New identities
lie beyond the cut. The helper reads the saved version or the
still-original current version while holding the same lock. It keeps
only the small copied row after releasing the row lock. This serializes
an individual edge handoff, not the mutator or the graph traversal.

The lock order is helper job then one card; no program callback, blocking
I/O, allocation, or wait on another card runs while a card lock is held.
The owner does not hold a card lock when cancelling or taking a result.
A completed or cancelled helper retains neither its backing graph nor
private scratch, even if stale tickets survive. A result has no sweep
authority. It represents the graph at the epoch cut, not the current
reachable set or more recently published roots.

## Bounds and integration gates

One live epoch per index, at most 4,096 cards, 1,024 root entries, and 64
card visits per helper call. Card capacity and worker scratch are
provisioned before use. Old rows occupy a fixed per-card reserve and only
changed cards receive a before image. Completion polling does not wait
for a worker batch. Cancellation makes the ticket unusable and fences
the current bounded batch; this is not a wall-clock guarantee. Capacity
or edge-width refusal cancels an active job. Any unrepresented mutation
path must explicitly invalidate the epoch before execution proceeds
without its barrier. No partial mark is usable after cancellation.

A native fixture drives actual Neura `Heap` object stores and a physical
object free, using explicit typed barriers in the fixture. A live
helper must still recover the old typed path without touching freed
storage. A scalar word equal to a real handle must not become an edge.
The fixture also exercises differential graphs, epochs, and hard
cancellation. There are no production heap wrappers in this change.

A future VM embedding needs a complete, single-owner typed edge tracker
for initialization, all stores and bulk mutation paths, aliasing,
retirement, and scheduler-owned edges; an exact execution root packet
including in-flight builders and runtime continuations; accounting for
new allocations, policy on weak/soft references and resource limits;
and a final safepoint protocol with a serial fallback. Native writes and
callback/transfer paths must be excluded until they have independently
verified coverage. This index cannot manufacture that coverage or claim
that an arbitrary heap is concurrently collectible.

## Experimental VM shadow verifier

Use `neura-run --tier=0 --jit=off --gpu=off --gc=verify-concurrent-object-mark IMAGE`.
Only one direct live run is supported. Recording, replay, daemon dispatch,
fleet runs, scoped App budgets, observable streams, scheduler event observers,
compiled execution tiers and AOT code,
and foreign providers are refused. The
loader's verified image must use the listed Tier-0 object operations and
immutable startup arguments. The scheduler allowlist is limited to
structured scopes and ordinary joins of child tasks with scalar inputs
or verified fieldless closure envelopes, and scalar return values.
A fieldless envelope may have no descendant layout with fields. Channel, guards, timeouts, started I/O, object transfer,
region operations, aliases, soft references, and mutable collections are
not covered. Unsupported image operations fail explicitly. Exhausting
the diagnostic index or root budget cancels it and leaves normal
serial execution unchanged.

Canonical object publication, typed WriteField, FreeObject and actual
serial sweep retirement update the bounded card index. Existing typed
serial root traversal supplies the epoch root packet; the real serial
mark bits before sweep are the comparison oracle. No edge snapshot is
built at this boundary. Each unvisited card is read by a native helper
under one small card lock. For positive evidence only, the verifier
lets the helper read a card and pauses it outside graph locks until a
real typed VM mutation gives it permission to continue. It reports
matched old-cut marks, copied before-images, child-task mutation
overlap, suspended task-frame roots, and fallbacks.

The annotated verifier is deliberately not a throughput or pause
benchmark: it still runs the real serial collection, paces diagnostic
work, and can wait for an earlier verifier batch. It neither enables
concurrent sweep nor proves support for arbitrary native or concurrent
VM mutation. The SDK test compares identical program results and VM
statistics with serial-only execution, proves an actual child task
writes during a verified epoch with suspended roots, and verifies that
unsupported operations and hard bounds cannot yield a partial GC result.
