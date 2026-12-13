# Retained-resource reservations

`ResourceBudget` is an internal primitive for the planned
[NVM multicore scheduler and service runtime](NVMMulticoreScheduler.md).
It is not connected to request admission, the NVM scheduler or `RunLimits`
yet. Existing CLI defaults and step/heap-cell semantics do not change.

## Contract

A hierarchy has one serialization lock. Each operation charges the leaf
and every ancestor. It first checks every requested category at every
level, then reserves all of them or none. At each level and in each
category, `reserved + retained <= limit`. Unused reservations are returned
on scope exit. A committed lease keeps the charge until the resource is
released, rolled back, or handed to a new owner by moving the lease.
Leases keep the corresponding budget nodes alive. A lease is not itself
safe to use concurrently from several threads.

`Lease::reparent` moves a reservation or committed charge to another
scope in the same hierarchy. The destination-only path must have room
before any counters change. Common ancestors already own the charge
and are not charged a second time. Cross-domain moves are unsupported.

Use this only for simultaneously retained capacity. Cumulative steps,
physical memory limits, renewable quotas, deadline policy and replay
ordering require their separate contracts. Logical cells and managed
bytes may both be charged; neither is a substitute for OS enforcement.

## Integration rules

- Charge before publishing an operation that uses capacity. If preparation
  fails, keep the lease uncommitted and let it roll back.
- Define how the owner commits the operation and attaches the committed
  lease without leaving an observable partially admitted operation.
- Reparent at the resource's logical ownership transition. Prepare any
  fallible work first and prevent observers from seeing a half-completed
  transition. The budget primitive does not transfer a task, object or root.
- Keep the charge alive until the actual resource is released. For example,
  cancelling a parked task does not free a DNS slot until the underlying
  request actually finishes and its resources can be reclaimed.
- Do not call provider or application code from the budget lock. No budget
  operation acquires scheduler, provider, queue or trace locks. Before use
  from those components, document composition with their lock ordering.
- During strict recording, a shared hard-budget outcome must also be
  sequenced at the operation's logical commit point. This primitive by
  itself neither records nor reproduces allocation order.

The initial conservative design does not batch credits or advertise
uncontended latency. Measure contention before selecting a fast path.
The focused test exercises rollback across several categories, ancestor
caps, destruction and moves, the largest representable counts, and
contention between sibling scopes for the final shared reservation.
