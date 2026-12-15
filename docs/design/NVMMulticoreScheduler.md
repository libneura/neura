# NVM Multicore Scheduler and Enterprise Service Runtime

**Design specification.** This document defines the target architecture and its acceptance criteria. It does not change the [concurrency rules](../lang/Concurrency.md) or the [NVM execution contract](../runtime/NVM.md). Section 2 records a historical baseline for reproduction, not measurements of this branch. Performance targets and milestones are not release claims.

## 1. Mission

Establish Neura as a competitive general-purpose and enterprise backend runtime capable of delivering high sustained throughput, predictable tail latency, efficient multicore execution, and strong operational guarantees without compromising the language's memory safety, compiler-enforced task isolation, structured concurrency, or deterministic replay capabilities.

Neura shall pursue the execution efficiency of optimized native applications, the concurrency capabilities of modern managed runtimes, and the deployment simplicity expected of contemporary backend platforms.

The primary competitive reference for this project is an optimized Java virtual-thread service operating under equivalent CPU, memory, latency, correctness, and application requirements.

The project shall not measure success exclusively through scheduler microbenchmarks, task creation rates, or isolated HTTP throughput. Its defining measure shall be useful application work completed within a controlled resource budget and defined service-level objectives.

### 1.1 Competitive differentiation

Neura shall distinguish itself through the combination of:

- Compiler-enforced isolation between concurrent tasks.
- Memory-safe parallel execution.
- Structured concurrency with explicit task lifetimes.
- Deterministic replay of supported recorded executions.
- Predictable resource consumption.
- Efficient multicore scheduling.
- Low-overhead application initialization.
- Integrated service lifecycle and observability capabilities.

These properties shall be treated as architectural requirements rather than optional performance trade-offs.

### 1.2 Project tracks

The project consists of four coordinated engineering tracks:

- Track A — Service execution architecture: Eliminate unnecessary process lifecycle and request initialization costs.
- Track B — Scheduler and runtime efficiency: Optimize the existing execution path before introducing additional concurrency.
- Track C — Multicore execution: Implement a production-grade parallel scheduler, memory-management architecture, and deterministic replay protocol.
- Track D — Enterprise operations: Establish resource governance, security, observability, deployment, resilience, and operational support.

Track C is the principal architectural milestone. Tracks A and B address foundational performance constraints, while Track D establishes the conditions under which the runtime may be considered production-ready.

---

## 2. Architectural baseline

The initial architectural assessment is based on Neura's `main` branch at commit `ff7e996`.

All source locations, benchmark results, and implementation characteristics shall be reproduced and verified during M0. Historical measurements are investigative evidence, not guaranteed characteristics of subsequent builds.

| Area | Baseline finding | Reference |
| --- | --- | --- |
| Scheduler | One scheduler, one execution thread, ordered task map, FIFO runnable queue | `src/nvm/machine.cpp:1275` |
| Task switching | Task frame stacks are moved between execution contexts | `src/nvm/machine.cpp:2441` |
| Preemption | Polls at calls and loop back edges, with a nominal quantum of 1,024 | Concurrency §10.2 |
| Heap | One heap per execution, global handle allocation, non-moving stop-the-world collection | `src/nvm/heap.hpp:64`, `NVM.md` |
| Driver | Single-threaded driver with repeated pending-request wait-set construction | `src/nvm/driver.hpp:7`, `src/nvm/pending_requests.cpp:821` |
| Blocking operations | Certain file and DNS operations block the execution thread | Concurrency §10.4, §16 |
| Optimization | Inlining restricted in task-enabled images | Concurrency §8.1 |
| Native interoperability | Task-enabled images cannot contain specified foreign operations under C15 | Concurrency §16 |
| Existing multicore execution | `Parallel.map` with isolated heaps and transferred values | Concurrency §12 |
| Server host | Process-per-request architecture | `docs/design/Backend030.md` |
| Computational performance | Reported geometric mean of 3.87x slower than Java in selected single-threaded benchmarks | `docs/Benchmarks.md` |
| Platform coverage | Concurrency validation primarily on Linux | Concurrency §16 |

Historical measurements requiring reproduction include:

- Approximately 3,922 HTTP requests per second on an eight-core configuration.
- Approximately 1.01 milliseconds of CPU consumption per request.
- Approximately 3.3 microseconds per measured channel hop.
- Approximately 7.6x scaling on eight workers for the existing `Parallel.map` workload.
- Approximately 0.43 KB of measured incremental memory per parked task.
- Significant degradation in tail latency during large task bursts.
- Disproportionately poor performance in allocation-intensive computational workloads.

### 2.1 Existing architectural assets

The implementation shall reuse established infrastructure wherever its correctness and suitability have been verified:

- `Parallel.map` worker infrastructure.
- `PortableGraph` value transfer mechanisms.
- Shared `TierCache` infrastructure.
- Existing transferability checks and `TRNS` metadata.
- Existing task isolation rules.
- Existing scheduling polls and safepoints.
- Existing host-request recording infrastructure.
- Existing structured task scopes.
- Existing driver and provider abstractions.

Reuse does not imply that components designed for isolated parallel items are automatically safe for general shared-runtime parallel execution.

Each reused component shall undergo a concurrency and lifetime audit.

---

## 3. Goals, non-goals, and invariants

### 3.1 Goals

1. Execute ordinary `scope` and `spawn` tasks across multiple CPU cores without requiring source-level concurrency syntax changes.
2. Preserve Neura's memory-safety and task-isolation guarantees under genuine simultaneous execution.
3. Reproduce supported recorded parallel executions across different worker counts.
4. Eliminate avoidable process creation and per-request initialization costs.
5. Support long-lived, stateful enterprise services.
6. Maintain predictable latency under sustained load and resource contention.
7. Approach and subsequently exceed optimized Java service performance on representative workloads.
8. Preserve the reference scheduler as a semantic oracle.
9. Provide production-grade operational controls and diagnostics.
10. Enable future compiler and memory-management improvements without requiring another scheduler redesign.

### 3.2 Non-goals

The project shall not introduce:

- Unrestricted shared mutable memory.
- Detached or unstructured tasks.
- Unbounded channels.
- Mandatory `async`/`await` syntax.
- A separate concurrency model for backend applications.
- Silent relaxation of existing ownership or transferability rules.
- Arbitrary native code execution inside a purported memory-safe isolation boundary.
- Mandatory runtime JIT compilation.
- Distributed execution or cross-machine task scheduling.
- Transparent replay of arbitrary external systems.
- A complete replacement for the broader enterprise application ecosystem.

CPU-bound language performance remains part of Neura's broader performance strategy. This project shall improve CPU-bound execution where scheduler, compiler, allocation, or memory-management changes directly contribute, but shall not require solving every existing computational performance deficit.

### 3.3 Mandatory invariants

The following requirements apply to every supported execution mode:

- All executions must be legal under Neura's memory model.
- No task may execute simultaneously on more than one worker.
- Ownership and aliasing rules remain valid across task migration.
- Shared scheduler operations must have explicitly defined linearization points.
- Per-object FIFO guarantees must be preserved for eligible, registered waiters.
- Runnable-queue FIFO ordering is not a language-level guarantee.
- Task switching occurs only at defined scheduling boundaries.
- Cancellation remains cooperative.
- `join` retains its specified uncancellable semantics.
- Resource limits must be enforced before the associated prohibited operation commits.
- A completed, cancelled, or destroyed task must not be resumed by a stale notification.
- No operation may access an object after its lifetime has ended.
- Optimized and unoptimized execution must preserve observable language semantics.
- Unsupported execution configurations must fail explicitly rather than silently weakening guarantees.

No performance optimization may override these invariants.

---

## 4. Execution architecture

### 4.1 Scheduler modes

Neura shall provide two primary scheduler implementations.

| Scheduler | Purpose |
| --- | --- |
| `reference` | Semantic reference, deterministic testing, schedule exploration, legacy replay compatibility |
| `parallel` | Production multicore execution and high-concurrency services |

Replay is an execution policy rather than an independent language concurrency model.

Supported trace formats shall determine the replay implementation and compatibility requirements.

The reference scheduler shall remain the default for:

- Language conformance tests.
- Compiler correctness validation.
- Schedule exploration.
- Runs explicitly requesting FIFO behavior through `--scheduler=reference`.
- Legacy trace replay.

Ordinary CLI runs and server requests default to `--scheduler=auto`. This policy selects one of the two implementations at startup. It does not introduce a third execution engine. See [scheduler selection](../runtime/NVM.md#the-scheduler) for the current heuristic and compatibility rules.

The reference scheduler may receive internal performance improvements, provided its documented scheduling behavior and compatibility guarantees are preserved.

Where necessary, retain a versioned compatibility execution path for legacy traces.

### 4.2 Service execution modes

Application lifecycle and security isolation shall be independent configuration dimensions.

| Service mode | Description |
| --- | --- |
| Request-isolated | Each request receives an independent execution, globals, and application heap |
| Long-lived | A persistent execution owns application state and serves requests through structured tasks |

| Isolation policy | Description |
| --- | --- |
| Process | Execution occurs within an OS-enforced process boundary |
| In-process | Multiple logically isolated executions may share one worker process |

The following configurations shall be supported where validated:

- Request-isolated execution with process isolation.
- Request-isolated execution with in-process isolation.
- Long-lived execution inside a dedicated service process.

Logical execution isolation shall not be represented as equivalent to OS process isolation.

### 4.3 Default configuration

For explicitly trusted application code, request-isolated in-process execution shall become the recommended default after its security, correctness, and lifecycle gates are satisfied.

Existing deployments shall retain their established isolation policy unless explicitly migrated.

Untrusted or mutually distrustful application code shall require OS-enforced isolation and an appropriate sandbox.

Long-lived service mode shall remain an explicit application lifecycle choice because it introduces persistent state, resource lifetime, and failure-domain semantics that differ from request-isolated execution.

---

## 5. Track A — Service execution architecture

### 5.1 A1: In-process request isolation

Replace unnecessary per-request process creation with persistent worker processes capable of hosting multiple independent application executions.

Each request execution shall receive:

- An independent execution identity.
- Independent mutable globals.
- An independent application heap.
- Independent task scopes.
- Independent request context.
- Independent resource budgets.
- Independent cancellation and failure state.
- Independent logical recording state.

Immutable program images, verified compiled code, and eligible runtime metadata may be shared.

Shared infrastructure shall not expose request-specific mutable state to unrelated executions.

### 5.2 Multiplexing independent executions

A worker thread must not remain occupied solely because a request execution is waiting for external I/O.

The worker infrastructure shall support multiple suspended executions and resume eligible executions as their dependencies become ready.

Initially, each request may continue to use reference-scheduler semantics internally while a higher-level execution dispatcher distributes runnable executions across workers.

The design shall ensure:

- At most one worker executes a reference-scheduler execution at a time.
- Parked executions do not consume a dedicated worker.
- Pending requests remain associated with their originating execution.
- Execution migration does not invalidate runtime state.
- A completed execution cannot receive future I/O completions.
- One request cannot monopolize the execution dispatcher.

Do not introduce one operating-system thread or one unbounded reactor instance per request.

### 5.3 Shared runtime infrastructure

The following infrastructure may be shared after validation:

- Immutable program images.
- Compiled machine code.
- Verified type metadata.
- Thread-safe tier caches.
- Bounded allocation infrastructure.
- I/O reactors.
- Approved connection brokers.
- Read-only configuration.

Database connection pooling and similar facilities shall use explicit service-owned infrastructure or safe host-provider abstractions.

Connections shall not be implicitly shared between isolated application heaps.

Returned connections must be reset according to provider requirements, including:

- Transaction state.
- Session configuration.
- Outstanding statements.
- Request-specific credentials.
- Pending cancellation.
- Connection health.

### 5.4 A2: Initialized-state snapshots

Introduce an optional initialized-state snapshot mechanism to reduce repeated application initialization.

Snapshots shall not be implemented as unrestricted copies of arbitrary process memory.

A snapshot shall contain only state that has been verified as eligible for cloning.

Snapshot eligibility requires:

- No active application tasks.
- No suspended application continuations.
- No outstanding host requests.
- No held guards or monitors.
- No unresolved initialization state.
- No request-specific data.
- No unsafe references to external process resources.

The snapshot shall distinguish immutable shareable state from mutable state requiring independent cloning.

Copy-on-write storage may be used where aliasing, mutation, and lifetime semantics remain correct.

### 5.5 Initialization side effects

Moving initialization from once per request to once per worker changes observable application behavior.

Consequently, snapshot initialization shall initially be opt-in.

The runtime shall not silently change the frequency of:

- File creation.
- Database writes.
- Network requests.
- Random number generation.
- Time-dependent initialization.
- Credential acquisition.
- External registration.
- Resource allocation with externally visible identity.

Snapshot-ineligible initialization shall fall back to ordinary execution initialization.

Resources such as sockets, database connections, OS handles, mutexes, foreign pointers, and cryptographic random state must not be blindly duplicated.

Each cloned execution shall receive independent security-sensitive entropy.

Snapshots shall be invalidated when relevant program images, runtime versions, configuration, or dependencies change.

### 5.6 A3: Process isolation

Retain process-isolated execution as a first-class supported architecture.

A process boundary alone does not constitute a complete security sandbox.

Process isolation shall be combined with appropriate:

- OS identities.
- Filesystem permissions.
- Resource controls.
- Network access policies.
- Capability restrictions.
- System-call restrictions where applicable.
- Parent-process supervision.

The implementation shall audit the existing zygote architecture before combining it with multithreaded workers.

Forking a multithreaded process and continuing arbitrary runtime execution in the child is prohibited unless the implementation establishes a safe and supported process-creation protocol.

Existing zygote functionality may be retained through a dedicated, appropriately controlled process architecture.

### 5.7 A4: Long-lived service execution

Introduce a persistent service execution capable of hosting many concurrently active request scopes.

The service shall own:

- A root application scope.
- Persistent application globals.
- Listener registrations.
- Connection pools.
- Shared service state.
- Background work governed by structured scopes.
- Service-wide resource budgets.
- Lifecycle and shutdown state.

Every request shall execute within a bounded child scope or an equivalent explicitly defined structured lifetime.

A transport connection and an application request are distinct lifecycle objects.

HTTP keep-alive connections may contain multiple sequential requests. Multiplexed protocols may contain multiple simultaneously active streams.

The runtime shall not equate one connection with one request.

The implementation shall support:

- Request deadlines.
- Client-disconnect cancellation.
- Streaming responses.
- Backpressure.
- Bounded request bodies.
- Connection reuse.
- Per-request resource accounting.
- Scope-local failure propagation.
- Graceful shutdown.

Existing `GrpcServer.serve_on` behavior shall be assessed and reused where appropriate.

### 5.8 A5: Failure containment

Recoverable application failures shall be contained within their request or designated service scope.

The runtime shall distinguish:

- Application exceptions and traps.
- Resource-limit exhaustion.
- Request cancellation.
- Provider failures.
- Internal runtime invariant violations.
- Process-level corruption.

An internal memory-safety violation or runtime corruption must not be treated as an ordinary recoverable request error.

A corrupted worker process shall terminate and be replaced by its supervisor.

---

## 6. Track B — Scheduler and runtime efficiency

### 6.1 Measurement-first optimization

Profile the existing runtime before replacing major data structures.

Required profiling areas include:

- Task creation and destruction.
- Runnable-queue operations.
- Channel operations.
- Transferability checks.
- Frame management.
- Polling.
- Driver iteration.
- Allocation.
- Garbage collection.
- Serialization.
- Host-request dispatch.
- Tier-cache synchronization.
- Request initialization.

Every substantial optimization shall identify the measured bottleneck it addresses.

### 6.2 Persistent I/O registration

Replace repeated reconstruction of the entire pending-request wait set with persistent event registration.

Initial Linux implementation:

- `epoll` as the primary readiness backend.
- `eventfd` or an equivalent mechanism for reactor wake-ups.
- Explicit timer management.
- Nonblocking descriptors.
- Generation-tagged operation registrations.

`io_uring` may be investigated as an additional backend after the primary implementation is correct and measured.

It shall not be a mandatory dependency for Linux execution.

The reactor shall perform work primarily in proportion to ready events, registration changes, and expired timers rather than scanning every pending operation.

Correctness requirements include:

- Descriptor reuse protection.
- Duplicate notification handling.
- Partial reads and writes.
- Correct rearming of one-shot registrations.
- Proper draining of edge-triggered descriptors if used.
- Cancellation and close races.
- Stale completion rejection.
- Bounded per-iteration processing.
- Fairness between continuously ready connections.

Pending-request limits shall become configurable.

Defaults shall be increased only after resource consumption and overload behavior have been measured.

### 6.3 Blocking service pool

Potentially blocking operations unsuitable for the reactor shall execute through bounded blocking-service pools.

Candidate operations include:

- DNS resolution.
- Regular file operations.
- Selected system services.
- Approved foreign calls.

Blocking-service pools shall have:

- Configurable concurrency limits.
- Bounded submission queues.
- Explicit admission failure.
- Per-operation deadlines.
- Completion routing.
- Resource accounting.
- Safe cancellation semantics.

Cancellation of an application task does not imply that an underlying OS operation has stopped.

The implementation shall distinguish logical cancellation from physical operation completion.

Late completions must be discarded or safely finalized without accessing destroyed execution state.

Separate capacity controls shall prevent slow file or DNS operations from exhausting all unrelated blocking-service capacity.

### 6.4 Task storage

Evaluate replacing the existing ordered task map with generation-tagged slab storage.

Requirements:

- Stable logical task identities.
- Constant-time or amortized constant-time lookup.
- Explicit lifetime management.
- Safe slot reuse.
- No stale-handle aliasing.
- No generation-counter wraparound that permits unsafe reuse.
- Predictable memory accounting.

Runnable queues may use intrusive structures or appropriately validated deque implementations.

The selected representation shall preserve scheduler invariants rather than merely optimize queue throughput.

### 6.5 Channel fast paths

Optimize:

- Uncontended buffered send and receive.
- Direct sender-to-receiver handoff.
- Transferability metadata lookup.
- Waiter registration.
- Waiter removal.
- Queue allocation.
- Cancellation cleanup.
- Scheduler notification.

Direct handoff shall preserve the documented ordering guarantees.

No optimization may permit a newly arriving operation to bypass an eligible FIFO waiter where the language requires fairness.

Transferability checks may be specialized or partially eliminated only when the compiler and verifier establish equivalent safety.

### 6.6 Inlining in task-enabled images

Remove unnecessary restrictions on inlining when concurrency semantics remain preserved.

The optimizer shall maintain:

- Required scheduling polls.
- Safepoint metadata.
- Logical operation identities.
- Cancellation visibility.
- Resource accounting.
- Exception behavior.
- Root visibility.
- Replay compatibility.

Physical machine instructions shall not define logical scheduling or resource-accounting semantics.

If optimized code merges or reorganizes instructions, equivalent logical event boundaries must remain representable.

Cross-tier replay guarantees shall be explicitly defined and tested.

### 6.7 Poll optimization

Optimize the ordinary execution poll into a predictable, low-cost fast path.

The slow path shall handle:

- Quantum exhaustion.
- Cancellation.
- Collection requests.
- Diagnostic requests.
- Resource-budget exhaustion.
- Shutdown coordination.
- Replay-required scheduling events.

Compiler optimizations must not remove necessary polls from long-running loops.

Runtime helpers, large serialization operations, bulk copies, and other potentially lengthy operations must either provide bounded interruption points or execute through an appropriate managed service.

Poll-count bounds shall not be advertised as hard real-time latency guarantees.

### 6.8 Allocation optimization

Investigate:

- Per-worker allocation buffers.
- Size-class allocation.
- Bump allocation within eligible regions.
- Allocation metadata compaction.
- Reduced handle-table contention.
- Object-layout improvements.
- Escape analysis.
- Scalar replacement.
- Allocation elimination.
- Reusable scheduler object pools.

A non-moving heap cannot obtain unrestricted bump-allocation benefits without an appropriate region, reclamation, or free-space management strategy.

The allocation design must account for fragmentation, object lifetime, retained capacity, and physical memory consumption.

---

## 7. Track C — Multicore scheduler

### 7.1 Worker architecture

The parallel scheduler shall use a bounded set of operating-system worker threads to execute application tasks.

The architecture shall include:

- Per-worker runnable queues.
- A bounded or resource-accounted external injection queue.
- Work stealing.
- Worker parking and wake-up mechanisms.
- Explicit task ownership transitions.
- Local allocation infrastructure.
- Shared scheduler coordination.
- Reactor completion injection.
- Collection coordination.

The worker count shall be configurable and aware of available CPU affinity and container resource limits.

Runtime helper threads, reactors, compilation workers, and blocking-service pools must be included in total resource accounting.

Avoid uncontrolled oversubscription.

### 7.2 Runtime state separation

Separate execution state into shared run state, worker-local state, and task-local state.

#### Shared run state

The shared run shall own:

- Program image.
- Verified metadata.
- Shared scheduler objects.
- Task registry.
- Service and execution resource limits.
- Collection coordination.
- Run lifecycle state.
- Recording coordination.
- Eligible shared runtime infrastructure.

#### Worker-local state

Each worker shall own:

- Scheduler-local queues.
- Temporary execution scratch storage.
- Allocation buffers.
- Worker metrics.
- Reserved resource credits.
- Worker-local caches.
- Current execution association.

#### Task-local state

Each task shall own:

- Suspended or executing frames.
- Continuation state.
- Logical operation counters.
- Cancellation state.
- Scope association.
- Task-specific execution metadata.
- Task-local resource accounting.

State belonging to a task must follow the task during migration.

Worker-local storage shall not contain untracked references whose lifetime depends on the continued presence of a particular task.

### 7.3 Task lifecycle state machine

Define an explicit task lifecycle with states equivalent to:

- Created.
- Runnable.
- Running.
- Parking.
- Parked.
- Completed.

Cancellation shall be represented through a coordinated lifecycle protocol rather than an independent mechanism that can bypass task state transitions.

Every transition shall define:

- The initiating component.
- Ownership of the task.
- Required synchronization.
- Memory ordering.
- Associated queue membership.
- Cancellation behavior.
- Permitted wake-up behavior.

A task shall never:

- Appear in multiple runnable queues simultaneously.
- Execute on two workers simultaneously.
- Resume after completion.
- Be destroyed while a worker still owns its execution state.
- Be resumed through a stale task or wait-registration handle.

Task destruction shall occur only after all execution, scheduler, provider, and diagnostic references have been released.

### 7.4 Scheduling policy

Use locality-aware scheduling combined with work stealing.

A newly awakened task may preferentially enter a local queue to preserve cache locality and reduce unnecessary cross-core communication.

Locality is an optimization, not a correctness requirement.

The scheduler shall prevent:

- Starvation of globally injected work.
- Starvation of older local work.
- Excessively aggressive stealing.
- Busy-spinning by idle workers.
- Unbounded worker wake-up storms.
- Repeated unnecessary task migration.
- Persistent imbalance between workers.

The design shall include periodic global-queue servicing and bounded local scheduling preference.

NUMA-aware scheduling may be introduced after the initial scheduler is validated.

### 7.5 Worker parking

Idle workers shall park through a race-safe notification protocol.

The scheduler shall recheck available work before completing an idle transition.

A notification arriving between the final work check and worker suspension must not be lost.

Worker wake-up policy shall avoid awakening every idle worker for a single runnable task.

### 7.6 Task parking and wake-up

Implement a formally specified two-phase parking protocol.

A task may register a wait while it is still owned by a worker. If an operation becomes ready during that transition, the notification must be retained without allowing a second worker to execute the task prematurely.

The protocol shall guarantee:

1. The wait condition is checked.
2. The waiter is registered consistently with that condition.
3. The running worker either retains the task or relinquishes ownership.
4. A concurrent notification is retained or safely converted into a runnable transition.
5. Exactly one eligible resumption occurs.

Wait registrations shall carry generation or operation identifiers.

Timeout, cancellation, channel activity, and host completion races must resolve through a single authoritative transition.

### 7.7 Scheduler-object synchronization

Each shared scheduler object shall have an explicit synchronization strategy.

Objects include:

- Channels.
- Guards.
- Monitors.
- Timers.
- Scope signals.
- Task handles.
- Join state.
- Shared runtime primitives.

The initial implementation shall prefer straightforward, auditable synchronization over speculative lock-free complexity.

Lock-free algorithms may be introduced after correctness and performance are established.

Atomic operations are not assumed to be lock-free on every supported platform or representation.

All synchronization shall conform to both Neura's memory model and the host implementation's memory model.

Runtime locks shall not remain held while:

- Executing arbitrary application code.
- Waiting for external I/O.
- Performing potentially unbounded allocation.
- Invoking foreign callbacks.
- Suspending a worker.
- Waiting for garbage collection in an incompatible lock state.

A global lock-ordering policy shall cover operations involving multiple scheduler objects.

### 7.8 Channel ordering

Channel operations shall define explicit linearization points for:

- Send.
- Receive.
- Buffered insertion.
- Buffered removal.
- Direct handoff.
- Close.
- Wait registration.
- Wait cancellation.

FIFO guarantees shall be based on the specified registration and operation order, not unspecified physical arrival timing.

Cancellation may remove an ineligible waiter but must not reorder remaining eligible waiters contrary to the language contract.

### 7.9 Select operations

A `select` operation must commit at most one eligible arm.

The implementation shall explicitly handle:

- Multiple simultaneously ready arms.
- Duplicate references to the same scheduler object.
- Cancellation racing with selection.
- Timeout racing with selection.
- Channel closure.
- Removal of losing registrations.
- Concurrent completion notifications.
- Deterministic replay of the selected arm.

Where multiple object locks are required, deduplicate the lock set and acquire locks in a stable global order.

A successful arm shall atomically establish the selection outcome.

Losing arms must not produce observable side effects.

### 7.10 Structured cancellation

Preserve structured cancellation and the existing scope semantics.

Define cancellation behavior for:

- Runnable tasks.
- Currently executing tasks.
- Parked tasks.
- Tasks blocked on host requests.
- Tasks holding guards.
- Child scopes.
- Completed but unjoined tasks.
- Pending foreign operations.

Cancellation shall become visible at documented safe boundaries.

The scheduler must not attempt arbitrary asynchronous destruction of executing task frames.

A cancellation request does not guarantee immediate termination of non-cooperative code or an externally executing native operation.

### 7.11 Guard and monitor behavior

Audit every operation involving application-held synchronization.

The implementation shall distinguish application-level guards from internal runtime locks.

Where guards may remain held across suspension, the runtime shall account for:

- Priority inversion.
- Deadlock.
- Cancellation.
- Scope shutdown.
- Ownership transfer.
- Worker migration.
- Garbage collection.

Long-held guards shall be observable through runtime diagnostics.

No internal scheduler lock may remain held merely because an application task is parked.

Priority inheritance or scheduling assistance may be introduced only where justified by measured behavior and compatible with documented semantics.

### 7.12 Nested parallelism

Integrate ordinary tasks and `Parallel.map` into a coordinated process-wide concurrency budget.

Nested parallel operations must not create an independent full-size worker pool for every caller.

A worker waiting for nested parallel work must not prevent the child work from obtaining execution capacity.

The design shall prevent pool starvation and uncontrolled thread multiplication.

### 7.13 Deadlock and liveness diagnostics

Provide diagnostic detection for supported internal wait relationships.

The runtime shall distinguish:

- Temporarily blocked execution.
- Resource starvation.
- Internal task dependency cycles.
- Waiting for timers.
- Waiting for external I/O.
- Replay dependency stalls.

A runtime cannot generally determine whether every external dependency will eventually complete.

Diagnostics shall not incorrectly report all-idle workers as proof of application deadlock when valid external completions remain pending.

### 7.14 Stable identities

Use stable logical identities for recording and diagnostics.

Task identities may be derived from hierarchical parent identities and child creation indices.

Logical object identities may be derived from deterministic creation events.

Logical identities shall be distinct from internal pointers, slab indices, and physical allocation order.

If existing object identity numbers are observable through language APIs, their semantics must be preserved or explicitly versioned.

Identity allocation must not silently change equality, hashing, serialization, or legacy replay behavior.

---

## 8. Compiler and memory-model integration

### 8.1 Isolation audit

Existing isolation rules shall be revalidated under simultaneous task execution.

The audit shall cover:

- Captured variables.
- Closure environments.
- Mutable globals.
- Static storage.
- Class initialization.
- Borrowed references.
- Generic containers.
- Dynamic dispatch.
- Reflection.
- Pointer abstractions.
- Shared immutable values.
- Monitor-protected values.
- Guarded state.
- Atomic operations.
- Native interoperability.
- Compiler-generated temporary references.

The five existing permitted shared-state cases shall be individually specified and tested under true parallel execution.

No assumption derived exclusively from cooperative single-threaded scheduling may be treated as sufficient evidence of thread safety.

### 8.2 Memory ordering

The language memory model shall explicitly define ordering guarantees for concurrent operations.

At minimum, establish:

- Publication of transferred values.
- Visibility of completed task results.
- Channel send-to-receive synchronization.
- Guard acquisition and release.
- Monitor synchronization.
- Atomic operation semantics.
- Scope completion.
- Cancellation notification visibility.
- Static initialization publication.

Where Neura's contract does not already establish weaker atomic semantics, sequential consistency should be the initial default for public atomic primitives.

Internal runtime synchronization may use weaker memory ordering only when its correctness is demonstrated.

Relaxed, acquire-release, or other weaker public atomic modes must have separately specified behavior and replay requirements before being supported.

### 8.3 Compiler verification

Update the compiler, IR verifier, and runtime verifier as necessary to ensure that parallel execution cannot bypass isolation requirements.

Verification must apply to:

- Interpreted execution.
- All supported compilation tiers.
- Ahead-of-time compilation.
- Optimized IR.
- Generic specialization.
- Inlined code.
- Runtime-generated metadata.

Malformed or incompatible images must fail verification before execution.

### 8.4 Safepoint contract

Every compilation tier shall provide sufficient metadata to identify live managed references at required safepoints.

The contract shall cover:

- Registers.
- Native stack locations.
- Task frames.
- Inlined frames.
- Temporary references.
- Pending return values.
- Host-call arguments.
- Exception state.

Compiler-generated code shall not retain untracked managed references across collection safepoints.

---

## 9. Memory-management architecture

### 9.1 General strategy

The scheduler shall not depend on completing an experimental garbage collector.

Deliver a correct shared-heap parallel runtime first.

Subsequent memory-management improvements shall be introduced through independently validated stages.

The long-term objective is to minimize global collection interference by exploiting Neura's ownership and isolation guarantees.

### 9.2 Stage H1: Shared non-moving heap

Retain a shared heap while making concurrent allocation and access safe.

Required changes include:

- Thread-safe allocation metadata.
- Per-worker allocation buffers where beneficial.
- Safe handle allocation and publication.
- Explicit object-lifetime coordination.
- Collection synchronization.
- Thread-safe root registration.
- Correct interaction with pending operations.

The initial collector may remain stop-the-world.

Every mutator must acknowledge the collection request at an eligible safepoint before collection begins.

Parked tasks must expose their roots without requiring unnecessary resumption.

Workers blocked in approved external operations must either be safely excluded from managed mutation or participate through a defined safepoint protocol.

### 9.3 Complete root enumeration

Collection roots shall include all applicable:

- Running task frames.
- Parked task frames.
- Runnable task frames.
- Worker scratch references.
- Execution globals.
- Static storage.
- Channel buffers.
- Pending channel transfers.
- Task results.
- Join handles.
- Guarded state.
- Monitor-protected state.
- Host requests.
- Pending completions.
- Foreign handles.
- Compiler-generated roots.
- Runtime-owned references.

Roots must remain valid throughout collection.

Reactor threads and blocking-service threads must not access managed objects through untracked references.

### 9.4 Stage H2: Task-local allocation regions

Introduce task-affine allocation regions as an optimization over the validated shared-heap architecture.

A region is an ownership and reclamation unit.

Region ownership shall follow the task rather than the physical worker when tasks migrate.

The initial region model shall distinguish:

- Task-private regions.
- Immutable shared regions.
- Shared mutable regions protected by approved synchronization.
- Runtime-owned regions.
- Explicitly transferred regions.

The implementation must not infer that task completion automatically makes every object allocated by that task unreachable.

### 9.5 Cross-region reference invariants

The region architecture shall establish explicit rules governing references between memory regions.

In particular:

- A shared object must not contain an untracked reference to reclaimable task-private memory.
- Publication must preserve object lifetime.
- References from private regions into shared regions must remain visible to shared collection.
- Region-local collection must account for all external roots permitted by the ownership model.
- Cross-region cycles must remain reclaimable.
- Weak and soft references must respect region and collection semantics.

Prefer a design in which shared-to-private references are prohibited unless represented by an explicitly supported lifetime mechanism.

### 9.6 Publication

When a value becomes accessible across task boundaries, the runtime must establish a valid ownership and publication transition.

Depending on value semantics, the transition may involve:

- Copying an isolated value graph.
- Moving an exclusively owned region.
- Publishing eligible deeply immutable values.
- Promoting objects into a shared region.
- Registering an explicitly managed shared lifetime.

Publication must account for the entire relevant object graph.

The existing transfer walk may provide the basis for publication validation, but shall not be assumed to perform every necessary ownership transition.

### 9.7 Write barriers

Publication barriers shall cover all relevant stores capable of creating cross-region references.

This includes, where applicable:

- Monitor fields.
- Guarded values.
- Static storage.
- Arrays.
- Collections.
- Pointer kernels.
- Channel buffers.
- Compiler-generated assignments.
- Runtime metadata.
- Foreign interoperability boundaries.

A monitor-field barrier alone is insufficient.

### 9.8 Bulk reclamation

An eligible region may be reclaimed without tracing when the runtime proves that:

- No live external references exist.
- No pending host operations retain its objects.
- No transferred values depend on the region.
- No surviving task handle requires its contents.
- No required finalization or resource cleanup remains.
- No diagnostic or recording component retains live managed references.

Task completion may provide an opportunity for bulk reclamation, but is not itself sufficient proof.

The runtime shall release or reuse reclaimed region capacity without unbounded retention.

### 9.9 Join and result transfer

A completed child task may transfer its result through the established ownership rules.

The runtime shall prefer transferring the required result graph or eligible exclusively owned regions.

It must not automatically attach every region allocated by a child task to its parent.

Such behavior risks excessive memory retention in long-lived service roots.

Region transfer must preserve:

- Alias semantics.
- Object identity where required.
- Resource accounting.
- Ownership exclusivity.
- Lifetime restrictions.
- Reference validity.

### 9.10 Guarded state

`Guarded<T>` and monitor-protected state shall use a memory ownership model compatible with their independent lifetimes.

Acquiring a guard does not automatically transfer permanent ownership of its objects to the acquiring task.

References into guarded state must obey the language's applicable borrowing and escape restrictions.

A dedicated guarded region may be introduced only if its ownership, tracing, and publication semantics are explicitly established.

Avoid requiring a separate collector or independently provisioned heap for every guard.

### 9.11 Stage H3: Concurrent shared collection

Investigate concurrent or incremental collection of shared regions after the region architecture has been validated.

Candidate techniques include:

- Concurrent marking.
- Incremental sweeping.
- Generational collection.
- Region-based reclamation.
- Remembered sets.
- Snapshot-at-the-beginning barriers.
- Incremental-update barriers.
- Concurrent reclamation coordination.

The collector design shall be chosen according to measured workload behavior.

Do not introduce incompatible combinations of collection algorithms and barriers without a formal correctness argument.

### 9.12 Memory-pressure behavior

The runtime shall respond predictably to:

- Allocation bursts.
- Fragmentation.
- Large objects.
- Long-lived object graphs.
- Sustained high allocation rates.
- Container memory pressure.
- Scope-budget exhaustion.
- Failed native allocations.

Logical heap-cell limits shall not be represented as complete physical memory limits.

Track committed memory, reserved memory, allocator retention, native memory, and relevant OS resource usage separately.

### 9.13 Collection performance objectives

Measure:

- Collection pause p50, p95, p99, and p99.9.
- Maximum observed pause.
- Time to reach safepoints.
- Allocation throughput.
- Collection CPU consumption.
- Mutator throughput loss.
- Fragmentation.
- Peak memory consumption.
- Retained memory after workload completion.
- Application-visible request latency.

Task-local reclamation shall be considered successful only when it improves representative application performance without introducing excessive memory retention or synchronization costs.

---

## 10. Deterministic parallel replay

### 10.1 Replay contract

A supported recorded execution shall be reproducible with respect to its defined observable behavior.

Replay shall reproduce:

- Per-task results.
- Shared-operation outcomes.
- Task and scope completion outcomes.
- Selected nondeterministic values.
- Cancellation outcomes.
- Resource-limit traps.
- Observable effect ordering.
- Recorded external inputs and provider responses.

Replay is not required to reproduce:

- Physical CPU scheduling.
- Cache state.
- Actual execution timing.
- Physical memory addresses.
- OS thread identities.
- Internal optimization decisions that are not observable.

The runtime shall distinguish behavioral determinism from physical execution determinism.

### 10.2 Supported execution boundary

Deterministic replay applies only to execution configurations whose nondeterministic interactions are represented by the replay protocol.

Applications performing unsupported foreign operations or bypassing recorded host-provider boundaries shall be rejected in strict recording mode.

No unrestricted claim of deterministic replay shall be made for unsupported configurations.

### 10.3 Observable event model

Define a versioned observable event model before implementing parallel scheduler synchronization primitives.

Events shall include, where applicable:

- Task creation.
- Scope creation and completion.
- Wait registration.
- Channel operations.
- Monitor and guard operations.
- Atomic operations.
- Selection outcomes.
- Cancellation requests and delivery.
- Join completion.
- Timer expiration.
- Clock observations.
- Random input.
- Host-request submission.
- Host-request completion.
- Console output.
- External effect intents and outcomes.
- Identity observations.
- Observable weak or soft reference behavior.
- Resource-limit traps.

Each event shall contain sufficient identity and ordering information to reproduce its semantics.

### 10.4 Trace version 5

Introduce a versioned trace format for parallel executions.

The trace header shall identify:

- Trace format version.
- Program image identity.
- Runtime compatibility version.
- Relevant standard-library identity.
- Scheduler configuration.
- Recording policy.
- Resource configuration.
- Initial state or supported snapshot identity.
- Applicable platform requirements.

Event records shall identify:

- Logical task.
- Logical operation.
- Event kind.
- Relevant logical object identities.
- Required ordering dependencies.
- Observable result.
- Error or cancellation outcome where applicable.

Operation identities shall remain stable across supported optimization configurations.

### 10.5 Initial ordering protocol

The initial implementation shall use a conservative correctness-first ordering mechanism for observable shared operations.

A global observable-event commit sequence may be used during recording to establish an unambiguous order across:

- Multi-object operations.
- Atomic read-modify-write operations.
- Shared-object transitions.
- Cancellation races.
- Host completions.
- Resource-limit outcomes.

This sequencing mechanism shall apply to observable event commitments, not ordinary isolated task computation.

The record sequencing protocol must be integrated into operation linearization.

Assigning event numbers independently of actual operation commitment is insufficient.

The ordering implementation shall define lock acquisition order and ensure that recording cannot introduce lock inversion.

Trace-buffer capacity must be reserved or otherwise guaranteed before an operation commits when lossless recording requires that event.

No blocking trace flush may occur while holding scheduler-object locks.

### 10.6 Per-object ordering optimization

After the initial replay implementation is correct, investigate reducing recording contention using:

- Per-object operation sequences.
- Per-task event streams.
- Causal dependency tracking.
- Batched event allocation.
- Thread-local recording buffers.
- Partial-order replay.

A per-object log alone shall not be assumed sufficient merely because application code is data-race-free.

The optimized protocol must account for:

- Operations affecting multiple objects.
- Atomic read-from and modification-order requirements.
- Cross-object memory ordering.
- Selection races.
- Cancellation ordering.
- Global resource constraints.
- External effects.
- Hidden runtime state.

Any partial-order protocol must establish that it reproduces all required observable behavior.

The conservative replay implementation shall remain available as a correctness oracle.

### 10.7 Replay execution

During replay, an operation shall become eligible only when its recorded dependencies are satisfied.

Replay gating must occur without holding incompatible scheduler locks.

A task waiting for replay eligibility must suspend logically rather than block an entire worker indefinitely.

This is mandatory for replaying a multicore execution using one worker.

Replay shall validate that the operation:

- Matches the expected task and event identity.
- Is semantically legal in the reconstructed state.
- Produces the recorded result.
- Preserves documented memory-model guarantees.

The runtime must not manufacture illegal application outcomes merely to match a trace.

### 10.8 External effects

Replay shall not repeat real external side effects by default.

Recorded host operations shall be replayed through virtualized providers returning recorded outcomes.

Examples include:

- HTTP requests.
- Database operations.
- Filesystem writes.
- Message publication.
- Console output.
- External service calls.

Replay may expose recorded effect intents and results through an isolated diagnostic output.

Live re-execution of external effects shall require a separate explicit policy and shall not be part of the deterministic replay guarantee.

If an operation was interrupted after submission but before its external outcome became known, the trace shall represent that outcome as uncertain.

Replay is not a distributed exactly-once execution mechanism.

### 10.9 Atomic and pointer operations

Audit every shared runtime operation, including:

- `SharedPointer`.
- `AtomicPointer`.
- `LockedPointer`.
- Static storage.
- Identity allocation.
- Soft-reference eviction.
- Runtime-managed synchronization kernels.

Operations affecting observable results shall participate in the replay protocol.

Where weaker atomic memory ordering is supported, replay must preserve the relevant read-from relationships and modification ordering rather than recording only an assumed sequentially consistent order.

Unsupported atomic configurations shall fail strict recording validation.

### 10.10 Garbage collection and replay

Ordinary collection scheduling may remain nondeterministic when it has no observable language effect.

Observable effects of collection must be recorded or made deterministic.

These may include:

- Weak-reference clearing.
- Soft-reference eviction.
- Finalization behavior where supported.
- Identity-related behavior.
- Allocation-limit outcomes.

Replay must not depend on the original execution's physical allocation layout.

### 10.11 Divergence diagnostics

Replay divergence shall produce actionable diagnostics containing:

- Logical task identity.
- Logical operation identity.
- Expected event.
- Observed event.
- Relevant shared-object identity.
- Source location where available.
- Outstanding replay dependencies.
- Task and scope state.

The runtime shall distinguish invalid traces, unsupported configurations, program divergence, and replay implementation failures.

A dependency stall must produce diagnostics rather than indefinite silent waiting.

### 10.12 Legacy compatibility

Trace versions 1 through 4 shall retain their documented compatibility behavior.

Legacy traces shall execute through a compatible reference execution path.

Compatibility shall be validated using archived fixtures.

The new runtime must not silently reinterpret historical scheduling or host-event semantics.

### 10.13 Trace durability and integrity

The recording system shall provide:

- Versioned encoding.
- Bounded buffering.
- Chunk integrity validation.
- Explicit trace completion markers.
- Corruption detection.
- Truncation detection.
- Compatibility validation.

An incomplete or corrupted trace shall not be represented as a complete replayable execution.

If recording capacity is exhausted, the runtime shall apply the configured policy: controlled backpressure, termination of strict recorded execution, or an explicitly marked incomplete capture.

Silent loss of required events is prohibited.

Crash recovery of partial traces may support diagnostic analysis, but shall not guarantee complete deterministic replay.

### 10.14 Long-lived service recording

Continuous lossless recording of an indefinitely running service is not a default production requirement.

Initially support:

- Complete request-isolate recording.
- Bounded whole-service recording sessions.
- Recorded canary instances.
- Explicitly controlled diagnostic deployments.
- Captures beginning at supported initialization boundaries.

Arbitrary scope-level replay in a persistent service requires additional state-boundary semantics.

A scope may observe existing service state and effects originating from unrelated scopes.

Recording only that scope's internal events is therefore insufficient.

Scope-level capture shall be a separate research milestone requiring:

- Defined initial-state capture.
- Shared-state dependency capture.
- External effect virtualization.
- Boundary consistency verification.

Trace rotation alone does not make independently rotated segments replayable.

Independent segments require a supported initial-state checkpoint or equivalent reconstruction mechanism.

### 10.15 Deterministic parallel scheduling without recording

A run-to-run deterministic parallel scheduling mode is deferred.

Such a mode must not be approximated by ordering operations solely according to per-task poll counts.

Future investigation may evaluate deterministic scheduling, deterministic commit protocols, and restricted deterministic execution models after record-and-replay costs are established.

---

## 11. Resource governance

### 11.1 Hierarchical budgets

Introduce hierarchical resource accounting before enabling production long-lived service execution.

Budget hierarchy shall support:

- Process.
- Execution.
- Service.
- Scope.
- Request.
- Task, where applicable.

Resource categories shall include:

- Logical execution steps.
- Heap cells.
- Managed memory.
- Task count.
- Pending host operations.
- Channel capacity.
- Queued work.
- Open connections.
- Provider resources.
- Blocking-service capacity.
- Recording capacity.

Resource ownership and accounting semantics must be explicitly documented.

### 11.2 Strict limit enforcement

Resource-consuming operations shall reserve required capacity before committing.

A failed reservation must not leave partially committed application state.

Multi-resource reservations shall have a defined acquisition and rollback protocol.

Internal runtime operations must retain sufficient reserved capacity to report failures, release resources, and perform required cleanup.

### 11.3 Batched credits

Workers may reserve resource credits in batches to reduce global contention.

The implementation must maintain an accounting invariant equivalent to:

Consumed resources plus outstanding reservations must not exceed the applicable hard budget.

Unused credits shall be returned when:

- Workers park for extended periods.
- Tasks complete.
- Scopes terminate.
- Reservations expire or are revoked according to policy.
- The run shuts down.

Temporary concentration of unused credits on one worker must not cause avoidable permanent budget exhaustion.

Before reporting exhaustion, the runtime shall reconcile reclaimable reservations where required.

Credit batching must not permit a hard-budget overshoot.

### 11.4 Resource semantics and replay

Existing step and heap-cell limits shall be audited to determine whether they represent cumulative consumption, live allocation, or another accounting model.

Preserve the established semantics unless an explicitly versioned change is necessary.

Parallel execution may consume a shared budget in nondeterministic task order.

The resulting limit trap and associated ordering shall be recorded.

Replay shall reproduce the recorded legal budget outcome, independent of physical worker credit distribution.

### 11.5 Long-lived service budgets

A cumulative run-wide step limit is not an appropriate default lifetime budget for an indefinitely running service.

Long-lived services shall support renewable operational limits and independently bounded request scopes.

Service-wide limits shall primarily govern concurrently retained or consumed resources according to their documented accounting semantics.

A request cannot exhaust the entire service's capacity merely by creating an arbitrarily large child-task graph.

### 11.6 External resource enforcement

Application-level accounting shall complement rather than replace operating-system enforcement.

Production deployments should support appropriate:

- CPU quotas and affinity.
- Physical memory limits.
- Process and thread limits.
- File descriptor limits.
- Filesystem quotas where applicable.
- Network connection limits.

Runtime memory limits do not guarantee containment of arbitrary foreign allocations or operating-system resource consumption.

---

## 12. Track D — Enterprise operations

### 12.1 Admission control

Implement bounded admission at:

- Listener acceptance.
- Request dispatch.
- Per-service execution.
- Per-client or tenant capacity.
- Blocking-service submission.
- Database connection acquisition.
- Downstream request dispatch.

Per-client policies shall use trustworthy identity information where available.

Client-controlled headers must not be accepted as authoritative identity without an appropriate trust boundary.

Every queue must have an explicit bound, resource budget, or documented bounded ownership relationship.

### 12.2 Backpressure and overload

Under overload, the runtime shall preserve stability rather than indefinitely queue work.

Support:

- Early rejection.
- Bounded queueing.
- Deadline-aware admission.
- Configurable concurrency limits.
- Fair resource allocation.
- Protocol-appropriate overload responses.
- Cancellation of obsolete work.

Where appropriate, HTTP services shall return explicit overload responses such as `429` or `503`.

The runtime shall measure rejected, cancelled, timed-out, failed, and successfully completed requests independently.

Rejected work must not be hidden from performance or reliability reports.

### 12.3 HTTP resource protection

The HTTP service architecture shall provide enforceable limits for:

- Header size and count.
- Request-body size.
- Header read duration.
- Body read duration.
- Idle connections.
- Concurrent streams.
- Response buffering.
- Streaming backpressure.
- Connection lifetime.
- Request lifetime.

Slow clients must not monopolize application workers.

Protocol parsing and connection lifecycle handling shall receive dedicated security and resource-exhaustion testing.

### 12.4 Service shutdown

Implement an explicit shutdown lifecycle.

1. Mark the service as draining.
2. Fail readiness checks where applicable.
3. Stop admitting new requests.
4. Initiate protocol-appropriate connection draining.
5. Allow eligible in-flight work to complete within a configured grace period.
6. Cancel remaining application scopes.
7. Finalize or detach pending host-operation resources according to their defined ownership rules.
8. Flush bounded diagnostic and recording infrastructure.
9. Release service-owned resources.
10. Terminate the process if cooperative shutdown cannot complete within its hard deadline.

Graceful shutdown shall not require cancelling the root scope immediately upon receiving a shutdown request.

Uncancellable joins and non-cooperative operations must not create an indefinite process shutdown.

### 12.5 Supervision and failure recovery

The service runtime shall expose sufficient lifecycle information for process supervisors and container orchestrators.

Support:

- Startup validation.
- Readiness.
- Liveness.
- Draining state.
- Fatal failure reporting.
- Worker restart.
- Crash diagnostics.
- Configuration validation.
- Exit status reporting.

Automatic retry shall not be applied indiscriminately to failed application requests.

Retries involving external side effects require application-level idempotency or an equivalent correctness mechanism.

### 12.6 Observability

Provide first-class runtime instrumentation.

#### Scheduler metrics

- Active workers.
- Idle workers.
- Runnable tasks.
- Parked tasks.
- Task creation and completion rates.
- Task scheduling delay.
- Local and global queue depth.
- Successful and failed steals.
- Task migrations.
- Cancellation latency.
- Guard and monitor contention.

#### Memory metrics

- Managed allocation rate.
- Live managed memory.
- Reserved and committed memory.
- Shared and private region consumption.
- Collection frequency.
- Collection pause distributions.
- Collection CPU consumption.
- Region promotion and transfer.
- Bulk reclamation.
- Native memory where measurable.

#### Service metrics

- Request throughput.
- Request duration.
- Active requests.
- Active connections.
- Request rejection.
- Request cancellation.
- Deadline exhaustion.
- Provider latency.
- Blocking-service utilization.
- Connection-pool utilization.
- Error classifications.

### 12.7 Telemetry integration

Provide OpenTelemetry-compatible service instrumentation using applicable stable semantic conventions.

Distributed application tracing and deterministic execution recording are distinct systems.

The runtime shall not export every deterministic replay event as an ordinary distributed tracing span.

Support:

- Request context propagation.
- Trace correlation.
- Structured logging.
- Metric export.
- Configurable sampling.
- Bounded telemetry queues.

Telemetry exporters must not become an unbounded source of runtime memory use or block unrelated application execution.

High-cardinality labels and sensitive request contents shall not be collected by default.

### 12.8 Task diagnostics

Provide a parallel-safe task dump mechanism.

Task dumps shall include available:

- Task identity.
- Parent scope.
- Execution state.
- Source stack.
- Park reason.
- Wait dependency.
- Cancellation state.
- Current or last worker.
- Time spent waiting.
- Relevant resource usage.

On platforms using signals, signal handlers shall request a diagnostic operation through an appropriate signal-safe mechanism.

They must not directly traverse shared runtime structures or allocate arbitrary memory from an asynchronous signal context.

### 12.9 Production trace security

Replay traces may contain sensitive application data.

Production recording shall support:

- Explicit enablement.
- Restrictive access permissions.
- Configurable retention.
- Bounded storage.
- Encryption where required.
- Auditability.
- Secure deletion through applicable storage policies.

A redacted trace may no longer be exactly replayable.

Diagnostic redaction and lossless replay shall be represented as distinct recording policies.

Recording must not silently expose credentials, authentication tokens, private database contents, or cryptographic material.

### 12.10 Native interoperability

C15 shall not be lifted merely by moving foreign calls onto a blocking thread pool.

Foreign operations require an explicit interoperability contract addressing:

- Thread affinity.
- Reentrancy.
- Global native state.
- Callback behavior.
- Pointer ownership.
- Managed object lifetimes.
- Pinning or copying.
- Foreign allocation.
- Error propagation.
- Cancellation.
- External effects.
- Replay compatibility.

Initial support shall prioritize foreign operations with bounded, verifiable behavior and well-defined input-output boundaries.

Arbitrary native code capable of accessing application memory cannot be made memory-safe solely through scheduling or thread isolation.

Untrusted native libraries shall execute behind an appropriate process boundary or remain unsupported.

Strict replay shall reject foreign operations whose behavior cannot be captured or virtualized correctly.

C15 shall remain active for configurations whose interoperability guarantees have not been established.

### 12.11 Provider concurrency

Each host provider shall declare its concurrency and affinity requirements.

A reactor may own thread-affine provider instances.

Worker threads shall communicate with such providers through bounded submission and completion mechanisms.

Provider implementations must not receive concurrent calls merely because multiple scheduler workers are available.

The initial reactor architecture may use one I/O thread per appropriate host or process domain.

Additional reactor sharding may be introduced if profiling establishes a reactor bottleneck.

### 12.12 Platform support

Initial production validation shall target Linux.

The I/O abstraction shall permit platform-specific implementations such as:

- Linux: `epoll`, with optional `io_uring`.
- macOS: `kqueue`.
- Windows: IOCP or an appropriate equivalent.

Portable scheduler semantics must not depend on Linux-specific notification ordering.

Each platform shall independently satisfy:

- Concurrency correctness.
- Cancellation.
- Resource lifetime.
- I/O handling.
- Shutdown.
- Replay compatibility where declared.
- Performance regression requirements.

Successful compilation alone does not constitute supported platform status.

### 12.13 Runtime configuration

Provide documented configuration for:

- Scheduler mode.
- Worker count.
- Service lifecycle.
- Isolation policy.
- Pending-request limits.
- Scope budgets.
- Blocking-service limits.
- Connection limits.
- Request deadlines.
- Recording policy.
- Telemetry.
- Shutdown deadlines.
- Memory-management policies where supported.

Configuration shall be validated before the service accepts traffic.

Unsupported combinations must fail explicitly.

The implementation shall follow Neura's established CLI and configuration conventions rather than inventing incompatible syntax.

---

## 13. Verification strategy

### 13.1 Reference conformance

All existing language and concurrency conformance suites must continue to pass on the reference scheduler.

Existing tests shall not be rewritten merely to accommodate a regression.

Any necessary change to language semantics must undergo separate specification review.

### 13.2 Parallel conformance

Run applicable concurrency fixtures with:

- One worker.
- Two workers.
- Four workers.
- Eight workers.
- Higher worker counts where hardware permits.

Validate outcomes against the documented memory model rather than requiring the same incidental scheduling order as the reference scheduler.

### 13.3 Differential testing

Extend the reference scheduler as a semantic oracle for parallel execution.

Differential testing shall compare:

- Task results.
- Shared-operation outcomes.
- Resource-limit behavior.
- Exceptions.
- Cancellation.
- Host effects.
- Replay outcomes.

Extend the existing shadow verification infrastructure, including `NEURA_TIER_CHECK=2`, where applicable to worker and task contexts.

### 13.4 Schedule exploration

Extend schedule exploration to include relevant shared-operation boundaries.

The exploration model shall account for:

- Wait registration.
- Notification.
- Task ownership handoff.
- Channel operation commitment.
- Select commitment.
- Cancellation.
- Timer completion.
- Resource reservation.
- Task destruction.

Introduce a versioned saved-schedule format.

Reference-scheduler exploration does not automatically cover host-level data races or weak-memory behavior.

Supplement it with concurrency stress tests, memory-model litmus tests, and appropriate state-machine verification.

### 13.5 State-machine verification

Before implementation approval, formally specify and validate the critical state machines.

Required subjects include:

- Task lifecycle.
- Park and wake-up protocol.
- Channel handoff.
- Select commitment.
- Cancellation races.
- Resource reservation.
- Collection safepoints.
- Replay ordering.

Use executable state models, systematic interleaving tests, model checking, or an equivalent rigorous verification mechanism.

Document safety and liveness properties separately.

### 13.6 Sanitizer validation

Validate applicable runtime configurations using:

- ThreadSanitizer.
- AddressSanitizer.
- UndefinedBehaviorSanitizer.
- LeakSanitizer where supported.

Test sanitizer-compatible interpreted and compiled configurations.

Generated machine code and uninstrumented native dependencies may require additional verification because sanitizer coverage is not universal.

A clean sanitizer run is necessary evidence, not proof of complete thread safety.

No known unresolved runtime data race, use-after-free, invalid memory access, or undefined behavior may remain in a supported release configuration.

### 13.7 Fault injection

Inject controlled failures involving:

- Allocation.
- Task creation.
- I/O registration.
- Connection establishment.
- DNS resolution.
- Provider completion.
- Worker initialization.
- Trace storage.
- Queue admission.
- Resource reservation.
- Shutdown.
- Database connection acquisition.

Verify that failures do not produce leaked resources, duplicate execution, invalid task state, or silent application corruption.

### 13.8 Race-condition test matrix

Dedicated tests shall cover:

- Wake-up before park completion.
- Cancellation before waiter registration.
- Cancellation after operation commitment.
- Multiple simultaneous wake-ups.
- Stale task handles.
- Descriptor reuse.
- Concurrent channel close and send.
- Concurrent channel close and receive.
- Selection with multiple ready arms.
- Selection cancellation.
- Join racing with task completion.
- Collection during task migration.
- Collection during value transfer.
- Publication during shared mutation.
- Worker shutdown with pending I/O.
- Resource exhaustion during multi-object operations.
- Nested parallelism.
- Replay on fewer workers than the original execution.

### 13.9 Replay verification

Record and replay a minimum of 1,000 varied parallel executions as an initial milestone.

Replay each supported capture using one worker and the original worker count.

Expand the corpus to include:

- Randomized schedules.
- Channel-heavy workloads.
- Shared atomic operations.
- Cancellation races.
- Timers.
- Resource exhaustion.
- Provider failures.
- Persistent service state.
- Different supported optimization tiers.

The release requirement is zero unexplained replay divergence across the supported test corpus.

The minimum run count is not a statistical guarantee of correctness.

### 13.10 Security testing

Conduct dedicated testing for:

- Cross-execution data leakage.
- Invalid transferred references.
- Malformed program images.
- Resource-exhaustion attacks.
- Request isolation.
- Snapshot isolation.
- Foreign resource misuse.
- Trace information exposure.
- Protocol parsing.
- Sandboxing policy.
- Worker process containment.

Fuzz externally accessible parsers and serialization boundaries.

Production support requires no known unresolved security defect that invalidates the declared isolation or memory-safety guarantees.

### 13.11 Sustained execution testing

Run representative service workloads for extended periods.

Include:

- Steady load.
- Bursty load.
- Sustained overload.
- Connection churn.
- Repeated cancellation.
- Large numbers of idle connections.
- Mixed short-lived and long-lived allocations.
- Downstream failures.
- Repeated worker recycling where applicable.

Perform a minimum 24-hour representative service soak test before production qualification.

Measure retained memory, resource counts, throughput degradation, tail latency, and runtime stability.

---

## 14. Performance evaluation

### 14.1 Primary metric

The primary performance metric shall be sustainable successful application throughput at equivalent:

- CPU budget.
- Physical memory budget.
- Application behavior.
- Latency objective.
- Error-rate objective.
- Protocol configuration.
- External dependency capacity.

Define the backend performance ratio for an eligible workload as:

`BackendRatio = NeuraSustainableThroughput / JavaSustainableThroughput`

Only successfully completed, semantically correct application work shall contribute to throughput.

A configuration that violates mandatory constraints does not qualify for a competitive performance claim.

### 14.2 Java reference implementation

Use a maintained Java LTS distribution with production-grade virtual-thread support.

The primary reference shall use:

- A mainstream maintained server framework supporting virtual threads.
- A production-quality HTTP implementation.
- Appropriate database drivers.
- Appropriate connection pooling.
- A production-supported collector configuration.
- Fully warmed-up JVM execution.
- Reasonably optimized application code.

Publish:

- JDK distribution and version.
- Framework version.
- Collector.
- Heap configuration.
- JVM flags.
- Worker and carrier configuration.
- Build settings.
- Database configuration.
- Warm-up policy.

Java virtual threads shall not be artificially restricted to one OS thread per request.

Do not compare Neura against intentionally outdated or poorly configured Java implementations.

A secondary optimized reactive Java implementation may be included to provide broader competitive context.

### 14.3 Resource-equivalent benchmarking

Use equivalent hardware and controlled resource budgets.

The measurement boundary shall include:

- Application execution.
- Scheduler workers.
- Reactors.
- Blocking-service pools.
- Compilation infrastructure.
- Garbage collection.
- Host processes.
- Daemons.
- Recording infrastructure when enabled.
- Auxiliary processes required by the tested configuration.

Linux CPU quotas shall be combined with appropriate CPU affinity and physical-core accounting.

A CPU quota alone does not guarantee equivalent cache, NUMA, frequency, or scheduling conditions.

Report CPU throttling and hardware topology.

Use equivalent memory limits and report total attributable physical memory consumption.

For multiprocess configurations, report memory in a manner that distinguishes shared pages from independently consumed memory where practical.

### 14.4 Load generation

Use open-loop load generation for primary latency-sensitive throughput measurements.

Measure latency from the scheduled request arrival time rather than only from the time a delayed generator manages to issue it.

Account for:

- Load-generator backlog.
- Timeouts.
- Rejected requests.
- Connection failures.
- Incomplete requests.
- Incorrect responses.

Do not discard failures or unusually slow requests from reported latency distributions.

Run the load generator outside the application's constrained CPU allocation.

Confirm that the generator and external dependencies can sustain the offered load.

### 14.5 Workload suite

| ID | Workload | Primary evaluation |
| --- | --- | --- |
| W1 | JSON endpoint without external I/O | Request overhead, serialization, routing |
| W2 | PostgreSQL-backed read endpoint | I/O concurrency, pooling, decoding |
| W3 | Fan-out to three downstream services with a shared deadline | Structured concurrency, cancellation |
| W4 | Parsing and hashing | CPU-bound execution |
| W5 | 100,000 idle transport connections | Connection and parked-task memory |
| W6 | Sustained load at twice measured capacity | Admission, shedding, recovery |
| W7 | Transactional database write | Correctness, transactions, contention |
| W8 | Authenticated and authorized API endpoint | Representative enterprise request processing |
| W9 | Streaming and slow clients | Backpressure, memory bounds |
| W10 | Mixed long-lived service workload | Sustained stability and tail latency |

Workloads must use equivalent algorithms, data, serialization requirements, protocol behavior, and external dependencies.

Database tests must not substitute weaker transaction isolation or reduced durability settings to obtain a performance advantage.

### 14.6 Workload latency profiles

Define the workload-specific service-level objectives before collecting the competitive baseline.

Initial proposed local benchmark profiles are:

| Workload | Proposed p99 target |
| --- | --- |
| W1 | 2 ms |
| W2 | 10 ms |
| W3 | 25 ms |
| W7 | 30 ms |
| W8 | 10 ms |

These values assume appropriately provisioned local dependencies and controlled network conditions.

M0 shall finalize the workload distributions, database service times, downstream latency profiles, and corresponding objectives before comparative measurements.

If a workload requires revised objectives, publish a new benchmark profile and rerun both implementations.

Do not retroactively adjust targets solely to qualify an otherwise unsuccessful result.

W4, W5, W9, and W10 shall receive workload-appropriate independent objectives.

### 14.7 Measurement procedure

For every competitive benchmark:

1. Verify application correctness.
2. Establish stable runtime initialization.
3. Warm relevant execution paths where applicable.
4. Establish the throughput and latency operating curve.
5. Identify the highest sustainable rate satisfying the workload constraints.
6. Repeat independent runs.
7. Report statistical dispersion and uncertainty.
8. Preserve raw measurements and configuration artifacts.

Initial sustained measurements should run for at least 15 minutes at the selected operating point, followed by longer stability testing for release candidates.

Include cold-start measurements separately.

### 14.8 Required performance metrics

Report:

- Successful requests per second.
- Offered requests per second.
- Accepted requests per second.
- Error and timeout rates.
- Rejection rates.
- p50, p95, p99, and p99.9 latency.
- Maximum observed latency.
- CPU-seconds per completed request.
- Total CPU consumption.
- CPU throttling.
- Peak and sustained memory.
- Allocation rate.
- Collection pauses.
- Worker utilization.
- Scheduling delay.
- Queueing delay.
- Time to readiness.
- Time to first successful request.

Do not infer application latency directly from collector pause duration.

### 14.9 Scaling efficiency

Define multicore scaling efficiency as:

`Efficiency(N) = Throughput(N) / (N × Throughput(1))`

The initial target is at least 80% efficiency through eight physical cores for workloads possessing sufficient parallelism and non-saturated external dependencies.

This corresponds to at least 6.4x throughput on eight cores.

Apply the formula under equivalent per-core conditions and workload constraints.

Where database capacity, external dependencies, serial application code, or transport infrastructure limits scaling, report the bottleneck separately.

### 14.10 Performance milestones

| Metric | Initial acceptance target | Optimization target |
| --- | --- | --- |
| One-worker parallel scheduler throughput relative to reference | At least 95% | At least 100% |
| Channel-hop latency | At least 2x improvement over reproduced baseline | Under 300 ns on specified uncontended workload |
| Eight-core scaling efficiency | At least 80% on eligible workloads | At least 90% |
| Recording throughput loss | At most 20% | At most 10% |
| W1 sustainable throughput versus original host | At least 2x | Maximize within resource constraints |
| Java throughput ratio on W2 and W3 | At least 0.50 individually | At least 1.00 individually |
| Representative backend aggregate versus Java | Establish verified baseline | At least 1.50 long-term |
| Error rate under normal supported load | Under 0.1% | As close to zero as practical |
| Sustained memory growth attributable to leaks | None | None |
| Replay divergence | Zero known divergence | Zero known divergence |
| Isolation violations | Zero | Zero |

The channel-hop benchmark shall explicitly distinguish one-way handoff latency from round-trip latency and include scheduler resumption where that is part of the measured operation.

Measure recording overhead against the same application, runtime configuration, CPU budget, memory budget, and latency objective.

No optimization target may be represented as achieved before measurement.

### 14.11 Java competitiveness stages

The project shall pursue the following stages.

| Stage | Throughput ratio relative to Java |
| --- | --- |
| Architectural qualification | 0.50 |
| Initial competitiveness | 0.75 |
| Competitive parity | 1.00 |
| Competitive advantage | 1.25 |
| Long-term leadership objective | 1.50 |

Architectural qualification requires the correctness, safety, isolation, and operational gates independently of throughput.

A ratio of 1.50 means 50% greater sustainable throughput under equivalent constraints.

It does not imply that Neura is universally 50% faster than Java.

### 14.12 Aggregate scoring

For an aggregate backend performance score, use a predeclared weighted geometric mean of valid workload ratios.

Mandatory workloads that fail correctness or service constraints shall not be silently excluded.

Report every constituent workload separately.

No aggregate result may conceal a failure in a mandatory workload.

Align reporting with Neura's broader performance strategy without allowing backend workloads to redefine the general-purpose language performance index.

### 14.13 Regression policy

Use calibrated statistical regression detection rather than requiring every individual noisy benchmark run to improve.

Initially investigate reproducible regressions exceeding 5% in mandatory performance measurements.

Critical regressions involving memory safety, resource bounds, or correctness have zero tolerance.

Performance exceptions require:

- A documented cause.
- Measured impact.
- Explicit maintainer approval.
- A remediation or acceptance rationale.

Inconclusive measurements shall be repeated rather than treated as successful verification.

---

## 15. Implementation milestones

### M0 — Baseline and reproducible evidence

Deliver:

- Reproduced architectural assessment.
- Complete profiling of the existing scheduler and server host.
- Reproducible benchmark infrastructure.
- Finalized workload profiles.
- Optimized Java baseline.
- Reference Neura baseline.
- Archived legacy trace fixtures.
- Initial threat model.

Exit criteria:

- Historical measurements verified or corrected.
- Benchmark procedures documented.
- Performance bottlenecks ranked by measured impact.
- Existing correctness and compatibility expectations recorded.

### M1 — Semantic and architectural contracts

Deliver:

- Parallel memory-model contract.
- Task lifecycle state machine.
- Park and wake-up protocol.
- Shared-operation linearization definitions.
- Lock-ordering policy.
- Resource-accounting model.
- Replay event model.
- Isolation audit plan.

Exit criteria:

- Critical concurrency contracts reviewed.
- Replay requirements integrated into scheduler design.
- No unresolved correctness-critical ownership assumptions.

### M2 — Reference execution improvements

Deliver:

- Persistent I/O registration.
- Bounded blocking-service infrastructure.
- Task storage improvements.
- Channel fast paths.
- Poll optimization.
- Eligible compiler inlining.

Exit criteria:

- Reference conformance preserved.
- Legacy trace compatibility preserved.
- Measurable hot-path improvement.
- No unexplained mandatory performance regressions.

Depends on M0 and relevant M1 contracts.

### M3 — Request-isolated service runtime

Deliver:

- Persistent worker processes.
- Multiplexed request executions.
- Independent execution state.
- Provider completion isolation.
- Request budgets.
- Process-isolation compatibility.
- Worker failure containment.

Exit criteria:

- No cross-request mutable-state leakage.
- Verified request cleanup.
- Improved W1 and W2 measurements.
- Correct operation under cancellation and overload.
- Documented security boundaries.

Depends on M1 and required M2 I/O infrastructure.

### M4 — Initialized-state snapshots

Deliver:

- Snapshot eligibility verification.
- Explicit snapshot initialization policy.
- Independent mutable-state cloning.
- Snapshot invalidation.
- Safe fallback initialization.

Exit criteria:

- No cross-request alias leakage.
- No unintended duplication of external resources.
- Initialization semantics preserved within the declared policy.
- Measured benefit on eligible applications.

Depends on M3.

Snapshot support is independently releasable and is not a prerequisite for parallel scheduling.

### M5 — Parallel scheduler foundation

Deliver:

- Shared run state.
- Worker-local and task-local state separation.
- Worker queues.
- Work stealing.
- Race-safe parking.
- Shared scheduler synchronization.
- Shared-heap collection coordination.
- Nested-parallelism coordination.

Exit criteria:

- Parallel conformance.
- Validated task ownership transitions.
- Successful sanitizer and stress testing.
- Correct single-worker and multicore execution.

Depends on M1 and relevant M2 improvements.

### M6 — Parallel recording and replay

Deliver:

- Trace version 5.
- Conservative event sequencing.
- External provider virtualization.
- Replay dependency gating.
- Divergence diagnostics.
- Legacy compatibility validation.
- Schedule exploration extensions.

Exit criteria:

- Zero known divergence in the required replay corpus.
- Successful one-worker replay of supported multicore recordings.
- No unintended real external effects during replay.
- Correct handling of truncated and invalid traces.

Depends on M1 and M5.

### M7 — Long-lived service runtime

Deliver:

- Persistent service lifecycle.
- Structured request scopes.
- HTTP service integration.
- Hierarchical resource budgets.
- Admission control.
- Backpressure.
- Failure isolation.
- Graceful shutdown.

Exit criteria:

- Correct handling of connection and request lifetimes.
- Bounded resource usage.
- Verified overload behavior.
- Successful sustained execution tests.
- No known request-scope isolation defects.

Depends on M3, M5, and M6.

### M8 — Enterprise operational qualification

Deliver:

- Runtime telemetry.
- Parallel task dumps.
- Lifecycle health reporting.
- Security policy.
- Production trace controls.
- Fault-injection coverage.
- Deployment documentation.
- Java competitive evaluation.

Exit criteria:

- Security and correctness gates satisfied.
- Minimum backend performance gates satisfied.
- Successful 24-hour soak testing.
- Operational documentation complete.
- Supported configurations explicitly identified.

Depends on M7.

M8 constitutes the first production qualification milestone for the parallel service runtime.

### M9 — Region-based memory management

Deliver:

- Task-local allocation regions.
- Verified cross-region reference model.
- Publication barriers.
- Safe bulk reclamation.
- Result and ownership transfer.
- Shared-region root tracking.

Exit criteria:

- Memory-safety and isolation guarantees preserved.
- No unbounded region retention.
- Measurable allocation or collection improvement.
- Demonstrated application-level benefit.
- Regression coverage for cross-region references and collection.

Depends on M5 and the established memory-model contracts.

M9 may proceed experimentally alongside later service milestones but shall not block production qualification of the validated shared-heap runtime.

### M10 — Advanced performance and platform expansion

Deliver as independently qualified improvements:

- Concurrent or incremental shared collection.
- Reduced-contention recording.
- Additional reactor architectures.
- Additional compiler optimizations.
- NUMA-aware scheduling where justified.
- macOS support.
- Windows support.
- Approved native interoperability configurations.
- Java parity and subsequent advantage milestones.

Each improvement requires independent correctness and performance qualification.

---

## 16. Risk register

| Risk | Severity | Mitigation |
| --- | --- | --- |
| Existing isolation checks assume cooperative single-threaded execution | Critical | Memory-model audit and compiler verification before parallel support |
| Lost wake-ups or duplicate scheduling | Critical | Explicit lifecycle state machines and systematic interleaving tests |
| Premature region reclamation | Critical | Ownership proof, cross-region reference invariants, conservative fallback |
| Incomplete deterministic replay | Critical | Conservative observable-event sequencing before partial-order optimization |
| Repeated external effects during replay | Critical | Virtualized providers and default prohibition of live effect re-execution |
| Cross-request state leakage | Critical | Independent execution state, snapshot validation, isolation testing |
| Unsafe multithreaded process creation | Critical | Dedicated process-creation architecture and zygote audit |
| Native code bypasses memory safety | Critical | Retain C15 until explicit interoperability guarantees are validated |
| Resource limits overshoot under contention | High | Reservation-before-commit and hierarchical accounting |
| Stop-the-world collection damages p99 | High | Measure safepoints and collection pauses; introduce validated regional improvements |
| Shared reactor becomes a bottleneck | High | Profile provider execution and introduce sharding where required |
| Scheduler starvation | High | Bounded locality preference, global servicing, liveness diagnostics |
| Nested parallelism exhausts workers | High | Coordinated process-wide concurrency budget |
| Snapshot changes initialization behavior | High | Explicit eligibility and opt-in policy |
| Persistent service memory retention | High | Lifetime accounting, soak testing, bounded queues, region reclamation |
| Replay recording introduces excessive contention | High | Conservative correctness baseline followed by measured optimization |
| Long-lived traces exhaust storage | High | Bounded recording policies and explicit completeness guarantees |
| Replay traces expose sensitive data | High | Access controls, retention, encryption, recording policies |
| Blocking services consume all execution capacity | High | Independent bounded pools and admission limits |
| Benchmark results overstate performance | High | Equivalent semantics, resource accounting, controlled workload profiles |
| Service shutdown cannot terminate | High | Staged drain, cancellation, supervision, hard process deadline |
| Compiler-generated code lacks complete root metadata | Critical | Safepoint contract and cross-tier validation |

---

## 17. Documentation and compatibility

Update the relevant specifications and implementation documentation, including:

- Concurrency specification.
- `NVM.md`.
- Server host documentation.
- Memory model documentation.
- Compiler optimization documentation.
- Runtime resource-limit documentation.
- Trace format documentation.
- Native interoperability documentation.
- Worker sandbox documentation.
- Benchmark methodology.
- Deployment documentation.
- `Status.md`.

Document changes by established architectural subject rather than relying permanently on line numbers from a historical commit.

Where affected, update:

| Component | Responsibility |
| --- | --- |
| NeuraIR | Isolation, ownership, publication, and memory-model verification |
| IR optimization | Safepoint preservation and logical event compatibility |
| Converter | Required barriers, root metadata, ownership transitions |
| NVR | Verified execution metadata and additional operations if required |
| NVM | Scheduling, collection, execution, recording, resource enforcement |
| Host runtime | I/O, service lifecycle, isolation, provider coordination |
| Native container | Scheduler configuration and compatibility metadata |
| Standard library | Structured service integration and operational facilities |

Do not assume that no NVR, IR, or image-format changes will be necessary.

Determine changes from the established semantic contracts.

Avoid source-language syntax changes unless a verified architectural requirement cannot be represented safely through existing facilities.

Documentation shall clearly distinguish:

- Normative language guarantees.
- Supported runtime behavior.
- Implementation-specific optimization policies.
- Platform-specific restrictions.
- Verified benchmark results.
- Engineering performance objectives.
- Experimental configurations.

No unsupported capability shall be described as production-ready.

---

## 18. Explicit architectural decisions

The following decisions govern the implementation.

1. Reference scheduling remains the semantic oracle.
2. Parallel scheduling uses bounded workers and locality-aware work stealing.
3. Request isolation and OS security isolation are independent concepts.
4. Untrusted code requires an appropriate OS-enforced isolation boundary.
5. Trusted request-isolated execution may use persistent in-process workers.
6. Long-lived service execution is explicitly selected.
7. Snapshot initialization is initially opt-in and eligibility-checked.
8. Linux `epoll` is the initial scalable readiness implementation.
9. Correct, auditable synchronization takes precedence over premature lock-free algorithms.
10. The shared-heap parallel runtime precedes task-affine memory management.
11. Bulk reclamation requires verified ownership and lifetime conditions.
12. Replay semantics are designed before parallel synchronization implementation.
13. The initial replay protocol uses conservative observable-event sequencing.
14. Partial-order recording is a subsequent optimization.
15. Replay does not repeat real external side effects by default.
16. Deterministic parallel scheduling without recording is deferred.
17. Hierarchical resource budgets are mandatory for production service execution.
18. Native interoperability restrictions remain until their replacement is verified.
19. Linux is the initial production platform.
20. Java parity is the competitive milestone, with 1.50x aggregate throughput as the long-term leadership objective.
21. Performance claims require correctness and equivalent resource constraints.
22. Experimental memory-management improvements must not delay the release of a validated production scheduler.

---

## 19. Engineering acceptance policy

No milestone shall be considered complete solely because its implementation compiles, exposes the intended API, or passes a minimal demonstration.

Completion requires:

- Implementation of the specified behavior.
- Relevant correctness tests.
- Concurrency and lifetime validation.
- Resource-accounting validation.
- Appropriate failure testing.
- Documentation.
- Compatibility assessment.
- Reproducible performance evidence where applicable.

Temporary stubs, silent fallbacks, skipped tests, unsupported feature claims, and unverified architectural assumptions do not satisfy completion criteria.

Partial implementation shall remain explicitly identified as experimental or incomplete.

The project shall not be declared production-ready while known violations of mandatory invariants remain unresolved.

---

## 20. Reference material

The following external references provide implementation and evaluation context:

- [OpenJDK JEP 444 — Virtual Threads](https://openjdk.org/jeps/444)
- [OpenJDK JEP 491 — Synchronize Virtual Threads without Pinning](https://openjdk.org/jeps/491)
- [Java Virtual Threads documentation](https://docs.oracle.com/en/java/javase/26/core/virtual-threads.html)
- [Linux event notification interface](https://man7.org/linux/man-pages/man7/epoll.7.html)
- [Linux cgroup v2 resource controls](https://docs.kernel.org/admin-guide/cgroup-v2.html)
- [OpenTelemetry HTTP semantic conventions](https://opentelemetry.io/docs/specs/semconv/http/)

External implementations provide architectural references, not substitutes for Neura's own correctness requirements.

---

## 21. Final objective

The objective is not merely to enable multiple operating-system threads to execute Neura bytecode.

The objective is to establish a unified execution architecture capable of supporting reliable, efficient, observable, and memory-safe concurrent applications across Neura's general-purpose and enterprise workloads.

Neura shall exploit compiler-enforced isolation and structured ownership to reduce the synchronization, allocation, and reclamation costs traditionally associated with managed concurrent runtimes.

Where those properties permit stronger correctness guarantees or more efficient execution, the runtime shall take advantage of them without introducing hidden costs, weakening isolation, or sacrificing predictable application behavior.

The project succeeds when Neura can operate realistic enterprise services under sustained load with competitive throughput, controlled tail latency, bounded resource consumption, dependable failure handling, and reproducible execution behavior.

Its ultimate competitive achievement shall be delivering greater useful application performance than established managed runtimes under equivalent constraints, while retaining the safety, isolation, and replay capabilities that distinguish Neura's execution model.
