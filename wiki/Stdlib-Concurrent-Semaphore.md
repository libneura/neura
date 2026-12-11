# `Std.Concurrent.Semaphore`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Concurrent.Semaphore`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/semaphore.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Concurrent.Semaphore`](#exported-declarations)
- [The `Std.Concurrent` modules and their contracts](Stdlib-Design#19-stdconcurrent)
- [Concurrency specification](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md): tasks, isolation, the memory model, the scheduler, and limits
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Semaphore** · [`export const AcquireOutcome = enum (Acquired, Cancelled)`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/semaphore.nra#L9)
  What an acquire reports.
- **Semaphore** · [`export const Semaphore = class`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/semaphore.nra#L14)
  A fixed number of permits. A permit is a place in a channel: taking one is a receive, so tasks that wait are served first come, first served, and a wait can be cancelled. Tagged `.ThreadSafe`.
- **Semaphore.Semaphore** · [`export const init = func(taking: channels.Receiver<bool>, giving: channels.Sender<bool>)`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/semaphore.nra#L19)
  A semaphore that owns the two ends of its permit channel. Use create.
- **Semaphore.Semaphore** · [`export const acquire = func -> AcquireOutcome`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/semaphore.nra#L26)
  Waits until a permit is free and takes it. Tagged `.NoDiscard(reason: "a cancelled acquire holds no permit")`.
- **Semaphore.Semaphore** · [`export const try_acquire = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/semaphore.nra#L33)
  Takes a permit if one is free; never waits. Tagged `.NoDiscard(reason: "the result says whether a permit was taken")`.
- **Semaphore.Semaphore** · [`export const release = func`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/semaphore.nra#L40)
  Returns a permit and wakes the task that has waited longest. Releasing more permits than the semaphore was created with traps.
- **Semaphore.Semaphore** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/semaphore.nra#L50)
  Names the semaphore.
- **Semaphore** · [`export let create = func(permits: int) -> Semaphore`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/semaphore.nra#L54)
  A semaphore with `permits` permits, all free. A negative count traps.
<!-- END SOURCE API -->

## Detailed contracts

The following sections give this module's contract from the [standard-library design](Stdlib-Design#19-stdconcurrent) and the [concurrency specification](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md). The source and current [language status](Status) identify shipped behavior.

### Contract

`Semaphore` is a counting semaphore that tasks may share ([Concurrency, section 8](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md#8-shared-state)). It bounds how many tasks do something at once.

```neura
const limited = func(permits: semaphores.Semaphore, job: int) -> int {
    match (permits.acquire()) {
        semaphores.AcquireOutcome.Acquired => {
            let answer = square(job);
            permits.release();
            return answer;
        },
        semaphores.AcquireOutcome.Cancelled => {
            return -1;
        },
    }
};
```

- `create(permits)` returns a semaphore with that many permits, all free. A negative count traps with `invalid argument: permits`.
- `acquire()` parks until a permit is free and takes it. It returns `AcquireOutcome.Acquired`, or `AcquireOutcome.Cancelled` when the task's scope is cancelled while it waits; no permit is then held.
- `try_acquire()` takes a permit if one is free and returns whether it did. It never parks.
- `release()` returns a permit and wakes the task that has waited longest. Releasing more permits than the semaphore was created with traps with `invalid state: released more permits than were created`.
- A permit is a place in a channel of `bool`: taking one is a receive. Waiting tasks are therefore served first come, first served, and a wait can be cancelled.
- Nothing releases a permit automatically. A task that returns early, on cancellation for example, releases what it holds first.

### Transfer and task safety

A `Semaphore` is a transferable handle. Every member is task-safe. They use channel operations, so the worker of a parallel map cannot use a semaphore. A program that uses this module cannot use `Std.DynamicForeign` or a C import ([Concurrency, section 16](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md#16-limits)).
