# Host writer mailbox for multiplexed requests

This is the host-side contract for wiring the experimental worker to
[the existing HTTP host](../runtime/ServerHost.md). It does not enable a
listener mode. The first integration should serve trusted bodyless GETs
with one fixed-length buffered response. Keep the existing request path
and deployed worker protocol as the defaults.

## Ownership and routing

| Component | Exclusive responsibility |
| --- | --- |
| Connection responder | HTTP admission, trusted request construction, absolute host deadline, response policy, client writer and cancellation callback. |
| Host reactor | Worker readiness, NWM2 packet I/O and sequencing, association of worker slots with admitted requests, and process supervision. |
| Worker | Local request execution, per-request providers, buffered result, and teardown acknowledgement. |
| Mailbox | Bounded request and response handoff, cancellation state, completion notification, and explicit accounting. |

A responder creates a fresh mailbox handle only after passing normal
host/route/method/capability checks. The reactor never borrows the
connection's `RequestBody`, `RequestHead`, `ResponseWriter` or stack. A
submission owns a copy of approved metadata, deadline and admission
lease. A response contains checked status, headers and body bytes only.
The owner takes that value, releases the mailbox lock, checks its
deadline, and calls the existing writer. The reactor never calls that
writer or invokes application or connection callbacks.

Use three separate identities:

- Host request ID for logs and connection-level accounting.
- Mailbox slot and generation for responder/reactor handoffs and the
  cancellation capability. A reusable slot is not itself an identity.
- Worker process incarnation plus NWM2 slot and generation for replies
  and provider completions. A worker restart invalidates all of its old
  routing entries, even if the next process uses the same numeric slots.

Validate the complete worker key before looking up a mailbox handle;
validate the complete mailbox key before committing state. A late worker
reply, callback or diagnostic must not reach a reused slot or a different
connection.

## Handoff and cancellation

1. Reserve request/byte capacity and prepare the request record. Install
   the cancellation callback outside mailbox locks. On HTTP/2 this can
   invoke the callback immediately if the stream was already reset.
2. Publish the prepared record to a bounded reactor queue only if not
   cancelled, drained or expired. Failed publication gives the existing
   admission lease back to its owner and starts no work.
3. The reactor checks the authoritative host deadline again when it
   assigns the stream, using a fresh permitted worker deadline grant.
   It copies only allowed metadata and retains the worker association
   until the physical slot has been released or the process is reaped.
4. The reactor validates and buffers a terminal worker reply. It
   publishes at most one terminal result under the mailbox lock and
   notifies the responder. A peer's `Head` is not proof of completion.
5. The responder takes the result at most once. Cancellation or expiry
   before the host commits the response prevents success from reaching
   the writer. Once the writer has started sending, the host owns
   transport failure/close, not an attempted replacement success.
6. Clear the existing writer callback outside mailbox locks. Keep the
   cancellation handle valid independently of the writer and thread.
   Retire the generation only after writer references and physical
   worker records are released.

The callback may run under the HTTP/2 connection mutex, including while
it is being installed. It must only record cancellation for the exact
mailbox generation and signal the owner/reactor. It must not write to a
socket, wait for capacity, call the writer, or call a provider. Use a
small checked state transition with a bounded lock followed by
notification. Neither the reactor nor the responder may acquire a
connection lock while holding a mailbox lock. The responder's
condition-variable wait must check the state predicate under the same
lock as the transition; a reset racing registration must wake or be
observed before sleeping.

Logical cancellation, completed response, and physical cleanup are
different events. A cancelled request can stop waiting immediately, but
a sent provider operation still consumes capacity until its reply,
verified cancellation acknowledgement or worker failure. Do not retry a
possibly executed assignment. Failure to allocate diagnostics must not
stop cleanup or preserve an unreachable admission lease.

## Limits, deadlines and shutdown

Reuse the host's S-1, S-3 and per-client admission contracts. The mailbox
must not become an additional invisible unbounded queue. Reserve
separate bytes and item credits for queued metadata, the in-flight
worker assignment, buffered response bytes and outbound/received
transport state. Move the response credit with its payload until the
writer consumes or discards it. Reserve the measured W1 reply cap before
a response can exceed it. Count disconnected, timed-out, rejected,
failed and completed work separately.

The host owns the deadline from the request head, including all time
spent in admission and the reactor queue. If it cannot publish or
assign the record before the deadline, there is no VM execution. A
validated local worker deadline may be earlier, never later than the
host grant. Before response commitment and before any deferred client
write, the owner rechecks the host deadline. A timed-out live request
gets the existing timeout outcome where the socket still permits it.
A dead connection does not receive a replacement response.

The finite experimental NWM2 anchor bank is not a production renewal
mechanism. Until a supported fresh grant is available, do not admit
additional timed work to that worker. Expired or rejected grants cannot
be retried on another worker if execution was not conclusively unstarted.

On drain, close admission atomically and wake queued responders.
Allow admitted requests to complete under their original deadlines and
the service drain deadline. At that deadline, detach client writers,
cancel the remaining scopes, and have the supervisor reap workers
that cannot finish. Existing in-flight HTTP response counting must
remain independent of an assigned worker's cleanup lease. A malformed
connection revokes only that worker's dispatch mappings; other workers'
mailboxes continue.

## First qualification

- A fake writer records the exact owning thread, with a reset callback
  that runs while the connection mutex is held. The reactor must not
  call the writer, and neither lock direction may deadlock.
- Race reset-before-publish, reset-before-wait, timeout-vs-terminal-commit,
  and worker exit-vs-reply. Exactly one client terminal result is chosen,
  and cancellation must not free physical capacity prematurely.
- A stalled writer cannot fill a global response queue past its budget or
  block an unrelated worker completion. An out-of-order reply cannot cross
  worker incarnations or mailbox generations.
- For the real HTTP fixture, verify default v1 unconditionally. The
  experimental listener, when implemented, must prove same-image output,
  actual concurrent admission, deadline/close/drain behavior, startup
  identity verification, policy refusal and resource accounting. A
  compile-only listener switch or a loopback test that bypasses the HTTP
  owner is not qualification.

## Test-only checkpoint

`HttpWriterMailbox` implements the bounded handoff, writer commit and
generation checks. `serve_bodyless_mailbox` uses an existing
`http::ResponseWriter` exclusively on its responder thread and maintains
separate ready-result and writer-commit states. A reset observed between
taking a result and writer commitment revokes it. Logical response and
worker cleanup do not free the same credit: the mailbox slot is recycled
only after both responder detach and physical acknowledgement or
confirmed process loss.

The SDK fixture uses real `http::serve_tcp_connection` over localhost,
a dedicated host reactor owning only mailbox/eventfd and NWM2 worker
transport, and an independently spawned worker process running the
compiled bodyless App image. The fixture deliberately withholds BodyEnd
on two assignments already committed to the worker. That makes capacity
pressure and cancellation reproducible without sleeping inside the App.
It verifies overload 503, real TCP reset, deadline 504, a concurrently
unaffected 200 with the exact App body and content type, and worker-loss
502 only after reaping. It also checks stale mailbox completions after
slot reuse, no output on an already-reset writer, correct writer thread,
and a revoked result between take and commit. The ordinary CLI v1
parity test still runs with the same SDK image.

This is not an installed listener mode. The fixture has no credentials,
production provider routing, TLS, HTTP/2 transport qualification, worker
pool or arbitrary streaming. A Linux responder can detect a definite
TCP socket failure via a bounded readiness check in the fixture;
normal HTTP/1 does not promise a cancellation callback, and a peer
half-close alone is not interpreted as cancellation. Production
integration still needs the established Host route/admission/writer
policies, authenticated worker/image negotiation and deployment isolation,
plus complete shutdown and resource validation. Failed or ambiguous
committed worker work is never replayed.

### Prepared worker activation

The Linux test can start the actual `neura-server-host` executable through
its private prepared-worker entry instead of the fixture executable. This
entry is not a listener or a supported user-facing mode. The supervisor
supplies its own trusted executable and a reviewed SHA-256 pin. A pin
identifies approved bytes; it does not attest runtime safety or take the
place of signing and deployment policy.

The supervisor takes a size-bounded snapshot of a regular file, verifies
the pin, seals the snapshot against writing and resizing, and passes only
that descriptor and a dedicated AF_UNIX stream. On supported Linux/glibc,
`posix_spawn` file actions give the child null standard streams and use
`closefrom` after the two intended descriptor mappings. No ambient
environment is inherited. The child independently closes every descriptor
above the two approved fds, requires Linux null stdio and marks the
approved descriptors close-on-exec. It checks its supervisor socket and
parent, requires the image seals and matching digest, applies the
existing worker confinement protections (and checks they took effect),
verifies the App ABI, and runs a bounded, isolated App startup check
requiring a complete empty 204 and a successful VM exit.

The startup Ready includes a fixed protocol/profile marker and the exact
image digest. The supervisor accepts it only with Linux kernel
`SCM_CREDENTIALS` matching the actual directly spawned PID and the
expected UID/GID. The socketpair's creator identity alone is not
sufficient to authenticate the child's reply. Readiness has a bounded
deadline, the child aborts on unsupported input, and the supervisor owns
its exact-PID reaping. Real requests still require bounded NWM2
transport and a subsequent valid deadline anchor on the same channel.

Tests verify wrong pins and unsupported-but-pinned images are rejected,
an otherwise-valid Ready sent by a grandchild is not authenticated,
an unrelated inheritable descriptor is closed, and a live loopback
HTTP mailbox produces the expected App response after changing the
original pathname. The worker can use only the verified sealed snapshot.
This proves a local lifecycle mechanism, not tenant sandboxing, TLS
termination, production provider policy, or an enabled HTTP route.
The process is deliberately finite and this activation path fails closed
when the required spawn, sealing, credentials or confinement facilities
are unavailable.

Before running the App startup check, the prepared worker installs a
Linux TSYNC seccomp allowlist on supported x86-64 and little-endian
AArch64. The policy permits anonymous non-executable memory, clock,
basic synchronization and process exit; the existing AF_UNIX socket
can receive or send to its connected peer, and the existing eventfd can
be read or signaled. The worker checks kernel denials for file opening,
Internet-socket creation and exec. No general open, socket creation,
connect, exec, descriptor transfer, filesystem traversal or runtime
code generation is allowed in the App phase. Setup still loads an
explicitly approved image and builds immutable metadata before this
filter; the policy is not a general tenant sandbox or a loader audit.

The supervisor rejects a non-default or auto-reaping SIGCHLD policy.
The existing v1 Host reaper and Linux zygote wait only for their exact
registered PIDs. The prepared child is not registered with either.
The caller must never race its exact-PID wait with a global
`waitpid(-1)` or transfer the child to a second reaper. A direct-entry
fixture passes a deliberately inheritable extra fd without supervisor
closefrom and verifies it is closed before Ready.

## Prepared-process supervisor

Linux's internal `PreparedMuxSupervisor` composes the bounded mailbox with
the authenticated App bootstrap and the NWM2 stream controller. Construction
validates configuration and synchronously authenticates both the ready
marker and the first deadline-anchor bank before an embedding listener can
use the mailbox. It pins a single reviewed image into a sealed descriptor
for the supervisor lifetime. A replacement executes from that exact pin
even if the original pathname disappears; changing the image requires
building and qualifying a new supervisor.

One owner thread exclusively pumps and reaps at most one prepared process
at a time. It does not hold client sockets, an HTTP writer, or credentials.
The process-local stream generation and the generation-tagged mailbox
assignment are separate identities. The owner reserves a finite anchor
per assignment, reduces the original elapsed deadline, and never retries
after a locally committed Assign. When the anchor bank is retired, the
owner stops assigning to that incarnation, completes its existing
streams, then reaps it before replacing it. Idle retirements do not cause
an endless warm-spawn cycle. A failed connection releases physical
assignments only after the owned child has exited or been terminated and
reaped. Unassigned queued work can be handled by a fresh authenticated
worker; startup failure closes admission. This policy is not automatic
request retry or exactly-once external execution.

Drain atomically prevents new mailbox admission and rejects queued work.
A committed cancellation has a bounded physical-cleanup grace; a worker
that cannot acknowledge in time is terminated rather than retaining slots
indefinitely. Such loss can also fail other admitted work in that process.
Existing physical work can finish until the drain cutoff; anything left
is terminated and reaped before its capacity is returned. Replacement
activation is synchronous on the owner thread and separately bounded by up
to two seconds. Drain cancels the readiness and deadline-anchor waits;
an unadopted child is reaped before returning. No application work from a
replacement can be admitted once drain starts. This is not a full service
readiness or health API.

The runtime test uses a real Linux loopback HTTP responder and starts the
actual host worker executable, checks finite admission, original approved
bytes after the source pathname is removed, exact independent responses,
finite-capacity rollover, worker loss, and drain/reaping. The native host has a separately enabled Linux-only plain loopback
HTTP/1 route. Its same-owner socket observation never reads application
data to detect disconnection and distinguishes a request send half-close
from TCP failure. In the limited mode, the mailbox lease is the entire
host/client request-admission lease; it is neither released early at
responder detach nor duplicated by the v1 S-1/S-3 machinery. Unsupported
features fail preflight before bind. The default v1 listener still follows
its existing policy. See [Server Host](../runtime/ServerHost.md) for the
preview's explicit bounds and exclusions.

## Prepared App internal counters

The internal Linux prepared supervisor exposes a **read-only** numeric
snapshot to its owner. The v1 path, installed metrics endpoints and
export configuration do not change. Other mailbox instances do not
collect these counters unless their internal constructor opts in.
There are no request IDs, bodies, headers, routes, connection labels
or per-client entries in the snapshot, and no exporter or user callback
runs in a responder or under the mailbox lock.

For mailbox admissions, an accepted attempt is a reservation committed
to a prepared slot, not an HTTP 200 or a queued wire assignment.
Refusals are classified once at the layer and reason that refused
admission: deadline elapsed, request size, budget, drain, or no reusable
slot. A rejection before the request reaches the mailbox is not a
mailbox refusal. Capacity can refuse via budget before the slot scan;
a coincident drain does not retroactively change the reason.

The mailbox gauges are mutually exclusive: prepared; queued; physically
owned by the reactor (active); complete but still held by the responder
(awaiting writer). At every unsaturated mailbox snapshot, accepted
equals released plus the sum of those four live gauges. Detached but
not yet acknowledged or reaped work remains active and consumes
capacity. Drain closes new admission, moves queued work to terminal
delivery, and does not count an active credit as released.

Both latency histograms are fixed-size non-cumulative buckets up to
1, 5, 25, 100, 500 and 1,000 ms, plus overflow, measured in truncated
whole microseconds. The writer-decision histogram measures time from
admission to an actual writer commitment (including rejection,
timeout or disconnect outcomes that make it through that boundary),
not peer response receipt. The credit-lifetime histogram measures
admission through physical cleanup and writer detachment, including
slots released without any writer decision. It records one sample per
released credit. The time source is the mailbox monotonic clock. Counters
saturate and mark the snapshot if exact count conservation is no
longer available; they never wrap.

Process generation and confirmed reap totals are separately sampled
supervisor events. They can lag a live mailbox snapshot; compare
cross-layer conservation only after quiescing and joining. The existing
PID-bearing status remains a test diagnostic and is deliberately not
part of the new numeric snapshot. No internal count should be called
total HTTP goodput, readiness, or production telemetry.

Tests check queue, active, drain and reaping against synthetic bounded
reservations and real loopback child workers. They check exact count
and histogram conservation after finite overload and shutdown. A
snapshot consumer, production task diagnostics, OpenTelemetry export
and production telemetry qualification are not implemented here.
