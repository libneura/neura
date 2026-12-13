# Native readiness at the isolated App response boundary

This Linux test fixture makes an actual SDK-compiled bodyless App wait on a
native socket without adding any capability or host import. The only gated
operation is the existing, version-checked HTTP response provider returned by
the BodylessApp allowlist. It still validates and commits the response on the
owning request execution. No App can select the endpoint, access a socket
handle, issue DNS or connect calls, or send arbitrary readiness packets.

A fixture child creates a private nonblocking AF_UNIX sequenced-packet pair
after a single-threaded parent has prepared the App bytes. This is not the
installed prepared worker, an NWM2 protocol extension, a sandbox test, or a
new server option. The socket transports fixed-size metadata, not requests or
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
contract. Adopting a native provider there requires an explicit reviewed
profile and an owner loop that watches the private socket alongside the
control channel and mailbox. The owner must process validated NWM2 deadline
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
