# `Std.Net.Dns.StubResolver`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Dns.StubResolver`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Dns.StubResolver`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **StubResolver** · [`export const MaxCnameChain: int = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L54)
  The most CNAME links followed for one question.
- **StubResolver** · [`export const EdnsPayloadSize: int = 1232`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L56)
  The EDNS UDP payload size offered (the DNS flag day 2020 value).
- **StubResolver** · [`export const Upstream = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L60)
  One upstream server: a datagram (or stream) transport and an optional stream transport for truncated answers.
- **StubResolver.Upstream** · [`export last primary: transports.DnsTransport`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L62)
  The first transport tried.
- **StubResolver.Upstream** · [`export last fallback: transports.DnsTransport?`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L64)
  The stream transport for truncated answers.
- **StubResolver.Upstream** · [`export const init = func(first: transports.DnsTransport)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L67)
  A server reached through `first` only; or with a stream fallback.
- **StubResolver.Upstream** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L76)
  Text such as "Upstream(MemoryTransport(a, 2 records))".
- **StubResolver** · [`export const Source = enum (Hosts, Cache, Network)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L80)
  Where an answer came from.
- **StubResolver** · [`export const Answer = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L83)
  The outcome of a lookup.
- **StubResolver.Answer** · [`export last question: messages.Question`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L85)
  The question finally answered (the last search candidate tried).
- **StubResolver.Answer** · [`export last canonical_name: names.DnsName`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L87)
  The name the records belong to after following CNAMEs.
- **StubResolver.Answer** · [`export last aliases: List<names.DnsName>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L89)
  The aliases followed, in order.
- **StubResolver.Answer** · [`export last records: List<messages.ResourceRecord>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L91)
  The records of the type asked (empty for NXDOMAIN or NODATA).
- **StubResolver.Answer** · [`export last rcode: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L93)
  NOERROR or NXDOMAIN.
- **StubResolver.Answer** · [`export last source: Source`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L95)
  Where it came from.
- **StubResolver.Answer** · [`export const init = func(asked: messages.Question, canonical: names.DnsName, alias_list: List<names.DnsName>, found: List<messages.ResourceRecord>, code: int, origin: Source)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L98)
  An answer.
- **StubResolver.Answer** · [`export const is_name_error = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L110)
  Whether the name does not exist. Tagged `.NoDiscard`.
- **StubResolver.Answer** · [`export const is_no_data = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L114)
  Whether the name exists without records of the type. Tagged `.NoDiscard`.
- **StubResolver.Answer** · [`export const addresses = func -> List<ips.IpAddr>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L118)
  The addresses among the records (A and AAAA). Tagged `.NoDiscard`.
- **StubResolver.Answer** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L136)
  Text such as "Answer(www.example.com. IN A, 2 records, Network)".
- **StubResolver** · [`export const StubResolver = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L159)
  The resolver. Tagged `.NotThreadSafe`.
- **StubResolver.StubResolver** · [`export last config: resolv_confs.ResolvConf`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L161)
  Search list, ndots, attempts, rotate and edns0.
- **StubResolver.StubResolver** · [`export last hosts: hosts_files.HostsFile`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L163)
  The hosts table.
- **StubResolver.StubResolver** · [`export last cache: caches.DnsCache`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L165)
  The answer cache.
- **StubResolver.StubResolver** · [`export const init = func(settings: resolv_confs.ResolvConf, host_file: hosts_files.HostsFile, store: caches.DnsCache, upstreams: List<Upstream>, random: RandomSource)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L176)
  A resolver. With no servers every network lookup fails with `dns.no_servers`.
- **StubResolver.StubResolver** · [`export const add_route = func(suffix: string, upstreams: List<Upstream>) -> Result<int>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L186)
  Sends names within `suffix` to `upstreams` (split horizon). Err when the suffix does not parse.
- **StubResolver.StubResolver** · [`export const servers_for = func(name: names.DnsName) -> List<Upstream>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L194)
  The servers for a name: the longest matching route, else the defaults. Tagged `.NoDiscard`.
- **StubResolver.StubResolver** · [`export const candidates = func(name: string) -> Result<List<names.DnsName>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L215)
  The candidate names for `name` after search-list expansion. Tagged `.NoDiscard`.
- **StubResolver.StubResolver** · [`export const lookup = func(name: string, qtype: int) -> Result<Answer>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L256)
  Looks up records of `qtype` for `name`: the hosts table for the name as given (A and AAAA), then each search-list candidate. Tagged `.NoDiscard`.
- **StubResolver.StubResolver** · [`export const resolve = func(host: string) -> Result<List<ips.IpAddr>>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L294)
  The addresses of `host`: an address literal as itself; else the hosts table; else A and AAAA lookups (A first). Err (Io NotFound) when there are none. Tagged `.NoDiscard`.
- **StubResolver.StubResolver** · [`export const lookup_name = func(name: names.DnsName, qtype: int) -> Result<Answer>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L324)
  Looks up one absolute name (no search list): hosts, cache, then the network with CNAME chasing. Tagged `.NoDiscard`.
- **StubResolver.StubResolver** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L350)
  Text such as "StubResolver(2 servers, 1 routes)".
- **StubResolver** · [`export let upstreams_for = func(settings: resolv_confs.ResolvConf) -> List<Upstream>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L528)
  One `Upstream` per name server of `settings` (`effective_nameservers`, port 53): UDP first, TCP for truncated answers, each waiting `timeout_seconds`. The UDP half needs the `neura.net.udp.*` services. Tagged `.NoDiscard`.
- **StubResolver** · [`export let from_config = func(settings: resolv_confs.ResolvConf, host_file: hosts_files.HostsFile, store: caches.DnsCache, random: RandomSource) -> StubResolver`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L540)
  A resolver whose servers come from `settings` through `upstreams_for`. Tagged `.NoDiscard`.
- **StubResolver** · [`export let check_match = func(query: messages.Message, response: messages.Message) -> Result<int>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/stub-resolver.nra#L547)
  Checks that a response answers a query: QR set, the same ID and the same single question. Err (Custom `dns.mismatch`) otherwise. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
