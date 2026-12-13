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

## Dynamic loopback fixture

A separate Linux test executable uses the real HTTP/1 listener, TCP
connection owner and bounded HTTP writer mailbox to drive a single
validated SDK App heap. The App's two lanes await host assignment
without predeclaring a request count. Each lane spawns and joins a fresh
structured task per request. The guest stays parked when no ingress is
available; accepting new HTTP input wakes the sole owner through the
mailbox, rather than creating an OS thread to represent a VM task.

The fixture uses two physical scoped routes and a total mailbox capacity
of three, which bounds the combined active and queued requests. The
owner pairs each mailbox generation to an exact per-scope registry key.
It never receives a client socket or an HTTP writer. Per-request status
and buffered text are delivered back to the owning responder only
after scoped completion. Credit for a detached responder remains tied
to its physical scope until cleanup. Socket resets and deadlines revoke
the scope, not the persistent heap or another request. A trapped VM is
destroyed before its outstanding physical mailbox assignments are
completed as failed. On drain the mailbox closes admission, existing
physical work may finish up to the cutoff, and idle receive calls return
an error that ends their service lanes.

The loopback test waits for actual VM lane readiness before binding. It
verifies successive requests over the same HTTP keep-alive connection,
independent requests sharing the selected guarded state, TCP half-close,
one queued request plus explicit 503 overload, TCP reset cancellation,
a 504 under the original deadline, reuse without a predefined count,
and cancellation of an active request during drain. A separate fault
case stages a guest reply, traps the shared VM, and checks both still
owned HTTP requests fail with 502 rather than leaking that success.

This executable is a fixture, not an installed host or a security
sandbox. The socket-owning front end and the VM owner are different
threads in its dedicated test process; they are not separate OS
workers. It handles only the exact locally built SDK binding profile,
with no credentials, native providers, TLS, replay or other external
effects. A real deployment must put application execution behind a
validated OS boundary, define all requested provider and ingress
policies, and replace the fixture's aggregate execution/lifetime bounds
with a production lifecycle. The installed serial-bodyless preview is
unchanged.
