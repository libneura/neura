# `Std.Net.Dns.HostsFile`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Dns.HostsFile`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Dns.HostsFile`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **HostsFile** · [`export const DefaultPath = "/etc/hosts"`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L29)
  The usual location of the host table on Linux and macOS. Windows keeps its table at `%SystemRoot%/System32/drivers/etc/hosts` (usually `C:/Windows/System32/drivers/etc/hosts`), and a Windows program passes that path to `read`. On Windows this constant names `/etc/hosts` on the current drive, which normally does not exist, so reading it fails with NotFound.
- **HostsFile** · [`export const HostsEntry = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L32)
  One accepted line: an address and its names, the canonical name first.
- **HostsFile.HostsEntry** · [`export last address: ips.IpAddr`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L34)
  The address of the line.
- **HostsFile.HostsEntry** · [`export last names: string[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L36)
  The canonical name followed by the aliases, as written (trailing dot dropped).
- **HostsFile.HostsEntry** · [`export const init = func(ip: ips.IpAddr, host_names: string[list])`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L39)
  An entry for `ip` with `host_names` (at least one).
- **HostsFile.HostsEntry** · [`export const canonical_name = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L46)
  The first name on the line. Tagged `.NoDiscard`.
- **HostsFile.HostsEntry** · [`export const has_name = func(name: string) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L50)
  Whether `name` is one of the entry's names, ASCII case-insensitively, a trailing dot ignored. Tagged `.NoDiscard`.
- **HostsFile.HostsEntry** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L61)
  Equal when the addresses are equal and the names are equal in order (case-sensitively).
- **HostsFile.HostsEntry** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L77)
  Combines the address hash and the name hashes.
- **HostsFile.HostsEntry** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L86)
  The line form, such as "127.0.0.1 localhost loopback".
- **HostsFile** · [`export const HostsProblem = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L91)
  A skipped line: its 1-based number, its text, and why it was skipped.
- **HostsFile.HostsProblem** · [`export last line: int`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L93)
  The 1-based line number.
- **HostsFile.HostsProblem** · [`export last text: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L95)
  The line as read, without its end-of-line characters.
- **HostsFile.HostsProblem** · [`export last reason: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L97)
  Why the line was skipped.
- **HostsFile.HostsProblem** · [`export const init = func(number: int, line_text: string, why: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L100)
  A problem on line `number`.
- **HostsFile.HostsProblem** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L107)
  Equal when the line number, text and reason are equal.
- **HostsFile.HostsProblem** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L115)
  Combines the line number, text and reason.
- **HostsFile.HostsProblem** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L119)
  Text such as "line 3: invalid address".
- **HostsFile** · [`export const HostsFile = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L123)
  A parsed host table: its entries in file order and the lines it skipped.
- **HostsFile.HostsFile** · [`export const init = func(accepted: HostsEntry[list], rejected: HostsProblem[list])`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L130)
  A table of `accepted` entries and `rejected` lines.
- **HostsFile.HostsFile** · [`export const entries = func -> HostsEntry[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L137)
  The accepted entries in file order. Tagged `.NoDiscard`.
- **HostsFile.HostsFile** · [`export const problems = func -> HostsProblem[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L141)
  The skipped lines in file order. Tagged `.NoDiscard`.
- **HostsFile.HostsFile** · [`export const size = func -> int`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L145)
  The number of accepted entries. Tagged `.NoDiscard`.
- **HostsFile.HostsFile** · [`export const lookup = func(name: string) -> ips.IpAddr[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L149)
  Every address listed for `name`, in file order, both families; empty when none. Tagged `.NoDiscard`.
- **HostsFile.HostsFile** · [`export const lookup_family = func(name: string, wanted: AddressFamily) -> ips.IpAddr[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L161)
  The addresses of `name` of one family (`AddressFamily.Ipv4` or `Ipv6`), in file order. Tagged `.NoDiscard`.
- **HostsFile.HostsFile** · [`export const lookup_v4 = func(name: string) -> ips.IpAddr[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L173)
  The IPv4 addresses of `name`. Tagged `.NoDiscard`.
- **HostsFile.HostsFile** · [`export const lookup_v6 = func(name: string) -> ips.IpAddr[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L177)
  The IPv6 addresses of `name`. Tagged `.NoDiscard`.
- **HostsFile.HostsFile** · [`export const reverse = func(ip: ips.IpAddr) -> string[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L182)
  Every name listed for `ip` (equal addresses, zone included), in file order, canonical names first within each line; empty when none. Tagged `.NoDiscard`.
- **HostsFile.HostsFile** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L195)
  Equal when the entries and the problems are equal, in order.
- **HostsFile.HostsFile** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L212)
  Combines the hashes of the entries and the problems, consistent with equals.
- **HostsFile.HostsFile** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L224)
  Text such as "HostsFile(3 entries, 1 problems)".
- **HostsFile** · [`export let empty = func -> HostsFile`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L230)
  A table with no entries. Tagged `.NoDiscard`.
- **HostsFile** · [`export let parse = func(text: string) -> HostsFile`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L234)
  Parses host-table text; never fails. Invalid lines are skipped and listed in `problems`. Tagged `.NoDiscard`.
- **HostsFile** · [`export let read = func(path: string) -> Result<HostsFile>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L278)
  Reads and parses the file at `path` (usually `DefaultPath`, or the Windows location it names). Fails only when the file cannot be read as UTF-8 text. Tagged `.NoDiscard`.
- **HostsFile** · [`export let name_problem = func(name: string) -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/dns/hosts-file.nra#L285)
  Why `name` is not a valid host-table name, or "" when it is. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/Kayyo321/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
