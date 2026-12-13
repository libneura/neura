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

## Authenticated isolated fixture

A second Linux test executable can put that dynamic image in a separate
prepared App child. It reuses the sealed SHA-256-pinned image, authenticated
direct-PID readiness handshake, controlled descriptors, empty environment,
and unchanged App-phase seccomp filter. The distinct fixture profile has its
own readiness marker and requires the exact scoped SDK imports and two
distinct live, parked receive authorities before announcing readiness.
The shipped worker entry still refuses this profile. There is no added
installed or public service flag. The App runs only after restriction;
the initial verified-image loader remains in the trusted bootstrap.

The supervisor owns the real loopback HTTP connections and buffered
writer mailbox; the prepared child has only its local framed duplex
channel and permitted runtime descriptor. The child pairs each NWM2
stream generation with a real scoped request in one heap, validates the
single-use conservative deadline grant before App admission, and waits
for BodyEnd before starting a bodyless request. A cancelled request's
mailbox credit stays physical until its scoped App work ends and the
worker sends the terminal frame, or until process loss is confirmed by
reaping. The worker never receives client descriptors or credentials.
An EOF with live routed work is a failure, not a successful drain; an idle
supervisor close can end the waiting service lanes cleanly. To close an
active instance, the supervisor first stops mailbox admission, then sends
a typed drain on the reserved control stream. That acknowledgment is not a
request completion. Already-admitted scopes retain their original deadline
and ownership; only after they retire do the idle lanes close. The child
then waits for the supervisor's transmit half-close, which follows the
drain acknowledgment and retirement of all App frames and pending writes.
An advisory cancel cannot run into a premature clean worker exit. A
supervisor watchdog still reaps a non-cooperating child rather than
releasing live physical assignments prematurely.

The fixture supports rolling banks in the **same** authenticated process.
One bounded NWM2 stream slot is reserved solely for typed renew and drain
envelopes; its generations retire independently from the three App slots.
The supervisor never sends a new old-bank Assign after committing a renew
command and waits for the complete new-bank response before assigning again.
The child's already-admitted scopes keep their original deadlines; replies,
BodyEnd, and cancellation for them still flow. Each renewed bank contains
eight new monotonically allocated single-use anchors. An expired bank or
exhausted credit therefore pauses new admission until renewal rather than
cycling the App. Format and policy are selected by a distinct test-profile
readiness marker; neither the installed preview nor v1 receives that
control stream.

In each bank the child's clock sample happens before the supervisor
receives its complete bank. Subtracting this receipt time from the
original host deadline can only shorten the effective child deadline under
the same-kernel elapsed-rate contract. This avoids subtracting time after
the receipt twice. Route identity and deadline validation precede App
admission, and no anchor grants a new lease on work already in flight.

Isolated tests use one PID and heap for more than eight requests, keep
state on an unchanged HTTP keep-alive connection, renew with an active
scope, resume after real idle time beyond a bank's validity, revoke a TCP
reset, drain active work, and discard staged successes when a trapped
process is reaped. Before triggering the fatal case a fixture witness checks
that its peer's actual VM permit is still parked, rather than assuming that
separate HTTP connections are admitted in socket-connect order. A separately restarted child begins with fresh state.

There is no preset request count and no fixture-imposed fixed lifetime
for a healthy child, but this is still a bounded private reference
experiment. Aggregate VM step and heap bounds remain, the test supervisor
has a watchdog, and there is no renewable per-request execution budget,
package capability expansion, public configuration, durable state or
automatic request retry.

The isolated test can also hold a genuine locally queued notification for
the exact typed permit. This uses the same single eventfd registered
before seccomp, not a new descriptor, provider import, or thread in the
confined child. A distinct App scope witnesses the original parked permit
and readable eventfd before asking the supervisor to exercise expiry, a
TCP reset, drain, or guest failure. For live cancellation the child
validates the actual NWM2 cancellation before retiring the old physical
receipt. A later request proves the same bounded permit slot is available
without applying the old readiness to shared state. Drain closes the
physical mailbox; a failed child must be reaped before the supervisor
recovers capacity. A fresh authenticated child starts with no retained
permit credit or App state. No external I/O effects or replay are enabled
by these fixture controls.

## Reviewed App ABI prototype

The internal reviewed role can load a separately built App without
attaching the fixture's URL controls or detached receipt provider. Its
launcher self-executes only the dedicated embedding executable and
requires an already pinned, explicitly approved SHA-256. The child verifies
the sealed bytes, applies the NVR loader, and checks the closed scoped
profile before constructing its execution. Readiness authenticates the
exact child PID, digest, and reviewed role only after confinement and two
distinct live receive scopes. An image passing static checks is not
necessarily ready. The installed worker entry does not accept this role.

The private v1 bindings require each of these imports exactly once, with
the listed types and interface version 1. The import order is image-local.

| Operation | Parameters | Success | Error |
| --- | --- | --- | --- |
| `neura.service.scoped.receive` | none | `(uint64, string)` | `uint32` |
| `neura.service.scoped.permit` | `uint64` | no value | `uint32` |
| `neura.service.scoped.respond` | `uint64, uint32, string` | no value | `uint32` |

The profile requires verified task metadata, explicitly admits only
known scheduler operations, and excludes foreign bindings, timers,
started host operations, select, and nested parallel work. The operation
types do not give the guest routing authority: the runtime still validates
the exact live structured scope, receipt and buffered reply on each call.
Ordinary URL input cannot hold a provider, act as a witness, or enter the
supervisor's separate authenticated control stream.

A second SDK App with different shared state exercises the reviewed role,
including ordinary responses to the fixture's reserved-looking URLs,
rolling deadline banks, and bounded drain and reap. Additional SDK images
exercise refusal of the serial ABI, a wrong permit width, timer operations,
and a structurally eligible image with only one ready scope. These SDK
bindings are still installed only in a private test overlay. There is no
new shipped module, user-facing deployment mode, untrusted-image guarantee,
or production M7 qualification. Aggregate execution budgets and existing
process constraints still apply.

### Internal request step ceiling

The reviewed profile reserves an independent allowance when its owner
delivers an admitted Receive. The reservation must match the typed
Receive import, exact parked host sequence, and a dedicated spawn scope
with one live child at admission. An obsolete, repeated, or nested grant
cannot refresh an allowance. The fixed ledger has eight entries, reserved
before guest evaluation starts. A reservation survives parking and
cancellation and releases only when its structured scope closes.

The VM charges logical blocks and built-in kernel costs before executing
the charged operation. A task's descendants inherit the same ceiling;
later admitted scopes get independent allowances. An idle wait uses no
logical steps. Supervisor or App-root work outside a request's structured
ancestry still counts toward the unchanged cumulative run ceiling, and
wall time, memory and external resources are separate budgets. The
reviewed fixture enables 4,096 logical steps per request and retains the
2,000,000-step aggregate cap. Optimized, externally scheduled, shadow,
fleet, started-I/O and detached execution configurations cannot silently
select this budget profile.

The host stages its bounded Receive payload before reserving the allowance.
If copying that payload into the parked frame faults, the consumed receipt
is never reused and no guest step resumes.

### Cooperative exhaustion at parked checkpoints

The reviewed fixture carves a 512-step cleanup reserve out of the existing
4,096-step request ceiling. Ordinary work cannot spend that reserve. At
an authoritative parked Permit or Respond, the owner can withhold success
when ordinary allowance is within the configured checkpoint margin.
It checks the actual task, sequence, scope, registry receipt, and
deadline before cooperatively cancelling that scope. The real VM Cancel
event supplies the error, and staged replies are discarded. The private
bridge returns 503 after only the affected scope retires. Peers remain
eligible and a fresh scope receives its own allowance.

An authorized cancellation discards unused ordinary steps and opens at
most the reserved cleanup steps. Guest cancellation cannot open the
reserve. The VM does not asynchronously unwind frames, infer which
instructions are cleanup, or roll back committed App state. Work that
misses the supported checkpoint or exceeds its cleanup reserve traps
before the prohibited operation. The confined child is reaped before
the supervisor releases its physical assignments. Synthetic/replay
clocks cannot select this policy. Recovery at arbitrary instructions,
budget replay, renewable process-wide budgets and production
qualification remain separate work.
