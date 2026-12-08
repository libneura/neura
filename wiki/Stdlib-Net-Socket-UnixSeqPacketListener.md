# `Std.Net.Socket.UnixSeqPacketListener`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Socket.UnixSeqPacketListener`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-listener.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Socket.UnixSeqPacketListener`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **UnixSeqPacketListener** · [`export const UnixSeqPacketListener = class implements Listener<UnixAddr, UnixSeqPacketSocket>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-listener.nra#L24)
  A listening Unix-domain sequenced-packet socket. Tagged `.NoDiscard(reason: "a listener must be closed")`, `.NotThreadSafe`.
- **UnixSeqPacketListener.UnixSeqPacketListener** · [`export const init = func(opened: int64, address: UnixAddr)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-listener.nra#L34)
  Use `bind`; the ID comes from the library.
- **UnixSeqPacketListener.UnixSeqPacketListener** · [`export const address = func -> UnixAddr`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-listener.nra#L40)
  The bound address.
- **UnixSeqPacketListener.UnixSeqPacketListener** · [`export const accept = func -> Result<UnixSeqPacketSocket>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-listener.nra#L45)
  Waits for the next connection; its local address is this listener's, and its peer is the address the peer bound, or `None` for an unnamed peer (the usual case). Tagged `.NoDiscard`.
- **UnixSeqPacketListener.UnixSeqPacketListener** · [`export const close = func -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-listener.nra#L55)
  Releases the listener. Closing again returns Ok.
- **UnixSeqPacketListener.UnixSeqPacketListener** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-listener.nra#L66)
  Text such as "UnixSeqPacketListener(@bus)".
- **UnixSeqPacketListener** · [`export let bind = func(address: UnixAddr) -> Result<UnixSeqPacketListener>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-seq-packet-listener.nra#L81)
  Listens on `address` (`neura.net.unix.seqpacket.listen`). Fails with Unsupported off Linux. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.1 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. Unix-domain sequenced-packet sockets exist only on Linux; elsewhere the module's operations fail with `Unsupported`. The source and the [language status](Status) identify shipped behavior.
