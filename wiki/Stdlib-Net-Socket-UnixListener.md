# `Std.Net.Socket.UnixListener`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Socket.UnixListener`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-listener.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Socket.UnixListener`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **UnixListener** · [`export const UnixListener = class implements Listener<UnixAddr, UnixStream>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-listener.nra#L24)
  A listening Unix-domain stream socket. Tagged `.NoDiscard(reason: "a listener must be closed")`, `.NotThreadSafe`.
- **UnixListener.UnixListener** · [`export const init = func(opened: int64, address: UnixAddr)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-listener.nra#L34)
  Use `bind`; the ID comes from the library.
- **UnixListener.UnixListener** · [`export const address = func -> UnixAddr`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-listener.nra#L40)
  The bound address.
- **UnixListener.UnixListener** · [`export const accept = func -> Result<UnixStream>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-listener.nra#L45)
  Waits for the next connection; its local address is this listener's, and its peer is the address the peer bound, or `None` for an unnamed peer (the usual case). Tagged `.NoDiscard`.
- **UnixListener.UnixListener** · [`export const close = func -> Result<Unit>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-listener.nra#L66)
  Releases the listener. Closing again returns Ok.
- **UnixListener.UnixListener** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-listener.nra#L77)
  Text such as "UnixListener(/run/app.sock)".
- **UnixListener** · [`export let bind = func(address: UnixAddr) -> Result<UnixListener>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/socket/unix-listener.nra#L82)
  Listens on `address`. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/Kayyo321/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
