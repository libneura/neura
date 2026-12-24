# NVM observable operations and replay

The reference path below is implemented. The parallel contract is an M1
design, **not** a supported trace format, scheduler mode or production claim.

## Reference compatibility (M0)

The [NVM](../runtime/NVM.md#traces-of-images-with-tasks),
[text codec](../../src/nvm/trace_file.cpp) and
[replayer](../../src/nvm/trace.cpp) define the legacy path. Keep that path
independent of parallel event order. Do not translate task ticks into v5
operation numbers.

| Writer selection | Information preserved on replay |
| --- | --- |
| 1: no task settings or callbacks | Ordered imports, interface versions, value arguments, recorded completions and terminal status or trap. |
| 2: callbacks without task settings | Additionally invoke the recorded callback in the execution, answer its nested requests recursively and compare its return. Never load the native library. |
| 3: task image without an executed request-start | Restore quantum and task, queued-message and pending-request limits. Check request task, decision tick and overlap; replay deliveries and clock events in order. |
| 4: a request-start executed | Additionally match the started flag and restore an explicit held-answer cell bound when present. Starting does not park the issuer. Taking the answer is an image operation, not another delivery. |

These are writer choices, not new reader restrictions. Preserve reader
compatibility, including task-image dispatch by transfer metadata and refusal
of task settings on non-task images. A request-start marker is invalid before
v4. Supply the original heap limit separately: absent an explicit held-answer
bound it also bounds held answers. A trace is not a full image or run manifest.

Reference scheduling numbers tasks in creation order from root 0. A tick
counts scheduling decisions, not elapsed time or individual polls. FIFO
dispatch, quantum polls, service modes and the recorded event order determine
the next task. Replay matches calls in request order even if they completed
out of order. A delivery references a pending request by zero-based request
index. Its cancellation bit means cancellation reached the operation before
delivery, not that cancellation won. Preserve the service/version-specific
rules for cancellation answers and earlier stream cancellations. An
abandoned operation has no delivered result. Reject missed ticks, impossible
deliveries, ineffective clock advances, waits with no progress event,
unconsumed records, invalid answers and changed outcomes. Reproduction does
not authenticate the original history: two legal delivery positions need not
be distinguishable by subsequent requests.

### Independent archive regression

Run from the repository root on Linux:

```sh
python3 tests/concurrency/replay/legacy.py --neura build/neura
python3 tests/concurrency/replay/legacy.py --neura build/neura --runner build/neura-run
```

The [test](../../tests/concurrency/replay/legacy.py) builds the four source
programs afresh. It never records a replacement oracle. It replays under
`--deny-all` with closed input and no native library staged, checking stdout,
stderr and exit status. The CLI still presents recorded console output.
Task cases intentionally pass conflicting quantum and task limits. Each case
also requires divergence after changing a request argument, callback return,
tick or started marker respectively.

- v1 and v4 reuse the console read-lines and started TCP standard library archives.
- v2 was recorded from the dynamic-foreign upcalls program on x86-64 Linux
  with the test mathops library passed as `./libmathops.so`. Native addresses
  were replaced consistently with synthetic values in integers and packed
  little-endian arguments, preserving offsets. This tests that particular
  recorded ABI, not arbitrary cross-ABI replay.
- v3 was recorded from the channel-order concurrency program with default
  settings. Both new archives were captured using the RC2 runtime at
  `6ea5282a4`; they are format regression cases, not captures from historical
  releases. These tests supplement rather than replace the live I/O,
  cancellation, schedule and malformed-input suites.

## Parallel capture boundary (M1)

Record behavior, not the physical schedule. Preserve per-task results,
shared observations, task and scope outcomes, cancellations, limit traps,
external inputs and effect order. Exclude CPU timing, worker placement,
physical addresses, invisible GC and optimization choices. A replay with one
worker may differ in all of these. Reject strict recording before execution if
an image, provider, native call, tier or ordering mode can bypass the event
contract. Keep C15 restrictions. Do not infer repeatable parallel execution
from poll counts or a scheduler seed.

### Identity and compatibility

A future v5 header must bind the image digest, runtime compatibility ID,
standard library and provider interfaces, platform/ABI requirements, initial
state or verified checkpoint, effective service and scheduler configuration,
resource limits and recording policy. Record worker count as provenance,
not as an eligibility constraint. Only accept equivalent mappings of logical
operation sites and resource charges across tiers. Reject mismatches before
running code. No v5 byte encoding or CLI switch is specified here.

- Namespace all IDs by the recorded execution. A task path extends its
  parent's path by the parent's next committed spawn index. A logical
  object's creation ID pairs its creator with a creation index. Initially
  present objects require an explicit checkpoint mapping. Preserve any
  public identity numbering separately. Never recycle IDs in a capture;
  fail before counter overflow.
- An operation key is (task path, stable image site, dynamic occurrence,
  phase). Keep occurrence state in the suspended task, not in a worker.
  One wait may have several arm indices, but only one resolution phase.
  Host completions identify the originating submission, not the reactor
  thread. Internal slot generations protect lifetime independently of these IDs.
- An event carries its global ordinal, operation key, kind, ordered object and
  arm IDs, semantic inputs, dependencies, result or error and cancellation
  disposition. The initial dependency is the entire preceding prefix; check
  object lifetimes, eligibility and matching registrations as well. A
  deterministic result is an assertion, not permission to force that value.

| Event family | Validate at the committed transition |
| --- | --- |
| Spawn, scope open/close, task exit, join | Parentage, child result publication, scope drain and exception propagation; join cannot be cancelled. |
| Wait registration, wake, channel operation, select | Eligible FIFO waiter, buffer position or direct handoff, closed state, chosen arm and peer. A composite transition resolves both sides once. Losing registrations have no effect. |
| Guard, monitor, pointer kernel, atomic, static initialization | Owner, publication, observed value and modification. Start with sequential consistency; reject unsupported weaker orderings. Include SharedPointer, AtomicPointer and LockedPointer operations. |
| Cancellation request, delivery, deadline, timer | Target scope, legal interruption boundary and winner. Distinguish logical cancellation from physical completion. |
| Clock, entropy, host submission/completion, console and external effect | Provider identity, arguments, recorded typed response, observable intent and outcome; never use host time to order replay. |
| Resource charge or trap, identity, weak/soft reference or finalization | Legal logical budget result, identity observation and observable collector outcome; never infer them from physical credits or heap placement. |

### Serialization and replay gating

1. Prepare bounded storage for the record, result and any wake notifications
   **before** acquiring transition locks. Keep emergency space to abort. A
   full recorder may apply backpressure outside the lock set, abort strict
   execution before commit or mark a diagnostic capture incomplete.
2. Acquire the run transition mutex, then distinct affected scheduler
   objects in stable order, then affected queues in stable order. Revalidate
   pins, ownership, operation inputs, budget and cursor. Drop locks and retry
   if preparation was insufficient. Never wait for the next event under a
   lock. In particular, a replay-ineligible attempt cannot hold the last
   buffer credit needed for its predecessor.
3. At the same linearization point, commit the operation and publish its
   initialized record with the next sequence number. Do not assign sequence
   numbers at dispatch or after unlocking. A failed reservation leaves no
   partial state. Publish all result and root references before releasing
   ownership. Release locks in reverse order. Flush outside locks.
4. On replay, let isolated computation proceed. At a shared boundary, compare
   against the next event. If another task owns it, logically suspend this
   task with a cursor dependency and return the worker. Recheck the cursor
   while registering to prevent a lost advance. When the prefix advances,
   schedule the eligible continuation or inject the recorded provider event.
   Revalidate the cursor and transition under the same lock order before
   committing. A target task at the wrong operation is divergence, not a
   reason to skip records.
5. When no eligible transition, runnable computation or supported pending
   completion can advance the cursor, report a dependency stall. Distinguish
   malformed capture, unsupported configuration, program mismatch and
   runtime invariant failure. Include cursor, expected and observed keys,
   object, source site if known, dependencies, task and scope states without
   leaking payloads. Require all records consumed and terminal outcome matched.

Do not serialize private instruction execution under this mutex. Relaxing
ordering later requires equivalence to this oracle for multi-object commits,
atomic read-from and modification order, deadlines, cancellations, shared
limits, implicit runtime state and effects. Per-object streams alone do not
establish that property.

### Effects, completeness and qualification

Use virtual providers only. A recorded write intent precedes submission;
record the authoritative outcome separately. If it is unknown, retain
uncertainty rather than implying a retry or success. Never resend, print to
a live application sink, open a database or invoke a foreign operation to
fill a gap. Diagnostic output goes to an isolated sink. Replay is not an
exactly-once protocol.

Require bounded, versioned chunks with lengths, sequence ranges and
integrity checks plus a final completion marker binding all chunks and the
terminal state. Reject gaps, truncation, corruption and incomplete captures.
Apply access controls, encryption and retention policy; redacted diagnostics
are not lossless replay. Begin with a whole isolated request or bounded
service capture at a verified initial state. A rotated segment or one scope
in a persistent service cannot reconstruct shared state on its own.

Run `python3 tests/model/parallel_replay.py` for the finite
[ordering model](../../tests/model/parallel_replay.py). Three pre-existing
tasks perform nine events over two sequentially consistent counters and one
virtual submission/answer pair. The model enumerates 1,680 legal
interleavings, replays each under six initial ready orders on one simulated
worker, and checks final task values against an independent arithmetic oracle.
It also checks failure before mutation and before external intent publication.
This is neither a concurrency stress test nor the M6 corpus. Qualification
requires at least 1,000 varied **real parallel** captures replayed with one
and the original number of workers, including races, provider failures,
limits, tiers and persistent state, with no unexplained divergence.

### Internal journal prototype

`src/nvm/parallel_trace.*` implements an in-process, fixed-capacity journal
and a test-only v5 envelope. This is **not** a public format or an accepted
input to `neura run --replay`. A manifest identifier is supplied by the
caller; constructing it from the actual verified runtime configuration and
allocating stable logical IDs remain integration work.

The caller reserves an entry before taking scheduler locks. It revalidates
under the run transition, object and queue locks in that order. An accepted
ticket acquires the leaf journal mutex, publishes an already prepared,
non-throwing in-memory transition and records it at the next sequence
number before unlocking. The callback cannot call a provider, perform I/O,
block or acquire additional locks. Abandoning the ticket rolls back the
reservation. Tickets own stable storage; destroying the wrapper atomically
retires an open capture. An outstanding ticket can be discarded safely, but
can no longer invoke its publication callback after retirement. Destroy
tickets outside scheduler locks to keep final storage reclamation off that
path. If capacity
mark the capture incomplete before permitting any operation without a
reservation. Completion is explicit and cannot race past an unresolved
ticket. Incomplete captures are not exportable. A complete trace can use
every entry it reserved; terminal metadata does not need a spare entry.

The bounded envelope has an internal magic/version marker, 32-byte opaque
manifest identifier, little-endian entry count, fixed-size entries,
completion marker, scalar terminal outcome and checksum. It rejects
truncation, corruption, invalid kinds, incompatible manifests, inconsistent
lengths and noncontiguous sequences. The checksum detects accidental
corruption only, not tampering. A validated envelope does not establish
legal execution or authorize repeating an effect. The decoder cannot
invoke a provider; intent and answer are just records. This prototype does
not handle variable-sized results, chunk streaming or durability,
multi-object dependencies, trace redaction, real parallel scheduler execution or
runtime-level replay integration.

Build the standalone test with the command in
`tests/backend/parallel_trace_tests.cpp`.

The internal replay gate consumes only decoded, complete envelopes within
the caller's event limit. Its cursor uses constant additional memory. One
owner serializes access; the gate itself takes no locks, owns no runnable
queue and never waits. A task that does not own the next event receives
`parked` without advancing the cursor. The same task at the wrong site,
occurrence, kind, object or phase diverges. The gate independently verifies
semantic inputs, predicted results and terminal outcome. Preparation must
not publish a transition. Only a successful gate commit permits the caller
to publish it, under the caller's transition locks. At quiescence the caller
checks whether the required logical event source can advance; a missing
source is a diagnosed terminal stall.

A virtual answer must match the recorded inputs and be legal under a
caller-provided, non-mutating validation of its virtual pending state and
value. The gate only returns the value on that validated event boundary.
It never invokes a real provider. It supplies structured diagnostics
(cursor and logical keys, without payloads), not user-facing CLI errors.
The standalone test replays three recorded schedules under all six orders
of initial eligibility using one execution caller. This does not establish
real continuation parking, provider virtualization, or scheduler-level
parallel replay.

### Concurrent channel composition test

`tests/model/parallel_channel_replay.cpp` connects the actual bounded worker
coordinator, detached channel, journal, and replay gate. Three OS threads
claim separate logical tasks. Each tries sends or receives and can observe
closure; one task also records an entirely in-memory request and answer.
Journal capacity is reserved before a harness transition mutex. Every
channel access and capture retirement occurs inside that mutex, so nothing
can observe another transition between the channel's internal commit and
journal publication. The journal callback itself does not acquire a channel
or worker lock. This is a conservative test lock order, not a claim of
production scheduler integration or low recording contention.

Replay uses one actual caller, stable logical task IDs, and an independent
FIFO predictor before mutating a fresh detached channel. An unexpected
result fails the gate first; a separate small-capacity run cannot export
a complete capture or mutate without a reservation. The test checks 36
complete captures, 648 executed transitions and 216 one-caller replays
under different initial ready orders. These are C++ component integration
checks, **not** the 1,000 Neura process runs required for M6. Managed
references, task-frame migration, blocking waiter resumption, external
dependencies and production provider virtualization are outside this test.

### Reference Execution host-boundary adapter

`src/nvm/parallel_trace_reference.*` drives a real, validated NVR image
through `Execution::advance` and `Execution::complete`, without binding any
host service. The deliberately narrow profile accepts a task-enabled image
with one synchronous import, `neura.clock.monotonic` version 1: no arguments,
a successful nonnegative signed 64-bit observation, no observed errors.
Native libraries, callbacks, arbitrary imports, timers, started requests,
overlap and unhandled traps are outside the profile. Entry arguments are
empty. Serial reference scheduling, tier 0, configured step ceiling and
fixed task/quantum settings define the profile; the manifest hashes this
profile and exact NVR bytes. There is no cross-build or public compatibility
claim. Image size, run steps, live tasks and total trace entries are bounded.

The adapter uses the issuing reference task ID, request ordinal, tick and
the profile's stable import site. These do not identify the same code site
across arbitrary parallel schedules. It reserves both the intent and
answer records before publishing a scalar observation to the suspended
execution. Missing responses and exhausted capacity fail incompletely:
neither yields accepted capture bytes. Nonrepresentable observations fail
explicitly before answering. Replay uses the same profile and executes the
image again with gate-validated observations only. It verifies ordinary exit
status or the step-budget terminal marker; this profile does not encode a
general trap stack or every observable VM event.

The focused test compiles `tests/concurrency/replay/reference-clock.nra` and
runs a scope with two children and a root clock read. The root's exit
status comes from the recorded virtual clock. A separate run verifies
record/replay of a step-limit trap after one or more host boundaries.
Coverage also rejects unsupported imports, changed profiles, invalid
scalar observations, missing observations and insufficient trace capacity.
This is evidence on actual NVR code in the **reference** execution. It
does not claim multicore task execution, full v5 runtime replay or M6
qualification.

### Reference overlap and cancellation profile

The reference adapter also has a separate, test-only overlap profile.
It validates exactly the monotonic-v1 and sleep-v2 import signatures and
starts the virtual clock at zero. Both child sleeps must suspend before
the reference scheduler reports waiting on the scope deadline, which must
precede either sleep's wake time. Durations are bounded positive signed
64-bit nanoseconds, the clock is not read from the host, and no actual
service runs. A second timer, started requests, extra host services and
unrepresented input or completion kinds are rejected.

Nine records cover the root clock's intent and response, two sleep
submissions, the deadline, two VM-originated cancel notices and two virtual
deliveries. Reserve the whole budget before starting the run so neither
submission can consume the capacity needed to cancel and answer it. Each
sleep uses its original logical task, request ordinal, import and phase.
The submission binds the duration and issue tick; cancellation and delivery
bind their own ticks. Recompute the legal order from the reference
execution: advance only at its advertised waiting/deadline boundary, then
observe actual cancellation notices before delivering the typed Cancelled
error at an eligible poll or wait boundary. Never use the trace to invent
a cancel or wake a different task. End the capture only after both pending
operations have a recorded outcome. A run that terminates with an
outstanding operation does not yield replayable bytes.

Compile `tests/concurrency/replay/reference-sleep.nra` and pass its image
as the second fixture to the reference adapter test. It verifies a peak of
two pending sleeps, two cancellations and application status 11 from both
children observing Cancelled. It rejects insufficient budget, early
termination, a truncated envelope, an incompatible service interface and a
structurally valid trace containing an invalid cancellation answer. All
execution and replay here use one caller and the reference scheduler.
This is not a general asynchronous-provider implementation, a public trace
format or production replay qualification.

### Scalar-worker recording, workerless replay

`record_overlap_scalar_pairs` is an explicit native Tier 0 test path. It
uses the existing bounded scalar pair lookahead for ordinary scoped child
tasks; it does not change their scheduling, claim a second continuation or
put effects on workers. Both child computations have an arithmetic result
the program checks before their virtual sleeps. The dispatcher remains the
authority for effects, cancellation and publication. The overlap profile
uses quantum 1, two pending slots, and no JIT. Scalar worker count stays
out of the capture identity because the reference effect order is required
to be identical. Unsupported images or modes, exhausted capacity, and a
run that did not actually commit a pair with both workers joined are
rejected.

The installed-SDK test requires equal archive bytes for the scalar-worker
and serial recordings, including all nine virtual host-boundary records.
It streams the VM's full ordered logical scheduler observations into a
length-prefixed digest, compares the digest and event count, and verifies
the same run accounting and two Cancelled results on a one-caller,
workerless replay of the scalar-worker recording. This connects speculative
multicore computation to the reference host protocol. It does not replay
an arbitrary schedule of shared tasks or qualify M6.

### Bounded installed-SDK corpus

The installed-SDK `reference-profile.cmake` runner compiles the actual
Neura source fixture and exercises 32 configurations: quanta 1, 2, 3 and
7, crossed with eight deterministic input variants. Each child chooses
between two arithmetic checksums and virtual sleep payloads. The scope
deadline is 5 ms or 17 ms after the zero virtual epoch. Both sleeps must
still be pending when the scheduler reaches it. The fixture arguments and
quantum are bound in the manifest; replay explicitly rejects either
changing. No new record kind or encoding is required.

Test configurations each establish a serial capture, then require four
scalar-worker captures and workerless replays by default. Every repetition
must have both worker candidates committed for at least one actual pair,
both worker threads joined, matched scheduler event counts and digests,
and byte-for-byte host intent and outcome agreement. The runner enforces
32 distinct archives, both deadline values, all three sleep durations,
and distinct cancellation tick pairs. It reports executed captures,
replays, worker starts/joins, pair commits, logical events and complete
virtual cancellation lifecycles separately. There is no live provider
dispatch path.

Pass `-DCORPUS_REPEATS=32` to the same CMake runner for 1,024 recorded
and replayed runs; the test caps repetitions at 64. Repeating known cases
does not increase the number of configurations or qualify the 1,000-run
M6 gate. This corpus uses conservative reference ordering and native
scalar lookahead with one workerless replay target. General parallel
scheduling, multi-worker replay, real provider virtualization, and
persistent service state are not qualified.

### Typed authoritative task events

The overlap adapter's opt-in `archive_task_events` profile interleaves
typed lifecycle records with the nine existing virtual host records.
A separate manifest domain rejects mixing the preceding host-only profile
with the typed profile in either direction. The old host-only archive
encoding and manifest are unchanged. The binary envelope has the same
layout and adds a scheduler record kind. This is still an internal,
same-build format.

Task creation, first start, park, wake, finish, scope cancellation and
deadline expiry use stable typed site codes, the VM's logical task and
child/scope/timer identities, authoritative reference ticks, and a
monotonic occurrence within this selected event stream. The synchronous
VM observer runs at the dispatcher's state transitions, never in a scalar
worker. Both capture and replay consume those records at that observer,
including those emitted inside clock advancement and virtual delivery.
The gate does not use the records to manufacture a task transition or
request cancellation. It compares the transition the reference VM emitted.
The outer outcome still binds root termination; a child finish record is
not a serialized child result or stack snapshot.

Capacity is pre-reserved before a run. If a callback outgrows this budget,
the private execution is abandoned and the trace cannot be sealed. This
may occur after an internal VM state change; no real provider effect can
escape and no replayable result is published. The prototype does not store
park reason text, full runnable decisions, atomics or channel payloads.
Unselected observer events remain a same-build digest comparison only.
It does not claim a lossless trace of all program observations.

The installed-SDK test requires matching typed archives with and without
scalar workers and replays the actual worker-assisted archive on one
caller. It rejects the wrong spawned child identity, reordered task
records, a missing spawn, premature virtual delivery, invalid typed
envelope fields, insufficient capacity and the wrong profile. No real
provider is available. This does not integrate a long-lived service
(NWM2) or qualify general parallel replay.

### Isolated SDK App service adapter

The test-only `server/service_replay` adapter composes the real NWM2
Assign/BodyEnd codec and stream validation with a fresh bounded
`RequestExecution` and the installed SDK's bodyless App image. Its
manifest binds the exact NVR image, protocol-version domain, checked
request frames (including slot generation and request identity), and
fixed execution profile. The capture opens and retires one dispatcher
request scope; this is a serial isolated service context, not a
long-lived service or a new NVM task scheduling mode.

The allowlist is one request projection and one buffered 200 response
intent; the App reads no body, since the request has none. Capture uses only the real App provider
against an in-memory exchange. Replay re-runs the exact image on one
caller with no provider delegate and no physical response sink. It
recomputes each typed intent digest, applies bounded archived completion
values, and verifies the projected request against NWM2 Assign and the
other completion against empty success. Response content is
validated as an intent, not sent; replay does not invoke the in-memory
exchange's providers either. The adapter reserves capture space before
effect invocation and does not seal partial captures. The archive is
not a cryptographic signature and this fixture assumes trusted synthetic
inputs, not authorization to record real traffic.

The test compiles the existing SDK App fixture and runs two distinct
NWM2 requests. It verifies isolated application globals, six provider
boundaries (zero exchange invocations during replay), exact regenerated
response intent, and rejection of mismatched identity, stream, capture
capacity, truncation and a typed request projection altered in a valid
envelope. The adapter does not record socket/worker-process scheduling,
transport output, deadline/cancel races, streaming bodies, HTTP
authentication or arbitrary hosts. The live WorkerMuxLoop fixture
and this replay adapter share contracts, not transport execution.

### Queued scalar worker widths

The explicit queued diagnostic uses the same typed overlap archive and
one authoritative reference dispatcher. The installed SDK fixture adds a
wider scope of 14 scalar children before the two-sleep scope and checks
two joined arithmetic results. This workload option is bound into the
manifest. Worker width is **not**: verified scalar proposals do not define
observable operations, so the same capture must replay independently of
whether a worker proposed any eligible delta.

The test captures with 2, 4 and 8 queued workers. For each width it checks
matching bytes and application outcomes against the same workerless
capture, then replays those exact bytes without workers, with one queued
worker and with the original width. Captures and queued replays must
start and join the requested worker counts, reach that many simultaneous
worker leases in the diagnostic barrier, and apply at least one verified
worker transition and scalar assignment. The authoritative archive still
contains the virtual clock and two Cancelled outcomes, never effects from
a speculative worker. An edited cancellation answer is rejected during
one-worker replay.

The diagnostic explicitly waits for proposals and uses an initial
worker barrier to make these assertions reproducible. It is not a
throughput benchmark or evidence that production dispatch blocks for
optional work. These are detached scalar delta workers with a single
effect authority, not simultaneous arbitrary Neura continuation or
effect execution. Old host-only, typed-overlap and v1–4 compatibility
remain unchanged when the wide option is off. None of these checks
qualifies general parallel M6 replay.

### Ordinary scalar channel commits

The explicitly selected channel profile records committed signed 32-bit
channel transfers, not attempts, polls, or diagnostic Send/Receive
notifications. A dedicated VM observer runs on the reference authority
after a buffer mutation or rendezvous publication, or after removal and
completion of an ordinary cancelled waiter. It copies scalar bits only,
never managed references. Each record carries the committed subtype,
logical channel, acting task, optional direct-transfer peer, tick,
copied payload (zero on cancellation), and a separate channel occurrence.
A direct handoff and the message it transfers have one commitment, even
when their existing diagnostic notifications name both tasks.

The profile fails closed on unsupported transitions such as a buffered
receive with immediate sender refill, select, close and unsuccessful
nonblocking operations. It does not model multi-object atomicity, channel
handle lifetime, or reference payload publication. It is a same-image
profile, not a mechanism for forcing a particular channel order in
general parallel executions. The observer is null on default execution,
v1–v4, and all earlier internal profiles, which retain their existing
manifest domains. The channel profile has a distinct domain.

The installed-SDK fixture first creates runnable scalar work, then runs
an actual scoped rendezvous with value 37 and a bounded channel used by
two virtual sleeps and a third parked receiver. It archives three
buffered sends, three buffered receives, one handoff and one cancelled
receive. Capture at queued widths 2, 4, and 8 must match the workerless
archive and actually apply verified scalar transitions. The same archive
is verified workerless, with one queued worker, and at its original
width. Altered scalar outcomes, omitted and reordered channel commits,
insufficient recording capacity and incompatible profiles are rejected.
A separate fixture branch exercises a rejected channel close. The
observer verifies what the actual authority committed; it never applies
an archived result to the VM or invokes a provider.

### One ordinary authoritative select

The test-only select profile extends the channel archive in a separate
manifest domain. It admits precisely two **distinct**, open signed-32
buffered receive arms that are already ready, with no queued senders,
default arm, timers, or cancelled context. The normal select rotation
still chooses the winner. The recorder observes its winning channel
dequeue, then a typed select record emitted after the authority writes the
committed result. The record binds the selecting task, arm index, both
logical channel identities, decision tick, and select occurrence. It
does not encode probes, and replay neither manufactures a choice nor
registers a losing arm. The normal scheduler's cancellation, timeout,
and general multi-object selection paths are unchanged without this
observer; the diagnostic rejects those configurations before consuming
any value instead of guessing their outcomes.

The installed SDK fixture gives the arms value 41 and value 59. It
verifies exactly one choice, reads 41 from the winning arm, and then
reads the still-buffered 59 from the losing channel in a later ordinary
receive. The recorded order is checked at queued widths 2, 4, and 8
and in workerless, one-worker, and original-width replays. A wrong
choice, missing or reordered commit, and duplicate-channel select are
rejected. This is not general select replay: parked selects, multiple
send arms, cancellation races, join and request arms, and timer
competition remain outside the typed profile.

### One parked two-channel select

A separate manifest profile permits one ordinary parked select with two
distinct open, initially empty signed-32 receive channels. Neither
channel may already have a sender or receiver at registration. No default
arm, join, timer arm, request arm or already-cancelled context is
supported. Selection can resolve by a later ordinary sender, or by the
VM cancelling the selecting task's scope. Time enters only through the
existing virtual scope-deadline profile; there is still no real host
clock or provider scheduling.

The VM emits a typed registration only after both wait-queue entries
were installed and the continuation parked. Its copied fields are
the task identity, selection generation, logical channel IDs in arm
order, and the decision tick. The terminal event is either a delivery
or a cancellation with the actual selected arm. Before writing it,
the reference dispatcher checks the expected registration counts:
the sending path has taken the winner's entry, while cancellation has
taken neither. The dispatcher removes all remaining entries for that
generation, verifies neither is left, publishes the selected result
and makes the task runnable. Only then does the terminal event enter
the trace. A sender's separate channel handoff records the scalar value.
Replay checks those real transitions in order; it never inserts a wake
or a cancellation merely because an archive asks for one.

The installed SDK fixture exercises a right-arm handoff of 71 and,
separately, a virtual deadline cancelling the left arm without consuming
a value. Both paths send and receive 83 and 97 on the same channels
after resolution to detect stale waiters, lost messages or duplicated
delivery. The oracle and 2/4/8 queued captures must match byte-for-byte;
all are checked on workerless, one-worker and original-width replay.
Bad generation, missing or reordered registration, a swapped terminal
outcome, exhausted capacity and duplicate channels are negative cases.
The profile does not model multiple simultaneous selects, arbitrary
multi-object choice, provider I/O, or general parallel replay. Its
additional manifest domain keeps older immediate and channel profiles
separate; default execution and v1–v4 have no observer.

### Fixed dual escrow and one-worker comparator

The same typed parked-select profile can be exercised with the native
exclusive scalar lease diagnostic. The **dual** mode always has two
workers. It leases two scalar prefixes, then only the authority can
retire verified updates, charge steps, or let the secondary task
complete its next reference dispatch. The workers cannot emit any
typed scheduler, channel, or host records. The dual implementation
waits at the escrow wave; neither this test nor its counters assert
independent authority work while that pair computes.

Four fixture configurations cross quantum 1 or 3 with either real
right-arm delivery or virtual scope cancellation. Each configuration
has four captures. The test requires two real workers to join, paired
lease issuance and settlement, accounted retired/returned step
credits, nonzero installed writes and retired secondary work, and
byte equality to the corresponding workerless archive. Every archive
is then replayed in the fixed dual mode, in the distinct native
**single exclusive-lease** mode, and workerless. The single mode is a
compatible execution oracle with real lease activity, not dual escrow
with one worker. All these comparison modes require equal authoritative
events and virtual host outcomes. No live service is bound and this
does not qualify general parallel replay.

### Overlapped escrow with independent authority work

The separate fixed-pair overlapped mode keeps two *other* runnable
scalar continuations escrowed while the authority continues its original
reference work. Its explicit diagnostic gate waits until each worker
has evaluated a real graph, then requires an unrelated charged
authority step before releasing the workers' test gates. Those witness
counts are not a throughput or wall-clock overlap measurement. Later
ordinary task dispatches must restore and retire the correct packets,
install verified scalar updates, and settle all reserved step credits.
None of those uncommitted worker evaluations are archive events.

The same two quanta and two parked-select outcomes are used for 16
independent captures. Each must match the workerless archive exactly,
then replay with its original overlapped-pair topology, with a separate
single native exclusive lease, and workerless. Every capture and
overlapped replay must show actual authority work during outstanding
leases, two real evaluated-graph witnesses, legal subsequent escrowed
frame dispatch and retired secondary work. The archive still encodes only
authoritative typed events and virtual clock/cancellation effects. There
is no claim that this fixed-pair mode runs one-worker or that these
diagnostics implement arbitrary parallel replay.

### Variable-width overlapped escrow

The same typed profile now checks 2, 4 and 8 native escrow widths with
the ordinary rooted lease registry. Each of four logical configurations
(two quanta, single direct wake or scope cancellation) has two captures
at each width. All records still come from one effect authority. Each
capture and original-width replay requires the requested full-width
initial graph witnesses, subsequent unrelated authority steps, later
restored dispatch, actual scalar writes, and at least one independent
slot refill while other leases remain. The test requires joined workers
and settled roots and step credits, not merely that the thread pool
could start.

Identical archived observations replay without workers or with the
distinct one-worker native lease proof as well. Overlapped width 1
is rejected: the native overlapped mode only supports 2/4/8, while
the separate single-lease mode retains its own semantics. No worker
count, migration, or refill order enters the archive identity.

### Ordinary authority collection with rooted leases

A separate synthetic pressure profile binds a 2,400-cell heap limit in
the manifest. It adds task-private arrays retained across pure scalar
prefixes, and ordinary authority-side allocation of temporary strings.
After their reference dispatch, tasks use the original arrays in checked
scalar results; workers are never handed arrays or mutable heap access.
The adapter rejects images that register soft cells under this profile:
collector-visible soft-reference behavior is not represented here. A
heap trap, malformed outcome or omitted typed effect cannot be accepted
as a complete capture.

At each native width 2/4/8 the test requires an ordinary allocation-
triggered collection to validate live typed root packets at that full
width, with nonzero surviving roots, both in capture and original-width
replay. A workerless and a separate native single-lease replay verify the
same logical records and scalar results at the same heap limit. Physical
collection positions and root validation counters are evidence, not
replayed effects. The supported fixture exposes no weak references,
finalizers, wall clock, direct host output or other collector-observable
behavior; the typed virtual host and scheduler events must be identical.

### Native local yield and physical peer resume

A separate, explicit overlapped diagnostic enables native local-queue
yielding and verifies a physical peer worker resumes the next detached
scalar graph. Each of 2/4/8 workers is exercised against two logically
different workloads: direct parked-channel delivery at quantum 1 and
virtual scope cancellation at quantum 3. Each case is captured once.
Capture and same-width replay require actual native yields, steals and
verified successor-graph execution on a peer, not an interchangeable
thread count or an injected scheduler event.

The six same-image archives must match the workerless oracle byte for
byte and replay without workers, with the separate one-worker exclusive
lease, and at their original native width with verified peer resume.
The initiating worker and resumed worker are deliberately absent from
observable records. The test's forced timing bounds witness the local
handoff; they do not measure performance or cover arbitrary hostile
thread delays. Evidence is installed-SDK Linux on this host. Unvalidated
architectures, arbitrary shared managed state, migrated live provider
operations, and general multicore M6 qualification remain out of scope.

### Timed scoped receipts in one SDK App heap

The synthetic shared-heap adapter in `server/scoped_app_replay` uses the
installed SDK's scoped App image and private binding overlay. The
manifest binds the exact image, fixed virtual request plan and bounded
reference profile. One `Execution` owns all three request scopes and a
shared guarded value. Two scopes have overlapping local permit receipts.
The fixed plan completes the second request first, advances a pure
synthetic clock to the first request's deadline, and admits a third
request into the retired physical slot. The first request publishes no
reply; the second and third read and update the same App state. This is
a finite long-lived-heap fixture, not an unbounded service capture.

The archive binds each receipt to its originating VM task, context
scope, exact host sequence, operation type and logical request ordinal.
It records only accepted receipt issuance, local delivery, the logical
deadline advance and abort, the VM cancellation notification's completion,
and retirement after owner-scope exit. Pending provider ownership is
verified through `Execution::scoped_host_request_scope`. Typed scheduler
events and a digest of the exact dispatcher task sequence are verified
on a fresh reference execution. Buffered reply intents are independently
hashed and validated; no network response is exposed. Physical mailbox
domain, slot incarnation, thread and real clock are not archive fields.
Their checks remain inside the real registry. The fixture also checks
stale receipt rejection across deadline and physical slot reuse.

Both paths instantiate the actual `ScopedAppRegistry` with its pure
synthetic clock. Advancing the captured logical deadline never affects
a live clock. The ABI validators cannot invoke a real provider, and
replaying the in-memory registry does not send an effect. Negative
checks alter task, scope, sequence and request ordinal, reorder or omit
a deadline outcome, truncate the envelope, exceed capture capacity or
change the bound image. Unsupported provider/transport behavior,
concurrent authority ownership, real timed sockets and crash recovery
are excluded.

### Authenticated prepared dynamic App capture

The Linux `server-prepared-scoped-replay` diagnostic starts a dedicated
authenticated child using the same sealed SDK image and kernel confinement
as the prepared scoped service test. Its synthetic transport is separate
from the HTTP relay: only exact enumerated bodyless NWM2 Assign and
BodyEnd frames, one optional Cancel, and bounded synthetic deadline grants
are accepted. The child validates each frame through the real NWM2
sequencer, then exercises the SDK-compiled dynamic App, ordinary spawned
scopes and the real scoped request registry. There is no capture option in
the installed worker and no capture of private request fields by default.
The allowlist rejects arbitrary targets, headers, IDs, bodies or reply
contents. A diagnostic guest trap is an observed outcome, not successful
request work or a complete record of abrupt child death.

The trace binds the exact approved image, diagnostic profile, and
explicit synthetic NWM2 input. It records accepted permit and response
outcomes at the owner, with task, scope, provider sequence and logical
request ordinal; actual scope terminal dispositions; value-checked
buffered intents; scheduling events; and a committed dispatch digest.
Physical process IDs, queue timing, and real deadline epochs are not part
of the logical record. The archive is exported only after bounded
completion, over the dedicated authenticated test channel. The offline
replay driver has no socket interface or callable provider. It
reconstructs the same App state with a pure virtual clock, checks all
typed records and fails if a pending receipt, ownership change, order,
reply disposition or terminal result does not match.

The corpus varies arrival order, which scope owns the held receipt,
timed versus explicit cancellation before or after the peer response,
and a guest trap after response acknowledgement with another scope
outstanding. A normal request updates the shared state observed by a
later request; a trap cannot release the staged response or complete its
held peer. Repeated capture proves byte identity independent of child
identity. This is distinct from the earlier fixed in-memory shared-heap
archive; neither profile is public, interchangeable, or a general
parallel or rolling-service replay guarantee. Real client socket timing,
deployment effects, authentication contents, arbitrary scope capture,
and recovery after an OS-level process fault remain outside this profile.

### Live signed child results at plain Join commit

The installed-SDK worker-join diagnostic records typed signed i32 child
results from the actual reference authority, not from console output or
a subsequent reconstruction of generic task observations. For a parked
plain join, the authority publishes the observation after validating the
exact child and writing the parent's suspended result slot, and before
making that parent runnable. The successful child Finish therefore
precedes the value and the receiving parent's Wake follows it at the
same tick. An already finished child's synchronous result read is a
distinct observation. Worker-returned values, stale permits that fall
back to the interpreter, and ordinary reference results all pass through
the same boundary. Lease identity, worker number, and frame addresses
are not observable.

This separate internal archive binds the exact SDK image, fixture
inputs, and reference configuration. Each record carries the logical
parent, child, spawning scope, operation sequence, tick, result bits
and parked/immediate phase. Replay re-executes the legal authority
operation and verifies the record before the parent can continue; it
cannot substitute a value or call a live provider. The only installed
fixture import is replaced by an in-memory validating virtual console.
Capture pre-reserves bounded journal space. It cannot export a complete
archive after exhaustion or an unsupported operation.

The corpus covers ordinary execution, a cancelled parent scope,
alternate schedule selection and a checked child overflow; true native
1/2/4/8-worker recordings are checked against workerless and
corresponding-width re-execution. The test requires an actual
worker-sourced parked wake, verifies that a deliberately rejected permit
produces the same authoritative observation, and rejects modified or
missing values, identities, phases and ordering. It does not qualify
select arms, managed child results, arbitrary host actions, or general
parallel replay. The v1–4 trace formats and default execution remain
unchanged.

### Verify an ordinary FIFO handoff before publishing it

The internal ordinary-channel claim profile validates one exact
signed-i32 send to a plain parked receiver at the canonical reference
authority. It matches the channel number, sending and receiving
logical tasks, receiver registration tick, active scheduler tick,
archive ordinal and scalar bits while the receiver remains at the
head of the FIFO. The check runs before removing the waiter,
stashing the payload, publishing the transfer or making the receiver
runnable. It does not select a different waiter, manufacture the
recorded value or call back into the VM. The post-commit observation
is separate and requires the actual send, receive and wake sequence.
A divergent or capacity-exhausted run is abandoned, not resumed.

The compiled fixture has no provider imports. It compares recordings
and replay under real native 1/2/4/8-worker handoff preparation and
workerless reference execution. Three cases deliver to parked peers,
cancel all receivers before delivery, and commit one delivery before
cancelling the other receivers. They verify that cancelled waits
receive no value and previously published transfer is not undone.
Incompatible candidate identities, sequence, tick, payload, and
missing or moved records are rejected before transfer notifications;
the intended receiver remains parked in the actual VM. The archive is
private to the fixture's exact same-build image and reference
configuration. Other channel operations, select eligibility,
recording arbitrary live providers, and general parallel task
eligibility remain outside this profile. The old channel archives
and v1–4 replay continue to use their established semantics.

### Bounded replay qualification matrix

Run `ctest --test-dir <build> -R '^nvm-bounded-replay-qualification$' -V`
with the installed SDK fixture available. This dedicated test compiles
the real scoped reference fixture and writes a versioned
`bounded-replay-qualification/qualification.json` receipt only after all
required cases succeed. A failed invocation removes an older receipt
at that location. The archive binds the exact image; the report gives its
SHA-256 and explains which diagnostic, not production mode, was tested.

The matrix requires buffered and direct transfer, an immediate two-ready
select, a parked select that receives the correct value, and a parked
select that cancels without taking that value. It varies fixture inputs,
scheduler quanta, and virtual deadlines. Both parked outcomes must also
pass in runs with ordinary GC while the full native width has verified
rooted escrow packets. Collection and channel commit need not occur
simultaneously. Those two pressure cases must preserve the corresponding
non-pressure operation outcomes.

Each required case has a workerless reference recording and separate
native 2/4/8-width captures, with actual verified worker transitions,
peer resume, or full-width collection-root evidence appropriate to the
case. A captured archive is re-executed workerless, under the genuine
one-worker implementation for that route, and at the original width.
Exclusive single lease is not described as one-worker overlapped escrow.
No providers are dispatched outside the fixed virtual clock adapter.

The report counts exact profile/archive identities, ordered typed
streams without manifests, unordered operation-outcome projections,
scheduler digests, and physical topology witnesses independently.
Re-running an unchanged archive at another width does not make it a new
workload. The qualification is bounded to this SDK fixture, tested host
and reference authority. It does not satisfy the 1,000 general-parallel
capture target, qualify arbitrary managed sharing or providers, or
demonstrate product-ready multicore M6 replay.

### Resident continuation results into an authoritative handoff

The private Linux `nvm-resident-channel-replay` diagnostic composes
rooted resident FIFO execution with the ordinary scalar channel gate.
The tested SDK image uses the resident FIFO test's existing verified
NVR transformation: two dependent true graph operations precede a
real scalar consumer, with the remaining reference polls unchanged.
Twelve scoped tasks own managed arrays while resident workers evaluate
the eligible scalar continuations. At widths greater than one, the
test requires a successor fragment to resume on a physical peer.
Subsequently the authority uses the combined task results as the
payload of one genuine send to a parked receiver. The trace verifies
the exact channel claim before its waiter or payload is mutated,
checks the published outcome, and verifies the full reference
dispatch digest. The fixture has no host imports. A bad claim is
rejected in workerless and full-width execution while the receiver
remains parked and the publication callback has not run.

The manifest includes the exact transformed image and logical input,
not a physical worker count. The test distinguishes two payloads and
their independent outcomes from the cross-product of actual 1/2/4/8
native recordings and 0/1/2/4/8 re-executions. Unsupported topology and
a trace belonging to a different logical input are rejected. The
opt-in compiler-independent runtime gate permits only the
specialized channel observer alongside pure native frames. Arbitrary
task observers, experimental store execution with a channel observer,
and other admission restrictions remain unchanged.

This closes one integration gap, not M6. The resident path still
publishes verified fragments in canonical reference order; its
workers cannot independently linearize arbitrary shared operations.
The tested archive is an internal same-build profile, not a supported
general v5 policy or compatibility promise. M6 still requires a
complete observable-operation and dependency model for the eventual
parallel authority, reference and cross-width validation of that
model, coverage of all supported providers and shared runtime
operations, and the independent 1,000-varied-execution corpus on
that actual system. Preserving legacy command behavior and passing
the bounded CTest corpus do not fill those gates.

### A real VM host boundary followed by the resident channel effect

`nvm-resident-host-replay` composes the rooted resident FIFO fixture
with a single genuine synchronous `neura.clock.monotonic` v1 import.
The worker activity must be witnessed before that request appears.
All widths and the workerless reference use the same 96-step slice
allowance for this fixture so the eight-worker path can reserve a
whole wave without changing the logical schedule.
The archive records its actual VM task, import, sequence and tick;
the capture embedding supplies one controlled signed-i64 time
observation without reading the platform clock. Completion is
published only after the matching request and representable answer
have been committed to the bounded archive. The application combines
the returned value with its joined native results, and the ordinary
channel claim gate checks that exact payload before delivery.

Replay has no capture source, host registry or platform provider.
It validates the pending VM request and obtains the archived typed
value through the replay gate, then completes the actual suspended
VM. A changed legal-range observation feeds the guest, but its
incompatible channel claim fails while the receiver is still parked.
Wrong import or completion identities, a missing outcome, or an
unrepresentable signed value fail before the VM receives a completion.
The profile rejects images containing any other import. This is an
end-to-end proof of one controlled effect outcome, not arbitrary
provider replay, HTTP recording, or general M6.

### Experimental lossless observable channel stream

The optional reference VM stream is a transaction boundary rather
than an observer that reconstructs events after delivery. The
embedding owns a bounded journal and supplies a manifest binding its
verified image, input and profile. The VM attaches one stream to one
execution. At each represented transaction it validates the exact
candidate and reserves a journal entry before modifying shared
state. Only the authority acknowledges the entry after publication.
A completed guest status and no unretired waits are required to seal
the archive. A capacity failure, divergence, unsupported operation,
trap, or abandoned execution cannot produce a complete archive or
resume after refusal.

The first protocol covers a signed-i32 unbuffered receive
registration, a direct send to its parked FIFO receiver, and an
explicit scope cancellation that revokes at most one such waiter.
The VM checks the registered wait generation against both the
authoritative registration and the actual queue entry. A replay
candidate must match the active actor, waiter, channel, generation,
turn and value or affected scope. The preflight occurs before popping
a receiver, writing its value, waking it or setting an affected
scope's cancellation flag. Cancellation following an accepted
handoff has no waiter to revoke and cannot undo the accepted result.
Wait generations are private logical identities; the default
scheduler and older trace formats do not use them.

The compiled diagnostic checks repeated waits by the same task and
channel, cancellation before and after delivery, changed or missing
transactions, small journal budgets, unsupported multi-wait
cancellation, and incomplete-prefix refusal. It verifies the actual
receiver state and lack of a cancellation mark after rejected
handoffs and scope cancellations. Legacy v1–4 methods cannot be
combined with this stream; ordinary legacy use is checked separately.

This is lossless only for the specified channel protocol in the
reference scheduler, with no platform clock, native workers or host
providers. It does not represent independent scheduler effects
generally. The channel-only policy does not admit timer expiry;
multi-wait cancellation uses the separate policy below with
atomic journal reservation for the whole affected set. Buffered or reverse
delivery, select, arbitrary provider outcomes, and a general
parallel event model remain unqualified. There is no public v5 mode.


### Compound scope expiry under a virtual clock

The private `nvm-observable-scope-deadline` mode adds an opt-in
deadline-enabled stream policy. It represents one armed absolute
scope deadline, with a monotonically assigned timer generation, and
one affected live ordinary receiver. The exact timer and affected
wait are authorized as a two-record batch after inspecting the real
deadline map and receiver registrations. Both credits or replay
matches must be available before the VM removes the earliest
deadline, marks it passed, sets the scope cancellation bit or wakes
the receiver. Publication uses the same canonical cancellation as
the explicit-cancel path. One accepted record never authorizes this
compound action by itself.

The installed-SDK fixture uses only a private standard-library
binding to arm the real `scope.set_deadline` operation. It contains
no host imports. The driver supplies virtual time before, at and
after the deadline. Another task is already parked in an independent
scope on a different channel; it remains parked across expiry and
then receives its expected payload. A fixture with two affected
waiters is refused; it is not encoded as a supported multi-wake.
Replay checks repeated byte-identical logical order, corrupted timer
generation or clock sample, a bad or missing second record, and lack
of sufficient credits even when the first record could be reserved.
After rejection the diagnostic compares the actual linked deadline,
its flags and both real receiver states; retrying clock advancement
on the abandoned VM also fails.

This remains separate from the channel-only policy and legacy
traces. Simultaneous deadlines, timer-object waits, replacement or
disarming of a live observed deadline, arbitrary providers and
parallel linearization are unrepresented. They need distinct
audited commitments before they can enter any general v5/M6 mode.


### Bounded explicit scope cancellation

The internal `ScopedCancelBatch` stream policy admits one explicit
scope cancellation affecting up to eight ordinary unbuffered signed
32-bit receivers, including waiters on independent channels. Its
multi-receiver envelope records the expected count followed by one
channel, task and registration generation per canonical ascending
task ID. The VM validates all affected FIFO registrations without
changing them, then reserves every record or matches every replay
record before marking the scope or waking any receiver. An omitted,
reordered, wrong or added suffix aborts the execution before the
first cancellation effect. Insufficient capacity aborts even if
all but the final receipt fit. No incomplete capture can be exported.

The no-receiver and single-receiver records retain their prior
representation. The separate deadline policy still requires exactly
one affected receiver and preserves the timer/cancel envelope.
Multi-arm waits, timers, buffered channels, provider operations and
other parallel synchronization are not added by this policy.
`nvm-observable-cancel-batch` checks recipients across two target
channels and confirms a third, independent receiver survives with
its original registration. On rejection it inspects the actual
queue positions, generation, and scope cancellation state.


### Synchronous host checkpoint and process restart

The private `ClockCheckpoint` embedding is the first combination of
the bounded authoritative stream with a real host observation. It
admits exactly one import signature: `neura.clock.monotonic` v1,
no arguments or callbacks, a nonnegative signed 64-bit successful
response. Its ordinary Host exit builds and validates the copied
request, then reserves both intent and answer credits before the
capture run accesses the synchronous clock service. On replay, the
stream has no provider capability; it matches request and answer
against the sealed archive. The resulting scalar goes through the
ordinary pending-frame completion path. Only successful conversion
publishes the pair. A refused host pair closes the stream without
changing the request sequence, pending result, armed deadline, or receiver
queues. Asynchronous service ownership and cancellation are untouched.

The installed-SDK fixture binds the exact bytecode and fixed fixture
configuration into the manifest, uses the maintained monotonic
clock on capture, and seals a file only after the guest completes.
A fresh process replays that data without creating a host registry.
The recorded clock value determines a real channel payload. The
same fixture checks virtual scope expiry and cancellation with two
previously parked receivers, refuses a truncated file on restart,
and inspects pre-commit state after wrong host/timer records. Capacity
shortage causes zero clock calls; interruption and unsupported host
responses never yield a complete file.

This is not an authenticated trace format, a crash-durable write-ahead
log, or a general checkpoint of a live VM. Overlapping/cancellable
providers, external writes, arbitrary provider failures, live
service-state restoration and general parallel replay remain
unqualified. No public v5 mode is enabled.


### Owned asynchronous read-only host transcript

The next internal fixture exercises two ordinary mode-1 HostWaits
using the maintained `neura.clock.sleep` v1 provider and the actual
pending-request loop. Both requests begin at virtual time zero and
are genuinely parked in independent VM scopes. Only a successful,
void completion is representable. The coordinator reserves both
the copied intent and its eventual terminal record before the
driver may submit work; outstanding terminal credits remain
owned by their receipts until actual delivery publishes them.

A receipt binds the VM task, structured scope, request sequence
and a nonrecycled generation. Immediately before delivery, the
owner checks the real parked request through the canonical VM
query. Replay selects the next eligible receipt from the archive
and checks its tick, identity, and bounded monotonic completion
sample. It never constructs a provider or pending-request loop.
No production scheduler, request ownership, or managed-root
publication code is changed by this fixture.

`nvm-observable-ordinary-async-host` records one case where the
second request finishes first and another where both are ready in
the same check and the driver returns them in request order.
Replay follows the selected archive, not live timer or readiness
events. A refused terminal leaves the VM pending entries and managed
waits unchanged; a completion already removed from the driver
queue is discarded rather than delivered. A denied provider start, abandoned work,
stale receipt, or prepared but undelivered answer cannot produce a
complete archive. Capacity shortage is checked before submission.

This profile does not qualify composition with the experimental
persistent-root custody probe. Cancellable operations, external
write effects, provider-dependent failures, and general parallel
M6 qualification remain out of scope.


### One ordered stream for scoped expiry and ordinary async completion

The private `ScopedAsyncCheckpoint` policy owns one journal or
replay cursor for both the authoritative VM scope/time records and
its two-slot owned ordinary host transcript. Held async terminal
credits consume capacity in that same journal. The stream cannot
finish normally while a host receipt is live or prepared but not
delivered. Abandoning either side releases both forms of
reservation and prevents export. There is no switching between
independently valid archives.

Admission is limited to Tier-0 reference execution, exact host
scope tracking, and one ordinary noncancellable overlapping
`neura.clock.sleep` v1 import. The VM continues to park that call
through its existing scheduler and returns its copied request.
Just before delivery, the Execution boundary revalidates the
exact live task, owning scope, sequence, staged receipt and
scheduler tick, plus the sanctioned successful void reply. The
wrapper refuses a wrong delivery before the canonical pending
map can be consumed. Normal conversion runs as before, followed
by publication through the one stream. A prepared host terminal
cannot be bypassed by advancing the VM or clock, and a future
sample cannot jump an earlier scope deadline (deadline-first at
a tie for this policy). Committed scope and host samples share a
nondecreasing virtual-time floor.

The SDK fixture overlaps two standard-provider wait operations
under virtual time with a parked receiver in an independent timed scope. Its
archive orders the early host delivery, scope expiry and
cancellation, then the late host delivery. Replay uses the data
only. A wrong native delivery order or shape, archive divergence,
and insufficient compound credit are rejected while checking
actual pending scopes, receiver queue membership and timer
registration. The mode explicitly rejects the persistent H1
custody diagnostic and does not support cancelling a scope that
contains a parked host call, external effect writes, a public v5
format, or general parallel M6 qualification.


### One cancellable HostWait at an authoritative scope deadline

The experimental `ScopedCancellableAsyncCheckpoint` policy
represents one actual mode-2 `neura.clock.sleep` v2 request,
started at virtual time zero in the scope whose deadline is
selected before the driver polls. With the maintained provider
and its canonical pending-request cancellation probe, expiry
before the sleep is ready returns error 15; expiry at or after
readiness preserves success even though cancellation was routed.
The choice is determined at the expiry sample, not inferred from
an application's result or from a later external response.

Before touching the scope, timer, or cancellation queue, the
reference owner prepares storage for exactly one native notice
and reserves an atomic deadline and host-choice pair. The actual
task, scope, sequence and generation must match the coordinator's
live receipt. Its terminal record already has reserved credit.
Replay also checks that exact next terminal without consuming
it, so a missing, reordered, or inconsistent terminal suffix
cannot cause even the expiry to commit. Only then does the
canonical scheduler mark the scope and enqueue the notice.

Delivery cannot consume the VM pending registration before the
one canonical notice has been returned. The pre-delivery guard
requires the same parked task and chosen success or typed
error-15 payload. Conflicting late or duplicate receipts do not
publish an outcome or wake a peer. The read-only diagnostics
can inspect the actual pending registration after cancellation,
but do not confer any of the App-facing delivery permissions.
An abandoned or partially delivered run cannot seal.

The installed-SDK fixture checks an independent real channel
wait throughout the race and exercises provider readiness before,
at, and after the scope expiry. It uses the maintained asynchronous
provider during capture and constructs no provider during replay.
This remains limited to one pending ordinary sleep and the
defined virtual-clock schedule; no arbitrary cancellable host
operation, concurrent provider side effects, H1 custody diagnostic,
general parallel replay, or public v5 mode is qualified.


### Resident scalar computation under observable channel authority

The private `ResidentChannels` policy admits the existing bounded
resident native FIFO proof only for pure scalar fragments at a
one-poll quantum, with one, two, four, or eight native workers.
It rejects native store ownership, prepared Spawn, native Join
park/reissue, competing scheduler observers, provider modes, and
the existing GC/H1 proof combinations. Workers can evaluate
copied scalar operands, and the existing owner/steal protocol
still verifies frame and root custody, wave identity, and the
exact physical trail before reference retirement. They never
invoke an observable stream or publish a shared channel effect.

`nvm-resident-observable-stream` uses the existing verified NVR
fixture transform: two dependent worker-evaluated scalar blocks
feed a real subsequent reference-owned calculation, whose
independently computed signed 32-bit total is handed through an
ordinary unbuffered channel. The one reference authority
reserves the original receiver record and validates the exact
handoff against its queue and generation at the actual commit.
Workerless controls and native captures at widths two, four and
eight produce identical observable bytes and can reexecute at
one genuinely active native worker, without any provider.

The fixture checks real peer steals and stale lease refusals,
then rejects wrong payloads, receiver IDs, generations, missing
records or insufficient journal capacity without changing the
actual registered waiter. A bounded startup failure, refused
publication capacity, or refunded reservation leaves an
unsealable prefix if execution is abandoned at that point.
A later valid fallback can still finish the same logical
archive. This does not establish ordering of effects performed
by parallel workers; all such effects here remain on the
canonical reference owner. No public v5 mode is enabled.


### Prepublication contract for ResidentScope issuance

An ordinary resident continuation must not derive language
replay order from a physical worker, queue slot, claim tenure,
incarnation, or an event delivered after a task is published.
The first `ResidentScope` pilot retains the single reference
authority for Spawn and other shared language operations.
Its task observer is already too late for precommit replay:
the real child has been initialized and queued at that point.

`ResidentIssueReplay` is an executable prerequisite for exactly
one ordinary Spawn and one scalar completion. It uses the
conservative Journal or Gate with a single logical order. A
candidate binds its live parent, owning scope, next logical
child ID, exact same-image NVR function/block site, checked
target and call shape, joinability, and logical tick. Neither
a physical slot nor a managed argument is exposed. The
authority reserves issue and terminal together before the
first child publication. Replay checks the expected issue and
presence of its exact logical terminal before an issue can be
published. The terminal result and live owner are checked
before completion; a mismatch, extra receipt, abandoned grant,
or failed VM outcome cannot seal an archive.

The eventual VM call site belongs after the ordinary Spawn
ownership, transfer, frame and resource checks, and before
incrementing the canonical child identity or publishing either
queue. Its owner must present the live context, reserve any
required queue/storage capacity, and publish only after both
the canonical task and the strict mirror accept the transition.
Completion must check the actual logical child at the
authoritative result boundary before changing any frame or
queue. Any throwing or rejected publication aborts the
archive; a post-publication observer must not substitute.
Record the exact image and runtime profile in the manifest.
Further task transitions and run outcomes need their own
audited commitment vocabulary before the combined mode can
be enabled.

`nvm-resident-issue-admission` exercises the adapter with the
real strict-claim substrate, including a physical peer steal,
stale-tenure refusal, and replay in a fresh one-worker coordinator.
It verifies journal shortage, actual rejected queue admission,
and exact issue/result refusal without publishing or completing
the affected strict task. It deliberately does not attach to
the VM dispatcher or qualify ResidentScope replay.


### Bounded interleaved issue and terminal receipts

`ResidentReceiptTable` extends the independent Spawn prerequisite
to up to 32 live logical child receipts, each holding its terminal
credit across intervening issues and completions. Replay validates
the full bounded issue/terminal grammar before admitting any work,
then checks each exact logical operation at preparation. Its table
is preallocated, and a physical coordinator incarnation, strict
task slot/generation, and current claim are checked locally but
never serialized. A reused slot cannot turn a retired or foreign
receipt into live completion authority.

The `nvm-resident-receipt-table` fixture uses real strict queue
operations for three issues with overlap, out-of-issue-order
completion, same-slot reuse, and one-worker park/resume replay.
The planned exact VM hook qualification, including the earlier
outer-child Return cut and unchanged state on rejection, is in
[ResidentScope Spawn/terminal replay qualification](NVMSpawnTerminalReplay.md).
The table is not yet attached to ResidentScope or public replay.


A structured receipt run also rejects completion of a parent with a
live recorded child. Logical scope IDs stay bound to one owner even
after all receipts for that scope are retired. A move-only archive
capsule validates and owns the decoded bounded record set before
startup, then binds only once to the fresh strict coordinator; it
does not retain the input byte buffer. This remains an admission
prerequisite, not a claim that the VM hooks are installed.


The first actual VM hook, [NVMSpawnTerminalReplay.md](NVMSpawnTerminalReplay.md),
connects the bounded authority only to one ordinary host-free ResidentScope
Spawn and its exact signed-i32 outer terminal. It does not attach the general
observable channel or host stream, alter paired worker dispatch, or enable
a public replay format.

### Private resident FIFO W3 to W1 transcript

A closed internal execution path captures three-worker, quantum-one, Tier-0
resident FIFO work and checks it against a new single-worker resident
execution. It uses the existing conservative v5 Journal and Gate with
domain-separated private shared-operation phases; other v5 profiles and
legacy traces do not change. The manifest binds the exact compiled image
bytes, ordered input arguments, and the fixed runtime profile. Logical rows
contain no native worker indices, allocator addresses, or physical timing.

A selection row is authorized before choosing the exact ready FIFO head.
Each canonical block reserves recording capacity and checks its identity
before its logical charge; after evaluation, its selected exit and a
64-bit fingerprint of the graph output lanes (or the exact checked
arithmetic fault node) are checked before canonical application. The
fingerprint is a bounded divergence check, not a cryptographic proof of
every value or an archive of managed object data. The terminal commit
checks the exact task, tick, block count, source site and result/trap
fingerprint before terminal publication; capture is sealed only after
actual teardown. Replay reruns checked operations instead of injecting
archived results. There are no external provider effects in this profile.

Capture also requires a live Machine proof: a third canonical poll from a
fully retired distinct-frame wave, or a real overlapping middle arithmetic
trap with the last task unspent. The proof is not a logical event replay
must fabricate. The fixture checks the captured proof against the actual
typed rows and verifies exact outcomes, FIFO choices and charges on a
fresh single-worker coordinator. A program that only ran under too-short
slices cannot seal a multiworker capture. Exhaustion and abandonment mark
capture incomplete; divergence of a valid archive is reported separately
and cannot continue or publish an unauthorized transition. The short
journal test ties the last accepted poll to the same actual parallel wave
and its exact restored suffix before a second selection or charge.
This is not an authenticated claim about who produced an archive.

These rows check canonical control flow for the supported resident subset,
not general replay of all shared-state or I/O operations. Hosts, timers,
arbitrary synchronization, observers, relaxed atomics, other scheduler
policies and unsupported faults are outside this profile. No new CLI,
default, general M6 qualification or speed claim follows from this proof.

### Closed normal numeric adoption capture

The private adopted FIFO v5 policy is distinct from the cohort policy.
It validates bounded archive integrity and its image/input/policy manifest
before loading replay bytecode and starting a VM. Its closed profile is
host-free Tier 0/q1 with empty arguments and fixed resource limits, sound
normal terminal only, real two-worker numerical adoption in capture, and
a separately constructed normal one-worker ResidentScope execution in
replay. The old cohort policy, public v1–4 format, and public-side refusal
to record the experimental scheduler are unchanged.

The tape contains only the existing canonical Selected, Block, and terminal
row grammar. The authority reserves the exact A block record before
offering its frame to workers; rejection or fallback releases this ticket
without a row, and only the real canonical charge can consume it. Each
accepted numeric row captures the actual bounded output lanes and exit
from the original-input graph, using the same canonical wire fingerprint
as ordinary FIFO blocks. No provisional slot writes, receipts, root
addresses, or worker tickets enter the tape. B has its original frame
restored before A commits and can publish tape rows only after the actual
FIFO selection and each canonical B step. Replay evaluates and applies
ordinary NVR with one worker, not adopted deltas. Concrete W2 adoption
provenance is independently validated against the logical row triplet
before a normal capture can seal.

Trap/limit terminals, cancellation, channels, timers, host and native
effects, unqualified state operations, mutable observers, and alternate
budget/scheduler configurations are not supported by this profile. A
selected latent cancellation or message-trap arm is refused before
commitment. Exhaustion, an unqualified terminal, and abandoned
reservations do not become a successful capture. The native scheduler's
existing non-recorded adverse cases are not claims about this replay mode.
