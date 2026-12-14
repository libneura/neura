# Dispatching independent reference executions

Track A of the [scheduler design](NVMMulticoreScheduler.md) separates
parallelism **between** requests from parallel execution **within** a
request. `src/server/request_dispatcher.hpp` implements the former's
ownership protocol. It is an internal component, not a service mode or
security boundary. The [server host](../runtime/ServerHost.md#reusing-worker-processes)
still defaults to one process per request. Its opt-in process reuse is
sequential: `serve_assignment` destroys the run before renewing the channel.

## Ownership and admission

A dispatcher has a fixed slot table and a FIFO with one place per slot.
Admission reserves one `QueuedWork` [credit](NVMResourceBudgets.md) before
publication. Successful admission transfers sole ownership of a prepared
context. Refusal leaves it with the caller. Separate budgets must cover
context preparation, execution memory and physical provider operations.

The mutex serializes admission, queue membership, ownership handoff,
notifications, cancellation and the drain boundary. The only nested lock
is dispatcher then budget during commit. No budget path calls back into
dispatch. Execution, context destruction and credit release run outside
the dispatcher lock.

| Operation | Transition under the mutex |
| --- | --- |
| Admit | Assign a fresh identity and append to the FIFO unless draining or full. |
| Run one | Pop the head, mark running and issue a fresh turn ticket. The owner alone can touch the context. |
| Yield | Append to the tail, including when no other request is ready. |
| Park | Relinquish ownership. Park unless a notification arrived during the turn; in that case append once. |
| Notify | Check identity and turn. Latch while running, or enqueue a parked request. Reject stale or duplicate hints. |
| Cancel | Latch cancellation once. Wake a parked or parking owner to observe it at its next slice. |
| Finish or throw | Invalidate the identity, destroy the context, release the credit, then return the slot. Exceptions propagate. |
| Drain | Refuse new admission. Existing contexts remain counted through teardown. |

Tickets never hold the context. A ticket authorizes a **readiness hint**,
not an answer; each execution must check its own pending operations.
When parking again, arm a new ticket and recheck readiness before yielding.
A cancelled operation can still complete physically; never capture a raw
context pointer in its callback. Cancellation cannot override a result
already committed by the executing slice. No runnable work does not mean
the dispatcher is empty. During shutdown quiesce external producers and
workers before destroying the dispatcher.

## Integration gates

The `server-request-dispatcher` test parks two NVM executions on host
sequence zero and resumes them in reverse order. It also checks bounded
admission, credit return, cancellation, failure, fairness and early wakes.
This does not qualify multiplexed HTTP. The worker channel still carries
one assignment at a time, and synchronous provider calls can occupy a worker.
The runner accepts an execution-owned `RunLimits::task_dump` with a local sink.
That path does not install, replace or consume process signals. Existing
foreground invocations still use one process signal adapter; the asynchronous
handler only sets a process-lifetime flag and the VM writes at its normal
diagnostic boundary. Multiplexed workers will need independent sinks and a
supervisor policy for targeting requests. The HTTP worker has not changed mode.
Before routing traffic, establish request-tagged nonblocking transport and
provider queues, guarantee bounded slices across supported
tiers, and verify cancellation, recording, failure containment and
resource accounting. No benchmark or isolation claim follows from this
component test.

## Verified scoped asynchronous profile

`src/server/request_execution.hpp` steps a validated, trusted serial or task-enabled
image through `Execution::advance_slice`. Each request owns an NVM,
provider registry and service instances, one `PendingRequests` domain, a
clock, and an optional local diagnostic sink. It can share immutable image
metadata, not globals, heap cells, wait registrations or provider state.
The bridge selects reference-tier execution and positive step and heap
limits. A slice is a logical step budget, not a hard wall-time bound.
The task-enabled profile runs ordinary scoped spawn and join within each
reference execution. It enforces the NVM pending limit before submitting
a provider call. Each execution has its own sequence namespace. Delivery
to tasks occurs at the reference scheduler's Poll and Waiting events;
provider and scope cancellation use the existing driver semantics.
Timers/deadlines, select, nested Parallel.map, event-loop selection, native image bindings or
callbacks, and providers with background work are refused. The profile
has no trace/record/replay interface.

The provider must opt into the typed `begin_async` contract. Both
submission and attempts are nonblocking. An ordinary synchronous
`HostService::invoke` is never used as an async fallback. A provider can
answer immediately or supply a cancellable operation without independent timers. The external readiness token supplies its wait source; the owner
arms the current turn before polling, so early signals do not require a
new readiness edge. The signal handler for this token can run on an
ordinary producer thread, not in an asynchronous OS signal handler. It
does not hold its registration lock while notifying the dispatcher.

Logical cancellation asks the pending operation to clean up and retires
the request; it does not roll back committed external work. Provider work
that continues physically must detach using its own accounted resources
and cannot access the VM. A late notification holds only a readiness token,
not an execution. The host must establish bounded provider queues and a
dedicated wake policy for idle execution workers. The focused fixture runs independently parked serial and scoped
execution contexts against a test provider with another producer thread.
It verifies distinct results from overlapping calls with matching sequence
numbers in different contexts, early/spurious/stale wakes, scope and
execution cancellation, quota refusal and cleanup. It does not measure
HTTP throughput.

This profile is not a new CLI mode, HTTP configuration, security
sandbox or replacement for the existing worker wire protocol. Full HTTP
multiplexing still needs an execution ID in each assignment and subsequent
frame, per-execution flow control and deadlines, an I/O reactor with
descriptor/timer integration, cancellation and physical cleanup accounting,
provider affinity and pool review, a production isolation policy, and
request-scoped recording.

## Experimental multiplexed worker envelope

`src/server/worker_mux.hpp` is an independent codec and bounded, externally
serialized controller. It does not change the deployed worker wire v1. A
future transport must explicitly select the multiplexed protocol on an
authenticated dedicated channel before data frames, verify image/provider
identity, and fail closed rather than interpreting identity-less frames.
Startup checks remain separate from multiplexed assignments.

The wire header begins with `NWM2`, then a direction byte (1 host to worker,
2 worker to host), a little-endian 32-bit slot, 64-bit generation and 64-bit
sequence, three 64-bit deadline words (bound, time domain, identity),
followed by one existing worker frame including its length and kind. This
replaces the unshipped NWM1 preview; neither is the deployed worker v1. The receiver must check direction against its actual source. Each
slot starts at generation 1 and advances by exactly one on retirement.
Each direction has its own sequence starting at zero. Counters cannot wrap.
Provider calls have strictly increasing nonzero IDs within a generation.
Only a matching `Return` consumes an outstanding call; same IDs on different
streams or generations do not match.

The controller bounds stream count, queued bytes (including headers), queued
frame count, total body bytes in each direction, and outstanding calls per
stream. It checks declared lengths and observes exact FIFO on each flow.
When a frame returns Backpressure it has committed nothing; the transport
may retry it after freeing credits. Malformed packets return Protocol and
must fail the connection when received from a peer. A stale generation is
discarded, never routed to its replacement. `Done` requires both body ends
and no outstanding calls. An advisory `Cancel` does not free the slot or
undo external effects. A Cancel crossing an already committed Done is
ignored. Retirement requires terminal sequencing and drained controller
queues as well as caller-confirmed VM and provider cleanup.

The fixture drives two real independent VM contexts with interleaved frames
through the existing Assign/Head body codecs. It returns equal call IDs in
the opposite request order and retires one while the other is parked.
Separate tests cover byte/frame credits, retries, FIFO, malformed packet
refusal, cancellation crossing completion, and stale generations.

Remaining gates include negotiated admission, atomic owner handoff, partial
socket reads/writes, connection-level backpressure and fairness across
streams, request-tagged provider admission and physical cancellation, bounded
transport and consumed-frame storage, aborted partial-body and connection
handling, and integrated verification under the existing OS worker policy.
The queue controller does not solve head-of-line blocking on its own.

### Linux stream adapter

`WorkerMuxSocket` adds an opt-in adapter for an already connected Linux
stream descriptor. It owns the descriptor, marks it close-on-exec, and uses
nonblocking send and receive without process-wide SIGPIPE effects. Each pump
performs at most one syscall and transfers at most the configured bytes per
turn. A partial send keeps its cursor; a partial receive keeps its header or
payload. Coalesced packets remain in the socket until the current packet is
assembled and accepted. Identity and direction are checked before dispatch.

An endpoint admits an outgoing packet once, before writing any bytes. It
retains at most one encoded outgoing packet and one incoming packet within
the configured packet-byte cap, in addition to the protocol's admitted queue
bounds and OS buffering. A complete incoming packet held for Backpressure
must be retried after the consumer releases credits, not sent again. EINTR
is a retry, not loss of descriptor readiness. A malformed or truncated
stream closes the descriptor and invalidates the endpoint's staged queues.
The caller owns execution cancellation and provider cleanup after that
failure. No socket callback may access a context directly.

A local socketpair fixture checks actual short writes and EAGAIN, coalesced
input, ingress credit retry without replaying a frame, and connection-local
malformed input. It repeats the two-VM provider interleaving through both
socket endpoints rather than only a memory queue. There is no worker process
startup, handshake/negotiation, shared-service reactor policy, production
provider or HTTP connection routing behind this test.

### Isolated local worker-loop fixture

`WorkerMuxLoop` drives the socket adapter and scoped reference
`RequestExecution` through a single Linux poll loop. It watches the
socket and one eventfd mailbox; independently parked request contexts
publish a coalescing reactor hint after a valid dispatcher wake. Execution
turns and network pumps have bounded work. The supervisor's absolute
worker deadline bounds the loop, including shutdown on sockets that
stop making progress.

The worker shares one verified image. Every assignment owns an execution,
diagnostics policy, request-scoped provider state, Call identities and
outbound queue. The only bound service is an experimental signed-32-bit
input provider. Calls reserve a bounded per-request slot before they are
enqueued. Physical calls remain accounted after local cancellation until
their Returns arrive. Completion, advisory cancellation and overload get
separate terminal outcomes; Done waits for cleanup and a stream cannot
retire before its own terminal packet leaves the adapter. Draining after
a configured number of admissions refuses additional assignments and
allows accepted ones to finish. A malformed or disconnected channel
instead cancels active local executions and ends the worker loop.
External host effects are not rolled back.

The test launches a separate process with `posix_spawn` over an inherited
AF_UNIX endpoint and no ambient environment credentials. Two executions run
scoped tasks against identical request-local Call IDs. One completes from
out-of-order returns, the other cancels while host replies drain, and a third
receives a drain refusal. A separate process cancels an active execution on
malformed input. This is an OS process boundary, not a sandbox.

This local experiment accepts only bodyless assignments with explicitly
selected deadline semantics. It does not expose an HTTP service, negotiate NWM2, bind
production providers, verify tenant policy, implement general streaming
requests, or qualify production drain/replay semantics. Parent/worker
authentication, verified deployment image transfer, real service reactor
admission, operation deadlines, channel-loss policy for physical host work,
and sandbox supervision remain integration requirements. Legacy worker v1
and default deployment isolation are unchanged.

### Buffered Std.App compatibility checkpoint

The local worker also has a narrow App profile built on the same
`ApplicationServices` signatures, ordering checks, text/header validation
and response-size checks as the deployed worker. `BodylessAppExchange`
implements only in-memory assignment, empty-body reads and a bounded
complete response. It does not wrap arbitrary synchronous providers. The
profile binds a verified serial image against an explicit ABI allowlist
before it admits work. The recognized App log and console diagnostic
fallbacks are denied rather than forwarded into inherited streams.
No file, network, session, environment, SQL or native capability is bound.

This profile accepts only plain HTTP GET metadata, a small header
allowlist and body length zero. A timed assignment must carry a reviewed
monotonic/anchored bound; a legacy wall-clock field is never a bound by itself. It rejects
authorization/cookie and arbitrary additional headers rather than
forwarding them. The output profile accepts Content-Type and Cache-Control,
but not worker-specified HTTP framing or authentication fields. Streaming
response operations are explicitly unsupported. The request's reply is
committed to the experimental socket only after the VM both captures a
complete supported response and returns success. This does not promise
error or side-effect parity with the production worker.

The SDK parity test compiles one real `Std.App` image and runs it under the
normal `neura serve` v1 HTTP listener, then under the separate local NWM2
worker. Both concurrent request assignments return the same status,
Content-Type and exact body, proving request-local mutable globals for
this fixture. HTTP is not routed to NWM2 by the parity test.

Do not enable the App profile from the installed server until the host
owns reactor submissions and HTTP request completion safely. In particular,
the current host's connection handlers each own their request's worker
socket and deadline, while the NWM2 worker has one reactor. The worker
deadline gate below is not ownership of an HTTP writer or cancellation
on a deployed socket. A peer
must not be allowed to disable a normal HTTP deadline to make this preview
bind. Authentication/capability policy, streaming and shutdown still need
end-to-end tests before exposing any real listener option.


### Experimental elapsed deadlines

Deployment worker v1 keeps its existing timing and wire behavior. NWM2 has
an explicitly selected mode. Its separate Assign-only elapsed deadline does
not reinterpret SDK wall-clock metadata. Untimed mode rejects deadline
metadata or grants. Timed mode requires one correctly shaped, bounded grant.
All times use Linux CLOCK_MONOTONIC and do not count system suspension.

- Shared-epoch mode checks that the authenticated AF_UNIX stream peer and
  worker have the same Linux time namespace via their proc namespace
  device/inode, and checks that the grant names that namespace. Missing
  proc metadata, different namespaces, invalid clocks, and deadlines more
  than 30 seconds ahead are refused, with no downgrade to another mode.
  Linux virtualizes the epoch of CLOCK_MONOTONIC per time namespace; see
  [time_namespaces(7)](https://man7.org/linux/man-pages/man7/time_namespaces.7.html).
- Conservative mode is separately configured. Before any frames, the worker
  samples its monotonic clock and then announces eight single-use anchor
  tokens for this incarnation of the local socket. Their shared local
  sample expires after five seconds. After receiving a token, the trusted
  host samples its own monotonic clock, subtracts from its own absolute
  deadline, and sends only a positive remaining budget no larger than 30
  seconds. The worker adds this duration to its **earlier** anchor sample,
  never to packet arrival time. Because the worker's sample preceded the
  host's, an old anchor or delayed send can only shorten the budget. This
  assumes a trusted sender and two local clocks with the same elapsed
  rate on the same kernel, even when their namespace offsets differ. It
  does not support proxies, different machines or clock-rate conversion.
  Replayed, foreign, future or stale anchor uses and zero/oversized grants
  are rejected. There is no token refresh in this finite worker fixture.

A well-formed grant already expired at admission returns 504 without
starting a VM. The reactor waits until its earliest active request
deadline, then cancels the affected execution and drops unsent provider
work before another VM turn. A sent call retains its physical credit
until its matching Return or worker-level failure. A late Return cannot
resume the timed-out request, and other streams continue. A timeout before
response commitment replaces the staged response with 504; already sent
bytes cannot be retracted. The deployed HTTP host must still own its own
deadline, writer and cancellation decisions. The fixture assumes bounded,
cooperative execution slices, not hard real-time termination.

The Linux fixture checks whether its environment actually exposes shared
time namespaces, exercises fail-closed validation, then exercises the
conservative mode over a real worker socket. It delays an already queued
grant past the host deadline, returns 504 without App evaluation, observes
a timely SDK App peer's exact payload, and separately expires a scoped VM
with two already-issued provider calls while a peer finishes. A replayed
token is rejected and cancels the affected test worker. Shared-epoch
success requires a kernel/container exposing the corresponding namespace
metadata.


## Confined request-isolate dispatcher fixture

A distinct Linux test-only prepared role runs serial SDK App executions on
one worker thread. The normal per-request frames, globals, heap, relative
budget, provider bindings and pending operations are independent. The
worker reuses its existing prepared seccomp policy, sealed pinned image,
authenticated parent channel and registered eventfd; no new descriptor or
host capability is available to the App.

For this fixture alone the exact typed App Next call waits for a fixed
permission from the supervisor. Its request is published over the existing
framed channel only once the dispatcher has committed that isolate's
parked turn. A grant must match the exact route generation, call and
image-local VM host sequence; it cannot contain or select the App's
request payload. The normal bodyless provider owns that payload. Another
isolate can run while this one parks. Cancellation logically stops the
VM; the outstanding wire receipt remains physical until its reply
retires, and a completed obsolete generation cannot resume its replacement.

The SDK regression parks two isolates on one confined worker thread,
wakes them in reverse order, proves independent response/global state,
cancels one of a second pair, and exercises a delayed physical completion
and a stale generation behind a newly parked request. An incorrect
host sequence fails closed. This is not general asynchronous App I/O, a
production listener, a change to installed defaults, or qualification of
persistent request-isolate deployment.


## Initialized App startup data

A zygote reuses parsed image metadata, not an initialized application heap.
Each App still creates its own heap, globals and frames, and its compiler
entry blocks can run observable initialization. The first parked HTTP
receive is not a quiescent snapshot: a live continuation and provider remain.

The internal initialized-seed profile is a data-only A2 prerequisite.
An explicit opt-in pins an App image and a separate verified initializer
image, an exact i64-to-i64 function ordinal, configuration value and
epoch, and schema/evaluator revisions. The evaluator checks all reachable
calls and permits integer-only execution without imports, globals,
tasks, native bindings, mutable references, or state operations. Unused
diagnostic text literals in the SDK shell wrapper do not cross the
boundary. Bounded reference execution must complete and unwind before
there is any scalar to reuse. No process entry is invoked by implicit
choice, no arbitrary process memory is copied, and no handle or entropy
is kept.

The process-local seed cannot be bound to another App by accident; the
request constructor owns the exact image and per-request typed provider
which returns a scalar copy. A stale identity or disabled policy is
refused, and the caller may instead choose ordinary initialization.
Each App still executes its own startup and owns independent mutable
globals. The SDK fixture overlaps real request VMs and admits another
after completion, checking wide signed data, startup counts, and distinct
per-execution writes, alongside stale or ineligible rejection. The
installed App host, zygote and exec paths are unchanged. This is not
initialized-heap capture or a verified performance improvement.

### Internal supervised isolate lifecycle

The isolated-dispatch fixture can also run through the host-owned prepared
supervisor and bounded HTTP writer mailbox. The fixture uses a separate
authenticated self-exec role already refused by the installed worker. The
host accepts only the single fixed, route-tagged permission to run the
bound App Next operation; the fixture can hold that permission to prove
two App VMs are truly parked in one confined process at once. It does not
expose guest input, descriptors, network access, streaming, or a new
installed route. Responder threads still own every HTTP write.

The numeric-only internal supervisor snapshot distinguishes Starting,
Ready (activated process and deadline anchors), Reaping (the old process
is still being retired), NoProcess (there may be
bounded admission while waiting for an authenticated replacement),
Draining, and Stopped. Process events count unexpected terminations,
lost physical assignments, successful post-loss restarts, asynchronous
startup failure, and reaped generations independently of the mailbox
lease and writer-decision counts. Snapshots across the two owners are
sampled, not transactional; conservation is asserted after join.
No telemetry exporter, per-request label, or automatic retry is added.

An actual installed-SDK App fixture verifies two parked loopback
requests, overload refusal without a third assignment, TCP reset retiring
only its own slot and allowing same-process admission, both exact 502
responses only after the terminal process is reaped, fresh sealed
reauthentication, successful in-flight work across graceful drain, and
bounded lease release. This does not qualify a general service runtime
or change the trusted-pinned installed preview.

### Real bounded asynchronous request-body ingress

A distinct authenticated internal process profile exercises the real
Std.App BodyReader binding on two independent request VMs. It accepts
only already decoded plain local POST ingress with one canonical known
Content-Length between 1 and 256 bytes. No client socket, descriptor,
outbound network provider, file handle, image extension, or application
credential crosses into the child. Installed entry points and the prior
bodyless fixture cannot select the profile.

The parent test relay carries bounded decoded bytes over existing NWM2
BodyChunk frames. The worker binds the documented body-read signature
and invokes the existing App provider conversion only when data or an
exact EOF becomes available. Empty pending input parks the affected
dispatcher turn, not the worker thread. The separate one-shot control
acknowledges a parked read without supplying data; a body chunk is the
only data source. There is a fixed request-local input buffer and at
most one waiting read. Exact live route generations, not the VM's
image-local host sequence alone, determine which input can act.

A transport route can send its BodyEnd after explicit cancellation
without manufacturing missing bytes. The child invalidates its
BodyReader and drops staged output before that cleanup. Ordinary
unrevoked EOF must match the validated content length or the private
worker fails closed. The SDK fixture uses real loopback uploads, partial
bytes, both parked readers, an unaffected peer finishing while the
other remains partial, TCP reset with unread bytes, and old-generation
bytes arriving after slot reuse. It checks exact responses, including
a binary byte, acceptance at exactly 256 bytes, 257-byte rejection at
both HTTP and worker boundaries, and exact child reaping. The relay is a fixture, not a
complete installed streaming ingress: wider buffering, request-body
transport credit and integration with the installed HTTP supervisor need
separate qualification. Legacy/default routes and the kernel sandbox stay
unchanged.

### Private credited input supervisor

The separate credited ingress role uses the same confined App ABI but
requires one explicit transport credit for each decoded chunk. Its parent
pins the App, owns the authenticated worker channel and the exact child
reap, and never stores a client descriptor or response writer. Up to
two connection owners can read or write concurrently. Each may hold one
bounded prepared chunk; the child grants at most 64 bytes for an exact
route and offset. The parent returns that grant before sending the
bytes. The next grant is generated only once the prior authorized chunk
has been validated and copied to the isolated body buffer. The 256-byte
body ceiling and the known-length, plain loopback restrictions still apply.

This uses existing Assign, Call, Return, BodyChunk, BodyEnd and Cancel
framing. The credit carries exact call, offset and allowance; old routes
cannot return a credit or supply bytes to a replacement generation. The
HTTP owner validates EOF and performs every read and response write.
Its bounded notification wakes actual socket body reads when this request
expires or the worker is lost. A disconnect revokes only the matching
input route; pending wire credit remains accounted until retirement
or exact reap. Drain preserves eligible existing uploads until its
fixed cutoff and does not reopen admission or retry failed work.

SDK tests exercise a stalled actual upload while its peer finishes,
real credit subdivision, reset and deadline while another request
progresses, non-extending hard drain, mismatched/old/over-width credits,
exact response/reap order and metadata refusal before assignment. The
role and reusable embedding are still internal. The private cold HTTP
host entry takes only the approved cold role and the bounded admission window.
It owns loopback TCP bind, connection-owner admission, original writer and
body ownership, and drain/reap; its only caller is the existing noninstalled
credited runner. That caller owns signal/protection setup, manifest pinning
and the authenticated child selector. No installed option or
sandbox rule changes. Variable-size uploads, separate native provider
effects and long-lived service state have not been qualified here.

### Fair queued ingress and independent deadline recovery

The host HTTP mailbox now chooses the oldest still-eligible published
assignment, not the next occupied storage slot. A prepared but not
published responder cannot reserve its ordering position. Publication
and unlinking use the bounded mailbox slot table under the same mutex;
cancellation, detach, expiry and drain remove a queued generation without
leaving a tombstone. An active physical lane remains separately owned.

The process supervisor services the next queued deadline even when every
worker lane is parked and the connection's writer owner is not polling.
Queued timeout removes eligibility, not the still-attached writer's
capacity. The writer owner applies 504 and detaches; no expired queued
assignment reaches a VM. An already assigned deadline instead sends the
exact cancellation and retains physical credit until the child retires
the route or the supervisor confirms its process reap.

The installed-SDK confined fixture exercises three independent live
App VMs. A blocked TCP writer's queued request expires without being
assigned. Reusing that mailbox slot cannot bypass an older publication.
An unrelated physical request expires and returns only its own lane,
while the two other VMs stay parked in the same confined worker. Resetting
the newer queued client consumes no provider receipt; the older request,
both parked peers and a fresh request then return exact responses. Process,
provider and writer accounting conserve their original capacities through
drain. The fixture introduces no guest capability, native provider,
new installed option, default change or generalized service claim.

### Prepared App provider ownership

The request-isolated bodyless binder recognizes the real typed App Next
and buffered Respond against an owner-thread, per-request exchange.
Body read/write/close have bounded compatibility semantics (no transport
or streaming access). The matching console and App log signatures are
explicit denied stubs. No generic provider registry fallback is allowed:
configuration, sessions, metric export, filesystem/network/database and
arbitrary native or callback bindings must be refused, even with an
otherwise approved image digest. The separately approved internal scalar
preview and seed profiles may install only their own explicitly named
versions and cannot override any of these roles. The ordinary v1 host
retains its separate capability policy.

An exchange can have at most one live App binding. A per-thread identity
retained by the exchange prevents another or recycled thread from
entering App mutable state. This detects misuse before consuming Next or
changing response state; it does not make broader provider implementations
thread-safe. These exact providers have no asynchronous external resources
to clean up. Pending fixture work still uses the separately validated route
generation and operation identity; producer readiness hints are not
permission to execute App providers. A provider that owns an external
thread-affine resource still requires an independently approved admission,
reactor ownership, and physical completion protocol.

### Private reviewed service drain and replacement

The reviewed long-lived App lifecycle now takes an explicit operator
hard deadline after authenticated startup. Readiness ends with ingress
drain: no new mailbox or queued admissions are passed to the child, while
already assigned work keeps its original request deadline. Only an
earlier cutoff can replace the current cutoff. The reserved Drain exchange,
the App root's structured exit, channel EOF, and a successful owned PID
reap are separate requirements for a graceful outcome. Acknowledging
Drain alone is not proof of exit. The parent checks its cutoff before
committing a response or waiting for the clean process exit.

If the worker has not cooperated by the cutoff, the parent terminates and
reaps only its owned process before failing any remaining physical
assignments. None are retried. The HTTP responder still owns writes, and a
response already committed remains separate from process cleanup. Starting
a replacement still authenticates the approved sealed image; its App heap
is new. This is a private test-host lifecycle, not an installed rollout
controller, general streaming implementation, or a real-time OS guarantee.
Loopback evidence delays a bodyless request's transport end marker, not
an in-guest callback: its previously parsed Keep-Alive assignment
completes under the active drain and sees the original App state.

### Reviewed supervisor embedding boundary

An internal embedding can prepare one multiplexer incarnation with
`PreparedScopedSupervisor`: it must hold an explicitly pinned sealed
image and dispatch to the dedicated reviewed self-exec entry,
`run_prepared_scoped_supervisor_child()`. The paired parent and child
can be linked directly from the Linux worker library without linking
any diagnostic provider, transport, test executable, or test helper. The
worker's existing structural App verifier, executable/peer and image
authentication, ready lanes, deadline bank, and kernel restrictions still
gate readiness. The regular installed server does not implement this
entry. This API does not bind a listener or install the private App ABI.

Responder owners can submit supported loopback HTTP/1 requests through
`serve_loopback` with the original bounded deadline. The embedder must
validate its listener, Host and actual peer; the supervisor owns only
the sealed child channel and never shares the physical mailbox methods
with a responder. The bounded protocol, admission and staged responses
use the same implementation as the diagnostic harness. The concrete
instance has no test transport or reap hooks. Numeric telemetry and
drain/reap outcome remain internal; no exporter or restart appears
implicitly. Callers keep the supervisor alive through responder shutdown
and explicitly decide whether to prepare a fresh, separately authenticated
App incarnation.

The standalone embedding test links that closed production pair and
uses a genuine SDK App. Diagnostic-looking URLs are ordinary inputs
and complete against the persistent App heap. The same actual reviewed
worker arguments are refused by the installed serial handler before
the dedicated entry authenticates and starts the App. The richer
diagnostic host still tests bounded overload, cancellation and forced
cleanup by supplying its separate compile-time policy, unavailable to
the production reviewed child.

### Outbound stream-credit proof

The reviewed long-lived profile still exposes only Receive, Permit and
one buffered Respond that remains staged until request scope completion.
It has no streaming method. The separate serial outbound test role
uses the real SDK App streaming bindings without granting native I/O,
configuration, or new host providers. It authenticates its one sealed
image and dedicated child, uses the unchanged kernel restrictions, and
the installed serial handler cannot activate it.

The real SDK App emits an unknown-length HTTP response. NWM2 carries
each live BodyChunk followed by one typed Call naming that exact chunk.
The HTTP writer stays on the connection owner, and the App's write
cannot advance until the exact Return acknowledges the writer decision.
The bounded credit ledger admits at most one outstanding data chunk,
128 bytes per chunk, 256 bytes in aggregate and four chunks. A request
reset revokes the pending producer; an incorrect receipt or exceeded
limit cannot expose another chunk or a successful terminal marker.
App close must be followed by normal VM completion, NWM2 Done, and
clean process reap before the final HTTP terminator.

The original diagnostic proof held the responder's acknowledgement after its
first real chunk is visible, verifies no subsequent output and checks
that a separate confined peer still finishes. This is a deterministic
writer-credit backpressure check, not a TCP slow-reader throughput
measurement. A genuine TCP reset and oversized, excess-count,
excess-total, stale-receipt, buffered-response and forbidden-provider
refusals are tested separately. This is a single-response, test-only
serial transport seam. It is not reviewed long-lived streaming,
an installed route, request-body streaming, or an asynchronous
general-purpose provider.

### Reviewed outbound embedding

The same typed writer-credit wire can now be used by the private Linux
worker library through `PreparedStreamImage`, `PreparedStreamSupervisor`,
and the dedicated `run_prepared_stream_supervisor_child` entry. Approval
for this role is explicit and separate from the buffered reviewed App
profile. Its role label and authenticated Ready distinguish it from
both the buffered roles and the prior diagnostic streaming role. The
installed server still does not dispatch it.

A prepared stream is single-use, admits one writer owner and one
bodyless request, and charges child startup, all ACKs and the owner reap
against the original request deadline. The driver checks the IPv4
loopback peer supplied by its embedder and the trusted caller retains
HTTP/1 listener and Host policy. The exact stream opcode, sequence,
status, framing, credit and resource limits are the same as in the
diagnostic proof. The concrete embedded writer/worker has no ACK or
delay injection hook. No convenience API permits repeating a completed
or failed request on the same held producer.

The loopback tests now drive the concrete reviewed pair with genuine SDK
stream output on two distinct, sealed and confined child processes. A
test-local writer wrapper withholds its actual TCP write acknowledgement
while the other process finishes. The lone altered-ACK case remains in
the explicitly different diagnostic fixture. An incompatible App/provider,
mismatched image pin, unsupported deadline or alternate bootstrap role
cannot become Ready through this API.

The closed three-operation buffered App still cannot express
incremental publication or close. In particular, this does not yet put
two streams in a single persistent App heap: that requires a separately
specified and verified request-scoped publication, lifetime, resource
and soft-cancellation contract. Neither reviewed private profile is an
installed route or a production scheduler qualification.

### Same-heap streaming lease, private v2

`ScopedStreamingAppV2` owns one verified image, one reference VM and
the bounded request registry. Its exact five structural imports
(Receive, Permit, StreamOpen, Chunk and Close, all version 2) are
distinct from the reviewed buffered v1 profile and are not installed.
The v2 writer profile admits only status 200, bounded UTF-8 chunks
(up to 128 bytes per chunk, 256 bytes total and four chunks), two
structured request lanes, and a live same-process clock. It adds
neither foreign I/O nor replay support. Readiness requires two distinct
parked Receive events from this exact VM; callers cannot attach a
separately verified profile to an unrelated VM.

Each stream retains its own exact request domain, slot and generation,
VM task and scope, sequence, and typed operation at publication. A
writer claims the lease once, takes one bounded copied offer,
authorizes it immediately before writing on its own connection thread,
and returns exactly one physical ACK. No lease lock crosses a writer
call. ACKs do not directly resume the VM: the VM owner checks the
original live scope and receipt before delivering a host completion.
The original deadline and canonical request allowance gate publication.
A cancellation invalidates the logical route and future publication,
but does not free a writer-owned physical offer until it settles.
A later request receives a different authority even if it reuses the
same slot.

StreamClose records intent, not a successful final HTTP chunk. The
owner publishes Finish only after the exact structured request scope
has exited normally without a stop, trap or exceeded allowance. A
reset, invalid chunk, or failure after publication truncates the
stream rather than replacing its visible bytes or pretending the work
was never done. Shared application mutations and already committed
wire effects are not rolled back, and there is no retry. A failed VM
is not reused.

The loopback fixture uses an actual compiled v2 SDK App and two real
HTTP writer owners. It verifies the second request completes in the
same heap while the first writer owns an unacknowledged chunk,
generation-checked cleanup after TCP reset, and correct outcomes for
bounded output and cancellation. This is the same-process VM/writer
lease prerequisite; it does not add a v2 authenticated worker wire
role, alter the reviewed buffered role, or qualify a deployed
multi-tenant service.

### Confined two-lane streaming v2 preview

The internal scoped streaming supervisor now has a separate authenticated
self-exec entry and Ready proof for an explicitly stream-v2 pinned image.
It starts one confined child, verifies the exact five-import ABI and
both parked lanes, and bridges two separate bodyless loopback HTTP
writers to requests in the same App heap. The installed server, buffered
reviewed v1 entry, and serial reviewed streaming entry cannot activate
this role.

The child checks exact task/scope/sequence and request-generation
authority before projecting Open, Chunk or Finish. NWM2 carries the
data and one typed Call, with independent route, guest identity,
operation and sequence checks at the parent. A parent mirror admits one
physical writer and copies only bounded stream data. The exact writer
Return must arrive before the VM scope advances. A revoked writer may
still own physical debt; neither side reuses the route until its
acknowledgment and worker retirement (or the supervisor's exact reap).
Wire BodyEnd is transport cleanup, not permission to write a final HTTP
chunk: only the typed Finish from a successfully quiesced scope grants
that permission. A failed or revoked App truncates an already-visible
stream and is never retried.

The preview has two simultaneous request slots and holds at most one
bank of eight single-use deadline grants. When verified ingress needs
a grant and the bank is exhausted or 750 ms old, the parent stops new
Assigns and renews on the existing reserved control stream. Each bank
must be the exact contiguous successor of the previous bank on the
authenticated channel. The parent uses the time of full receipt, so
transport delay consumes budget. Already admitted scopes retain their
original deadlines and can still cancel, acknowledge or finish while
renewal is in progress. Stale grants are refused; no request retries
or worker rollover occur.

This does not make the process unlimited: it retains the four-second
admission window, the confined child's ten-second watchdog, the
per-request logical allowance and the cumulative VM budget. The parent
closes ingress on Drain, lets eligible streams finish, and enforces a
hard process cutoff independent of any slow writer. HTTP writers remain
on connection-owned threads, and only the parent supervisor reaps.
A compiled SDK fixture verifies more than two banks' worth of exact
HTTP responses with persistent App state, idle expiry, an admitted
stream retaining its original cutoff during renewal, refusal of
superseded or consumed grants on the real child channel, reset and
bounded drain. The embedder still owns actual loopback/Host/parser
policy. No installed route, external capability, replay protocol,
24-hour qualification, or production multicore claim is added.


#### Internal leased lifecycle policy

The finite stream-v2 role remains available unchanged. A separate
authenticated leased-v2 role accepts explicit process liveness leases
from its embedding owner. It authenticates the same sealed App ABI and
uses a bounded two-phase control exchange. A probe produces a single-use
challenge and samples the confined child's local monotonic clock. The
host brackets the sample between sending the probe and receiving its full
answer. It subtracts the later bound when granting the remaining time to
ensure the child cannot extend past the requested cutoff, and uses the
earlier bound minus a margin for its own watchdog. The clocks need only
share the elapsed-time rate of the same kernel. No absolute timestamp,
wall clock, automatic heartbeat, or installed selector is involved.

Startup has a two-second handshake and admits nothing until the first
current lease is acknowledged. Each lease must advance the previous bound
and grants at most 2.5 seconds from the verified probe. The host commits
only after the exact authenticated control generation completes while the
old lease is still active. Missing, consumed, expired, wrong-role or
malformed authority cannot create capacity. The owner terminates and
reaps the exact child before failing any outstanding physical assignment,
even when a connection writer still holds credit. Drain stops renewal and
admission, permits already eligible scopes within their original request
deadlines, and may only shorten the remaining lifetime.

Renewal neither grants request tokens nor resets scope or cumulative VM
limits, guest state, image, policy, or credentials. Changing an approved
configuration requires drain, exact reap, and fresh authenticated
preparation rather than a live rebind. The existing 2,000,000-step
lifetime cap is still enforced. The private compiled SDK fixture checks
one PID and heap beyond the finite role's ten-second watchdog, an
unextended HTTP deadline, peer progress, graceful drain, hard reap on a
missed lease, and refusal of missing or consumed authority. It does not
qualify an indefinite service, retire old versions automatically, or
claim 24-hour reliability.


#### Quiescent execution credit

The leased process also permits an explicit, optional step-credit window
beneath the unchanged lifetime ceiling. It requires a separately named
authenticated control generation, not a request grant or liveness lease.
The host stops admitting during the exchange and checks that it has no
owned HTTP responder or outstanding physical acknowledgment. The child
independently checks that both exact SDK Receive scopes are parked,
there are no live request budgets, no queued effects or held writer
state, and only their waiting structured ancestors remain. The VM
refuses obsolete generations and terminal or nonquiescent executions.

A grant allows at most 65,536 additional charged steps from the current
cumulative count. The new sub-ceiling is cumulative charged steps plus
the granted credit; unused old credit does not carry. Charge counters
never reset, even with no work between renewals. Ordinary step and kernel
checks enforce the lower of the scoped credit and whole-run ceilings;
the original 4,096-step request allowance and cleanup reserve are
independent. A denied renewal does not resume a request, roll back state,
or resurrect a worker. No request deadlines or installed defaults change. This only proves bounded operator-managed
credit while the leased child still fits its unchanged 2,000,000-step
lifetime cap.

### Private leased staged-input and scoped-output V3

The distinct sealed V3 role composes known-length input and scoped output
in one supervised private process. The connection owner may receive a
body incrementally, in one authenticated credit of at most 64 bytes at a
time. The fixed body cap is 256 bytes. The child stages the body on that
transport generation and publishes a typed Receive containing the token,
target and byte list only after checking the exact complete body. The App
does not read its body live, and a route cannot produce output before
complete input. A partial upload can hold one transport lane without
creating a guest work scope or preventing the other admitted request from
running.

There are two physical lanes, not two input lanes plus two VM/output
lanes. From the first granted chunk through the last writer
acknowledgment the same lane owns the staged input, scope budget and the
single bounded writer offer. Snapshots expose only route generation and
numeric state/credit information. A route with incomplete input cannot
have reached the VM. One with complete input and no authenticated
admission acknowledgment is explicitly unconfirmed, not presumed to have
started or never started. A confirmed route reached the exact structured
Receive and its later writer offers must name that same scope and
request. The cumulative 2,000,000-step cap, per-scope 4,096-step cap and
cleanup reserve are unchanged. Process lease renewal cannot extend an
already admitted request or reset its counters.

The test uses real HTTP sockets and a compiled SDK App. One request
finishes while the other is still sending input, a partial TCP reset
retires without guest evaluation, and later work sees the same retained
state and PID beyond the ten-second finite profile. Old-generation
upload bytes and credits are rejected on a new route; the actual VM
confirms fresh input and the matching writer. Forced worker loss after
an HTTP body prefix truncates output, fails the unrelated partial input
only after exact reaping, and does not retry or restart the worker.
Explicit graceful drain admits no new work while an already owned
upload and response remain eligible to finish. This is staged known-
length input with scoped output, not full-duplex HTTP, installed
service support, a scheduler benchmark, or production qualification.

#### Explicit fresh-generation recovery

The private V3 embedding can use `RecoverableScopedDuplex`, which
retains exactly one sealed approved image and owns at most one running
worker. A connection owner acquires a generation once and never retries
its HTTP request. A lost worker takes no new work. The owner can ask to
replace a specific lost generation only after exact child reaping and
after all old reader/writer calls have dropped their local authority.
The old channel, request receipts, and control state are destroyed
before another spawn. Admission stays closed until the new child passes
the same authenticated role/image/lease startup, and a failed startup
leaves the owner closed. Owner drain closes admission immediately and
cannot reopen it. No automatic restart loop or backoff policy is
installed.

The replacement has a fresh heap, physical route table, budget and
counters. Old owner generation numbers cannot issue lifecycle or
execution grants to it. Requests previously owned by the failed child
may already have produced effects or emitted bytes. A published response
is truncated rather than finished or retried. The proof checks this
while a second connection holds partial input. Its old buffered suffix is
discarded by HTTP after replacement; a genuinely new request on that
same connection and a separate new connection both see the fresh App
state. This is process replacement, not state
recovery, transactional rollback, or production deployment support.

The bounded lifecycle smoke runs real TCP pairs over enough deadline and
process-lease renewals to outlast the initial lease. A staged body past
its original deadline never reaches the App while an independent peer
completes. Subsequent traffic reuses both lanes, with no retained route,
body, writer, or owner counts between rounds. The smoke explicitly
replaces the lost child, drains two already owned requests on its
replacement, and verifies exact reaping and restoration of the parent's
descriptor count. These are local diagnostic correctness checks, not
sustained performance, production soak, or W10 results.

#### Internal application runner

The Linux SDK build tree with tests enabled includes
`neura-private-staged-service`. It is not installed by a component,
does not add a `neura serve` option, and runs only the explicitly trusted
V3 image approved by a caller-supplied digest. The digest is an operator
pin, not a signature or a claim that arbitrary untrusted code is safe.

```text
neura-private-staged-service --trusted-staged-v3 <approved SHA-256> 127.0.0.1:<port> <image.nvr>
```

A zero port asks for an ephemeral port. The sealed image, exact V3 ABI,
authenticated confined child and bounded initial lease must all pass
before a listener is bound. The runner only accepts IPv4 loopback,
plain HTTP/1 and a matching local authority. It uses eight connection
owners at most and the existing two application lanes/256-byte body
cap. Inputs and outputs remain owned by the originating connection;
the child receives neither a listening socket nor ambient host
credentials. It does not accept TLS, configuration or provider
options. The App is compiled with the stock SDK from private ABI
source; the SDK does not ship this ABI as a public binding.

The foreground renews the child's bounded process lease during a
30-second diagnostic run window by default, then drains; existing per-request
deadlines and VM caps still apply. SIGTERM or SIGINT closes admissions
and begins a bounded drain. A fatal child loss closes this listener,
retires exact owned routes and exits nonzero after reaping rather than
restarting, replaying or falling back. A new invocation starts a fresh
App. Lifecycle stdout has numeric resource counts and no request
content; a bounded number of SIGUSR1 snapshots exposes local owner,
lane and staged-byte counts. These are internal diagnostics, not a
deployment protocol, telemetry exporter, or full M7 qualification.

At the connection cap, the runner takes and closes an excess TCP socket
without opening an HTTP owner thread or accepting its request body. A
short refusal backoff bounds the otherwise-ready accept loop. Reaching
the separate two-lane App cap is different: a valid HTTP request on an
owned socket receives 503 without an App scope. The numeric reports
distinguish started connection owners, transport refusals, descriptor
exhaustion, peak tracked sockets and current process descriptors.
Descriptors include the runner's own non-request infrastructure; zero
remaining socket and lane counts need not mean zero total descriptors.

The diagnostic covers both signal outcomes. A graceful drain completes
already owned requests while idle transport owners are closed. An
incomplete upload that remains live past the shorter supervisor drain
deadline forces exact child reap and exit 1, instead of a successful
shutdown or automatic retry. It does not reach the App. The fatal
child-loss path remains distinguishable from this orderly forced drain.

The private HTTP/1 runner shares a bounded host admission gate across
connection owners. A move-only transport lease is acquired once per
accepted owner and may issue successive request leases on keep-alive,
at most one at a time per connection. The shared request cap is two.
A transport that closes while a request lease remains cannot lend its
slot until that request releases. This gate accounts for host admission;
the existing relay still independently owns physical worker slots and
completion debt. Finishing an HTTP response is not a license to skip
physical route retirement.

Drain closes transport and request admission under the same lock, before
the listener and authenticated worker are asked to stop. In-flight
leases remain valid until their owners release them or existing bounded
shutdown enforces the cutoff. A preaccepted header-idle socket and a
previously used keep-alive socket cannot start new App work after that
boundary. If still open, they receive 503 on an otherwise eligible
request. Separate numeric lifetimes and drain refusal counts verify the
distinction without exposing input data.

An FD sample excludes only its own proc directory descriptor and
reports sockets, eventfds, epoll instances, other descriptors, and
unresolved entries separately. An entry that disappears before
classification still contributes to the raw total. The live sample
is not atomic across connection owners. The overload diagnostic
therefore first establishes eight idle transports, then stages two
bodies on sockets already held open. It requires exact increases
of eight socket descriptors and then two eventfds, with no change
in any other descriptor class. A 503 on a third existing transport
is checked without closing that connection or changing these plateaus.

The build-tree runner also accepts an explicit diagnostic
`--drain-at-steps N` after the image path. It is off by default.
The threshold must be positive and leave at least 16,384 steps
below the unchanged 2,000,000-step VM hard stop. The pinned V3
worker must report authentic startup steps below the threshold before
any bind. During the bounded run the owner takes short periodic
read-only samples. The private receipt names the exact control
generation and current committed process lease and carries
monotonic charged steps plus the fixed hard ceiling. Numeric output
retains the last authenticated observation; the exit line is not a
final VM counter after drain. This is not the quiescent
execution-credit command: it changes neither charge,
allowance, request deadline nor process lease.

Reaching the threshold closes fresh admissions and uses normal
bounded drain with reason `step_headroom`; it does not revoke
already routed eligible work or retry failed work. A missing fresh
sample closes admission without assuming old headroom is still
available. A sample is not a worst-case reservation, so a VM
hard stop can still preempt a planned drain (for example under
unsampled work). The 30-second fallback, all per-request and
service caps, and installed modes are unchanged.

#### Opt-in exact request escrow

The private V3 embedding may explicitly activate request escrow for a
finite execution-credit window before its first request. Activation and
subsequent renewal use the existing authenticated quiescent boundary
and retain all startup and lifetime steps. The original fixed
2,000,000-step hard ceiling remains. This initial profile excludes guest
numeric scope ceilings: they could otherwise shrink the global limit
under already reserved work. It does not enable multicore, replay,
foreign providers, or installed service modes.

At exact Receive settlement, the VM reserves the complete 4,096-step
scope allowance, including its 512-step cancellation cleanup reserve,
before guest delivery. It independently holds a 1,024-step service
reserve for request-independent work. Committed scope or root charges
debit only their own reserve and advance the same cumulative counter.
A rejected short reservation returns 503 for that exact route and does
not wake or cancel the parked guest Receive. Unused scope credit is
returned only by the VM closing that scope; buffered ingress,
cancellation notification, and a physical response are not themselves
authority to return it. The separate transport and writer leases still
retire through their existing acknowledgments and reaping rules.

No checked operation can commit more than the effective window or hard
lifetime cap. Exhausting the independently bounded service reserve can
still fail the process. Existing typed quiescent renewals can replace a
finite operational window, not increase the hard cap or resurrect a
stale request. This is an explicit private embedding API and proof, not
an automatic or indefinite service budget policy.

A separate build-tree-only `--canary-seconds N` mode accepts a duration
from 35 through 60 seconds, exclusive of `--drain-at-steps`. Before
listening it verifies a live authenticated pre-request grant of 33,792
additional steps against the original lifetime counter. This covers only
eight full 4,096-step attempt tickets plus the 1,024-step service reserve.
Once a valid request has an HTTP owner, an attempt ticket is consumed even
if that owner later aborts before the App wakes. The runner returns 503
without entering the child after those eight tickets. This host policy
does not recycle tickets even when the VM returns unused scope escrow.
The operator should pace attempts over the chosen interval; the runner
bounds their total and concurrency, not their send rate or success.

Child process lease renewal is distinct from VM credit: this mode never
renews VM credit, resets charged steps, or extends a request deadline.
Status snapshots show authenticated escrow samples while ready; stop/exit
lines reuse the last sample rather than claiming a final VM counter.
At the wall-time bound, reason `canary_lifetime` uses the existing planned
drain and exact process reap. This is a short same-heap continuity check,
not a production policy, throughput benchmark or 24-hour qualification.

The unsigned-key/signed-result lookup v4 profile and fixed envelopes are
internal preflight and framing code only. V2 and V3 still require their
original five imports. The sixth v4 import returns an i64 value or a
recognized u32 error, not a unit permit. Tests bind typed structural NVR
fixtures and check the fixed payload sizes, route/receipt matching and
existing NWM2 Call/Return accounting. No launcher, guest execution,
provider attachment or installed path selects v4. Future owners must
authenticate the process, prove the actual live VM request receipt,
revalidate cancellation and deadlines, and retire physical provider
debt independently of the wire and VM receipts.

The stock SDK preflight builds a private six-import App with a signed
lookup result and a distinct typed error arm. It loads the resulting
NVR and checks that an actual host-call exit uses both result destinations.
It separately builds and loads V3 and three alternate V4 signatures (key
width, result signedness and import name); these must not acquire V4
authority. The test overlays only a private copy of the standard library.
A separate native invocation of the same compiled App exercises its real
scoped VM lookup event. The local VM owner checks the exact guest token,
task, scope and receive generation, retains a wire tombstone after logical
cancellation and injects fixture scalars or errors only after validating the
complete local receipt. The test inspects App output bytes in memory, not
an HTTP response. It does not launch a service, activate a worker role,
or query a database.

A native host-relay fixture composes these receipts with the pinned
SQLite lookup. Each admitted route has at most one fixed result mailbox;
it retains the exact Return over nonblocking transport backpressure.
Cancellation before a successful queue overwrites any cached result
with a cancelled Return, but does not release an unfinished SQLite job.
A dead channel retains only that physical debt, not an undeliverable
Return. This tests an authority and relay seam using a fixture transport
sink; no live worker, socket listener, or guest role selects it.

The optional SQLite/SDK fixture composes the compiled App and real SQLite
provider across the NWM2 codec and packet ledger in one process. The child
bridge drops a revoked Call that never queued, or retains an exact Return
tombstone after a queued Call and VM cancellation. The fixture releases a
held older provider and checks a successor route's actual signed output.
Its admitted route and packet pump are fixture-owned; no prepared Ready
handshake, Unix socket transport, listener, or installed role is enabled.

A separate Linux SQLite/SDK executable mode uses a bounded prepared child
with a distinct pinned role and Ready identity. It sends real NWM2 frames
on the inherited Unix socket; only the parent owns the SQLite snapshot.
The fixture admits up to three sequential route generations on that one
authenticated PID and App heap. Each route has a fresh deadline anchor,
owned App task/scope, staged body and exact result. A late Return from the
retired generation must not count toward its successor. In a separate
cancellation scenario, the successor observes a typed Busy while the
cancelled query retains physical capacity, then a fresh query succeeds
after that capacity returns. Orderly half-close happens after routed work
retires. The original single cancelled route still proves physical debt
survives prepared child reap. This is not an HTTP writer, concurrent lookup
qualification, renewable service lifecycle, or installed role.

A separate in-process SDK/SQLite fixture selects the V4 owned-writer
adapter and shares one execution and registry across two live scopes.
The lookup-free peer delivers its entire correct output through a separate
writer thread and the existing Open/Chunk/Finish lease while the first
request's detached SQLite completion remains physically outstanding.
Only after peer completion and scoped retirement does the first request
receive its signed value and finish through its own writer. This physical
hold delays publication after a real query, not an open SQLite statement.
The fixture does not admit overlapping outer routes over the authenticated
worker socket or expose an HTTP or installed mode.

A separate prepared overlap fixture sends two live outer routes on the
authenticated Unix socket to a single confined V4 App. The child advances
one bounded VM slice per pump and services eligible lanes rather than
waiting synchronously on the lookup lane. Head, chunks and Finish are
actual scoped writer offers; only exact per-route acknowledgments retire
them. The lookup-free peer must finish before the host publishes the held
SQLite result, after which the first route completes with the signed
value. A sister case cancels only the lookup route before it publishes any
writer output, while holding an actual Chunk receipt of the peer. A
canonical VM Cancel and an exact terminal Return independently retire
the lookup and wire tombstone. The cancelled route closes with an empty
503 diagnostic, not an App response or a successful writer Finish.
After its wire closes, the peer resumes through its real writer and
finishes, while detached SQLite completion still holds physical capacity.
The owner releases and observes that debt retire before half-closing;
the child then drains its parked Receive continuations to a normal App
root completion. Other cancellation phases and general traffic remain
unsupported. No installed role, listener, HTTP endpoint or multicore
claim is added.

#### Standalone provider prerequisite

The optional Linux SQLite build includes a native test for a fixed,
parameterized scalar read on a private copy of a small approved SQLite
snapshot. Only the host supplies the pinned bytes; no file path, SQL
text, provider configuration or native handle crosses the job boundary.
The owner issues one detached job at a time and refuses replacement
until it stops. A cancellation or expired deadline revokes delivery
without reclaiming that physical slot early. Route incarnations must
not be reused. The native test holds the result of a real query before
publication; it proves physical job accounting, not cancellation of an
arbitrary database operation or any live guest/service integration.
