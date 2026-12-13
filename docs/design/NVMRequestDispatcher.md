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
