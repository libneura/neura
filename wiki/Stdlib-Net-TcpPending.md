# `Std.Net.TcpPending`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.TcpPending`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/tcp-pending.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.TcpPending`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Std.Concurrent.Pending](Stdlib-Concurrent-Pending): what each operation returns
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **TcpPending** · [`export let start_read = func(stream: TcpStream, max: int) -> pending.Pending<Result<List<uint8>>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tcp-pending.nra#L38)
  Starts `stream.read(max)`. A maximum below 1 traps. Tagged `.NoDiscard`.
- **TcpPending** · [`export let start_write = func(stream: TcpStream, data: List<uint8>) -> pending.Pending<Result<Unit>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tcp-pending.nra#L59)
  Starts `stream.write(data)`: one host request that writes every byte within the stream's write timeout, going on while the task does other work, so a `select` arm on it is ready once the socket has taken all the data. Until its `wait()` returns, every other write of the stream and `shutdown_write` fail at once; while an earlier started write has not been waited for, this one is not started and its `wait()` returns that error. Its `abandon()` or `close()` ends the stream's writing side. Tagged `.NoDiscard`.
- **TcpPending** · [`export let start_accept = func(listener: TcpListener) -> pending.Pending<Result<TcpStream>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tcp-pending.nra#L87)
  Starts `listener.accept()`. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments and [Concurrency, section 6.1](https://github.com/libneura/neura/blob/main/docs/lang/Concurrency.md#61-waiting-for-a-host-request-in-a-select). This module was added in 0.3.1. The source and the [language status](Status) identify shipped behavior.
