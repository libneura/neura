# `Std.Net.Socket.UnixSeqPacketSocket`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Socket.UnixSeqPacketSocket`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Socket.UnixSeqPacketSocket`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **UnixSeqPacketSocket** · [`export const MaxRecord: int = 65536`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L30)
  The longest record `receive` returns whole, in bytes: 65,536.
- **UnixSeqPacketSocket** · [`export let UnixSeqPacketSocket = class implements SeqPacketSocket<UnixAddr>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L34)
  One connected Unix-domain sequenced-packet socket. Tagged `.Final`, `.NoDiscard(reason: "a socket must be closed")`, `.NotThreadSafe`.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let truncated: bool = false { get }`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L49)
  Whether the last record received was longer than the limit and came back cut. Read-only.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let init = func(opened: int64, text: string, dialed: Optional<UnixAddr>, local: Optional<UnixAddr>)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L53)
  Use `connect` or `UnixSeqPacketListener.accept`; the ID comes from the library.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let receive = func -> Result<Optional<uint8[list]>>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L62)
  The next record, at most `MaxRecord` bytes, or `None` at the end of the connection. Tagged `.NoDiscard`.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let receive_record = func(max: int) -> Result<Optional<uint8[list]>>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L68)
  The next record, cut at `max` bytes when longer (then `truncated` is true), or `None` at the end of the connection. Fails with TimedOut when no record arrives within the read timeout, and with Cancelled when the task's scope is cancelled first. A maximum below 1 traps with "invalid argument: max". Tagged `.NoDiscard`.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let send = func(data: uint8[list]) -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L83)
  Sends `data` as one record. Fails with InvalidInput for an empty record, which a peer could not tell from the end of the connection. Tagged `.NoDiscard`.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let read_timeout = func -> Duration`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L97)
  The longest a receive waits; zero waits without limit.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let set_read_timeout = func(timeout: Duration)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L100)
  Sets the read timeout. A negative timeout traps with "invalid argument: negative timeout".
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let peer_address = func -> Optional<UnixAddr>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L105)
  The dialed peer; for an accepted socket, the path its peer bound, or `None` for an unnamed peer.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let local_address = func -> Result<UnixAddr>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L109)
  The listener's address for an accepted socket; otherwise the host's report of the bound address. Tagged `.NoDiscard`.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let close = func -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L122)
  Releases the connection. Closing again returns Ok.
- **UnixSeqPacketSocket.UnixSeqPacketSocket** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L132)
  Text such as "UnixSeqPacketSocket(to @bus)" or "UnixSeqPacketSocket(accepted on @bus)".
- **UnixSeqPacketSocket** · [`export let connect = func(address: UnixAddr) -> Result<UnixSeqPacketSocket>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-socket.nra#L149)
  Connects to the sequenced-packet listener at `address` (`neura.net.unix.seqpacket.connect`). Fails with Unsupported off Linux, and with Busy when the listener's queue is full. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.1 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. Unix-domain sequenced-packet sockets exist only on Linux; elsewhere the module's operations fail with `Unsupported`. The source and the [language status](Status) identify shipped behavior.
