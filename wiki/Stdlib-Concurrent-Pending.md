# `Std.Concurrent.Pending`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Concurrent.Pending`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/pending.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Concurrent.Pending`](#exported-declarations)
- [The `Std.Concurrent` modules and their contracts](Stdlib-Design#19-stdconcurrent)
- [Concurrency specification](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md): tasks, isolation, the memory model, the scheduler, and limits
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Pending** · [`export const Pending = class<T> implements closeable.Closeable, reflect_policy.Strip`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/pending.nra#L21)
  A started host request and, once waited for, its result. It belongs to the task that started the request and is not transferable. Only the library makes one, through the `start_` functions of this module, `Std.Net.TcpPending` and `Std.Net.Quic.QuicPending`: its constructor and `of` are internal and take a seal no program can import, and reflection keeps only its name (`ReflectPolicy.Strip`), so no program can build one around a handle it chose. Tagged `.NotThreadSafe`.
- **Pending.Pending** · [`export const wait = func -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/pending.nra#L41)
  Parks until the request has completed, then returns its result. Later calls return the same result. Not cancellable itself: cancelling the task cancels the request, whose result is then its completion or the operation's Cancelled error. Fails after `abandon` or `close`.
- **Pending.Pending** · [`export const cancel = func`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/pending.nra#L56)
  Asks the host to cancel the request if it has not completed, and returns at once. A later `wait` returns the completion, if the operation finished first, or its Cancelled error.
- **Pending.Pending** · [`export const abandon = func`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/pending.nra#L65)
  Gives the request up when no result is kept: it is cancelled if its service can be, and its answer is dropped. A later `wait` fails. Nothing happens once a result is kept. The request keeps its `--max-pending-requests` slot until the answer to the cancel is delivered at a later scheduling point.
- **Pending.Pending** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/pending.nra#L84)
  `abandon`, for `using`. Always Ok.
- **Pending.Pending** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/pending.nra#L99)
  Names the pending request.
- **Pending** · [`export let start_sleep = func(span: Duration) -> Pending<Result<Unit>>`](https://github.com/libneura/neura/blob/main/stdlib/std/concurrent/pending.nra#L113)
  Starts a sleep of the duration and returns at once: the started form of `SystemClock.sleep`. Its `wait()` returns Ok once the span has passed on the run's monotonic clock, or an Io error of kind Cancelled when the request was cancelled first. Under `--virtual-time` it ends at the virtual deadline, so a select over it, a channel and a timer has an exact order. Needs the clock capability. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The following sections give this module's contract from the [standard-library design](Stdlib-Design#19-stdconcurrent) and the [concurrency specification](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md). The source and current [language status](Status) identify shipped behavior.

### Contract

A `Pending<T>` is a host operation that was started rather than awaited ([Concurrency, section 6.1](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md#61-waiting-for-a-host-request-in-a-select)). The task goes on while the host works, and `wait()` collects the result later. `start_sleep(span)` is the started form of `SystemClock.sleep(span)`.

```neura
const wait_or_message = func(inbox: channels.Receiver<int>) -> int {
    last sleeping = pending.start_sleep(durations.of_millis(100));
    select {
        let finished = sleeping.wait() => {
            return -1;
        },
        let message = inbox.receive() => {
            sleeping.abandon();
            return 0;
        },
    }
};
```

- `wait()` parks until the request has completed and returns its result; later calls return the same result. It is not cancellable itself: cancelling the task cancels the request, so the wait still ends, with the completion or an `Io` error of kind `Cancelled`.
- `cancel()` asks the host to cancel a request that has not completed and returns at once.
- `abandon()`, and `close()` for `using`, give up a request with no kept result. A later `wait()` traps with `invalid state: the started request was abandoned`.

### Select

`p.wait()` can be an arm of a `select` statement. An arm that loses keeps its request, so no answer is lost. `select_handle()` and `wait_selected(code)` are what the statement calls; a program does not call them.

### Limits, transfer, and task safety

- A `Pending<T>` belongs to the task that started its request. It is `.NotThreadSafe`, so it is not transferable (E0602).
- A started request counts toward `--max-pending-requests` and costs 8 heap cells until it is released; its answer counts toward `--max-held-answer-cells` until it is taken ([Concurrency, section 10.3](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md#103-limits)).
- A program that uses this module cannot use `Std.DynamicForeign` or a C import ([Concurrency, section 16](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md#16-limits)).
