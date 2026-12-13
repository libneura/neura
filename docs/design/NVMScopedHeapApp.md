# Scoped host ownership in one App heap

This internal reference-scheduler experiment is distinct from the trusted
request-isolated Linux preview and the
[versioned scalar staging root](NVMVersionedAppRoot.md). Its fixture runs
a genuine compiled SDK App in **one** NVM execution. Overlapping request
tasks have separate structured lifetimes and private App request objects;
they share one explicitly selected managed `Guarded<Count>` built by the
root. A later request in that same heap observes the retained state. This
is not a deployment switch, a general App API, or a dynamic HTTP service.

## Authority and ownership

The new opt-in query at a real host submission asks the reference
execution whether the task and sequence belong to its current parked
request. Only then does it return the structured scope that spawned that
task. The authority does not come from request bytes, a guest-supplied
token, or whichever lexical scope happened to open most recently. The
same query gates each completion; ordinary image, trace and worker-wire
formats are unchanged. Tier-zero and normal parked host requests are the
only supported profile. Started operations, unmanaged/native calls,
shadow execution, replay and arbitrary provider forwarding are excluded.

The separate owner-thread registry admits a bounded number of origin-form
targets, each with a finite original monotonic deadline. It binds a
request only once to an authoritative task/scope pair, and tracks
exactly one operation per admitted request. An in-memory completion
must match its request domain, slot, generation, task, scope, operation
category and actual VM sequence. A later operation cannot reuse an old
receipt, and guessed guest tokens confer no authority. Outstanding
replies occupy capacity through the end of the structured task and
until taken by the owner. A buffered response is not observable at
submission or when it is acknowledged by the provider.

The host can request cooperative cancellation of the exact verified
scope. A VM cancellation event settles its pending operation without
allowing a prior receipt to resume another scope. The owner must keep
pumping the execution to deliver deadlines. Scope expiration is not
an asynchronous destruction or a real-time bound. If the execution
traps, the registry refuses further work and discards unconsumed
responses and pending in-memory receipts. It does not claim rollback of
changes already made to shared application state. In the fixture the
controllable permit is awaited before entering the guard; the guard
never crosses a host call.

## Optional detached readiness fixture

A Linux test-only adapter also exercises the real application's exact
typed permit import with a shared eventfd and separately bounded physical
receipt credits. The owner checks the pending request's full identity and
original deadline at staging and commitment. Detached publishers receive
only one local completion capability: they cannot access the registry, VM,
request payload, or application heap. The owner processes one snapshot of
ready successes in host sequence order. Scope revocation, expiry, or a
fatal VM fault invalidates the logical route without returning physical
credit early; a later receipt only clears that credit. Capacity exhaustion
is a typed failure, not synchronous fallback. Only already-staged
physical permits remain eligible during the local drain grace period.
The finite cutoff closes the mailbox and invalidates the remaining
publishers. It neither
interrupts external syscalls nor rolls back application state.

This adapter refuses the synthetic clock used for replay fixtures and
does not expose a new import or an installed provider. Record/replay must
use logical commitment outcomes and must not run this physical adapter.

## Qualification boundary

The App uses the SDK's typed request object and a test-only binding
overlay. Installed `Std.App.Context.serve` remains one-shot and no public
runner installs these bindings. Only the direct spawned request task
may use this prototype's provider route. Routing from arbitrary
descendants, continuous request ingress, external providers and
side-effect retention, HTTP integration, isolation of arbitrary shared
App declarations, renewed budgets, and production supervision remain
separate work.

The executable test holds two requests concurrently and releases their
host completions out of order. It proves independent exact responses
from one heap, persistent selected state, rejection of fabricated,
cross-scope and obsolete receipts, slot reuse, cancellation and
expiration while another scope is permitted, closed admission during
drain, and fail-closed behavior after a real application trap. This is
not Java parity or production M7 qualification.
