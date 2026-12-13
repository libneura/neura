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
