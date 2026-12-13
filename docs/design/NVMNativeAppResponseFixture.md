# Native readiness at the isolated App response boundary

This Linux test fixture makes an actual SDK-compiled bodyless App wait on a
native socket without adding any capability or host import. The only gated
operation is the existing, version-checked HTTP response provider returned by
the BodylessApp allowlist. It still validates and commits the response on the
owning request execution. No App can select the endpoint, access a socket
handle, issue DNS or connect calls, or send arbitrary readiness packets.

The isolated provider fixture creates a private nonblocking AF_UNIX
sequenced-packet pair after its single-threaded parent prepares the App bytes.
A second fixture explicitly supplies that same gate to the local NWM2 worker
loop. The owner multiplexes it with the existing control channel and wake
descriptor, so the compiled App actually parks and resumes in the worker.
Neither fixture is the installed prepared activation, an NWM2 wire extension,
a sandbox test, or a new server option. The socket transports fixed-size metadata, not requests or
HTTP content. It identifies the deferred operation by socket-local
generation and host request sequence. The owner validates size, version and
identity, drops retired generations, and consumes bounded batches without
calling application code. It gives RequestReadiness a wake hint; the
existing request dispatcher and pending queue retain authority over delivery.
A ticket revokes its generation when the operation settles or is destroyed.
Owned copies of deferred arguments and the number of admitted operations
have independent bounds. Capacity refusal returns the standard Busy error.

## Prepared-worker integration gate

The installed experimental activation currently pins a sealed image, verifies
the bodyless profile with an in-memory startup check, and assumes no
additional inherited provider handles. This fixture does not relax that
contract: installed call sites never supply the test gate. Adopting a
native provider there would additionally require an explicit reviewed
profile and confinement policy for its file descriptors. In the opt-in fixture
the worker polls the socket alongside the existing control channel and mailbox. The owner must process validated NWM2 deadline
and cancellation transitions before committing an unstarted response; a
native readiness packet is not permission to send after expiry. It must
revoke the exact owner receipt before calling Dispatch.cancel, before
releasing or reusing the request, and preserve per-execution reference
readiness and delivery order when several notices
are captured together. The existing prepared startup check stays ungated.
A hint can be latched before the deadline yet still be pending at the
next execution turn. Revocation prevents that hint from committing the App
response during the usual ready-before-cancel probe. It does not roll back
a response already committed before expiry. Replay continues to use
recorded provider effects, not the native gate.

The paired local-worker lifecycle fixture acknowledges that native packets
were physically queued, holds their observation, expires two requests under
one supervisor deadline, and closes an independently supervised peer while
its App is parked. The surviving peer drains expired frames as stale and
serves a new slot generation. The worker verifies no owner tokens,
operation receipts, watch routes or native file descriptors remain before
reporting completion. A separate abrupt worker-loss check exercises the
existing HTTP writer's single failure reply after reaping. Its extra ack
socket is test-only and is not inherited by the installed prepared worker.
