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
