# `Std.Net.Core.IpAddr`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Core.IpAddr`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Core.IpAddr`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **IpAddr** · [`export const IpAddr = enum (V4(v4.Ipv4Addr), V6(v6.Ipv6Addr))`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L26)
  An IPv4 or an IPv6 address. Since 0.3.0.
- **IpAddr** · [`export let parse = func(text: string) -> Result<IpAddr>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L31)
  Parses an IPv6 address (with optional zone) when the text contains `:`, otherwise a strict dotted-decimal IPv4 address; the error is that of the parser chosen. Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **IpAddr** · [`export let to_string = func(ip: IpAddr) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L48)
  The address's canonical text (dotted decimal, or RFC 5952 with any zone). Tagged `.Pure`, `.ThreadSafe`.
- **IpAddr** · [`export let octets = func(ip: IpAddr) -> List<uint8>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L55)
  The address bytes in network order: 4 for IPv4, 16 for IPv6 (the zone is not included). Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`.
- **IpAddr** · [`export let family = func(ip: IpAddr) -> AddressFamily`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L62)
  `AddressFamily.Ipv4` or `AddressFamily.Ipv6`. Tagged `.Pure`, `.ThreadSafe`.
- **IpAddr** · [`export let equals = func(a: IpAddr, b: IpAddr) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L69)
  Tests whether both are the same family and equal addresses (an IPv6 zone included). Tagged `.ThreadSafe`.
- **IpAddr** · [`export let hash = func(ip: IpAddr) -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L82)
  A hash consistent with `equals`: the family tag combined with the address's hash code. Tagged `.Pure`, `.ThreadSafe`.
- **IpAddr** · [`export let is_loopback = func(ip: IpAddr) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L89)
  Tests for `127.0.0.0/8` or `::1`, looking through an IPv4-mapped address. Tagged `.Pure`, `.ThreadSafe`.
- **IpAddr** · [`export let unmapped = func(ip: IpAddr) -> IpAddr`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L97)
  The IPv4 address an IPv4-mapped address (`::ffff:a.b.c.d`) maps, as a `V4` value; any other address as it is. Tagged `.NoDiscard`, `.Pure`, `.ThreadSafe`. Since 0.3.1.
- **IpAddr** · [`export let is_unspecified = func(ip: IpAddr) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L107)
  Tests for `0.0.0.0` or `::`, looking through an IPv4-mapped address. Tagged `.Pure`, `.ThreadSafe`. Since 0.3.1.
- **IpAddr** · [`export let is_private = func(ip: IpAddr) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L115)
  Tests for the private ranges of RFC 1918 or the unique local addresses `fc00::/7` (RFC 4193), looking through an IPv4-mapped address. Tagged `.Pure`, `.ThreadSafe`. Since 0.3.1.
- **IpAddr** · [`export let is_link_local = func(ip: IpAddr) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L122)
  Tests for `169.254.0.0/16` or `fe80::/10`, looking through an IPv4-mapped address. Tagged `.Pure`, `.ThreadSafe`. Since 0.3.1.
- **IpAddr** · [`export let is_multicast = func(ip: IpAddr) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L129)
  Tests for `224.0.0.0/4` or `ff00::/8`, looking through an IPv4-mapped address. Tagged `.Pure`, `.ThreadSafe`. Since 0.3.1.
- **IpAddr** · [`export let is_documentation = func(ip: IpAddr) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/core/ip-addr.nra#L137)
  Tests for the documentation ranges of RFC 5737 or `2001:db8::/32`, looking through an IPv4-mapped address. Tagged `.Pure`, `.ThreadSafe`. Since 0.3.1.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
