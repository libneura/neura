# Prepared App host: native readiness boundary and fault matrix

The experimental trusted-pinned App route binds the exact BodylessApp
provider profile. It does not grant App code access to DNS, sockets, files,
arbitrary native code, or the local native-response test gate. Its prepared
worker starts from a sealed, owner-approved image, then confines itself to
its validated protocol channel and known wake descriptor. Do not make the
test-gate socket available by changing that descriptor policy.

| Boundary | Actual test | Expected outcome |
| --- | --- | --- |
| Native TCP import in a trusted-pinned App | Compile a real SDK App that would connect to a test-owned loopback probe; launch the actual prepared option with the image's exact SHA-256. | Reject before starting an HTTP listener or declaring readiness; the probe sees no connection. |
| Existing core host I/O on the real route | Use two actual HTTP/1.1 clients on the owner-bound loopback listener. Keep one verified TCP connection while the finite worker drains and is replaced. | Responses are request-specific and independent; the same HTTP connection remains healthy across the reaped worker generation. |
| Kernel confinement over normal rollover | Read protection flags only for the exact worker owned by the test host before and after replacement. | Both generations set no-new-privileges and use seccomp filter mode; when available, the worker has an additional filter relative to its host. |
| Request identity during worker rollover | Read the canonical request ID before and after verifying worker replacement and reaping. | The host prefix remains identical and the ordinal increases; no old-generation response reaches the live request. |
| Closing the other stock peer and draining | Retire the other HTTP connection, issue a new request on the surviving connection, then drain the host. | The survivor gets its own response, and the host exits after reaping the worker. The existing prepared-host test separately forces an admitted peer reset and checks physical credit, kill/reap, and recovery. |
| Native hint latched before cancellation, or unread after deadline or worker loss | Not reachable through the installed prepared profile. Exercise this only in the local NWM2 worker with explicit test-owned gate and acknowledgement handles. | Revoke the exact owner before cancellation, discard stale receipt generations, and verify releases without allowing a late response; the installed refusal test must still pass. |

The normal-path tests use the actual native host and supervisor, not the
local test worker or a synthetic HTTP response. The native test fixture's
loss and cancellation evidence is not a claim that those native handles
are available to an installed App. Adopting one requires a separate review
of descriptor provenance, confinement, I/O ownership, deadline and replay
semantics. No whitelist or installed provider change is needed for the
structural refusal test.
