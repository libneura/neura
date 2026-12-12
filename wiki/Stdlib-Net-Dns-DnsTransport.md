# `Std.Net.Dns.DnsTransport`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Dns.DnsTransport`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Dns.DnsTransport`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **DnsTransport** · [`export let DnsTransport = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L21)
  Sends a query and returns the response.
- **DnsTransport** · [`export const MemoryTransport = class implements DnsTransport`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L40)
  An authoritative in-memory server over a list of records, for tests. For a question it answers the records whose owner and type match; otherwise a CNAME at the owner (without following it, so the resolver's chasing is exercised); otherwise NODATA when the owner has other records and NXDOMAIN when it has none, each with the zone SOA (if set) in the authority section. Every response passes through `Message.encode` and `decode`. As a datagram transport it truncates (TC set, sections emptied) a response longer than 512 bytes, or the query's EDNS payload size. It can be told to fail the next exchanges with TimedOut, to answer with a wrong ID, or to answer with a fixed RCODE. Tagged `.NotThreadSafe`.
- **DnsTransport.MemoryTransport** · [`export last label: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L46)
  The name used in `to_string`.
- **DnsTransport.MemoryTransport** · [`export last received: List<messages.Message> = new`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L50)
  The queries received, in order.
- **DnsTransport.MemoryTransport** · [`export let fail_next: int = 0`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L52)
  Exchanges still to fail with TimedOut.
- **DnsTransport.MemoryTransport** · [`export let wrong_id_next: int = 0`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L54)
  Exchanges still to answer with the query's ID plus one.
- **DnsTransport.MemoryTransport** · [`export let forced_rcode: int = -1`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L56)
  An RCODE to answer every query with instead of the zone data; -1 for none.
- **DnsTransport.MemoryTransport** · [`export const init = func(name: string, is_stream_transport: bool)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L59)
  A transport named `name`; a stream when `is_stream_transport` is true.
- **DnsTransport.MemoryTransport** · [`export const add = func(resource_record: messages.ResourceRecord)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L65)
  Adds a record to the zone.
- **DnsTransport.MemoryTransport** · [`export const set_soa = func(resource_record: messages.ResourceRecord)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L70)
  Sets the SOA record for negative answers (it must hold SOA data).
- **DnsTransport.MemoryTransport** · [`export const query_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L76)
  The number of queries received. Tagged `.NoDiscard`.
- **DnsTransport.MemoryTransport** · [`export const is_stream = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L79)
  Whether this behaves as a stream.
- **DnsTransport.MemoryTransport** · [`export const exchange = func(query: messages.Message) -> Result<messages.Message>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L82)
  Answers from the zone.
- **DnsTransport.MemoryTransport** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L121)
  Text such as "MemoryTransport(primary, 3 records)".
- **DnsTransport** · [`export const WaitsWithoutClock: int = 32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L160)
  The most waits an exchange may make when the clock capability is denied: each then gets the whole limit, so an exchange waits at most this many times the limit. Since 0.3.1.
- **DnsTransport** · [`export const ExchangeDeadline = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L168)
  One time limit for a whole exchange, shared by its connect, writes, and every datagram or read it waits for: each wait gets only the time that remains, and when none remains the exchange fails with Io TimedOut, however many datagrams or bytes a peer keeps sending. The limit is measured on the clock's monotonic reading. When that reading fails (the clock capability is denied) each wait gets the whole limit and the exchange may wait at most `WaitsWithoutClock` times. A zero limit means no limit. Tagged `.NotThreadSafe`. Since 0.3.1.
- **DnsTransport.ExchangeDeadline** · [`export const init = func(budget: durations.Duration, time: Clock)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L181)
  A deadline `budget` after now on `time`.
- **DnsTransport.ExchangeDeadline** · [`export const next_wait = func(what: string) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L197)
  The nanoseconds the next wait may take (zero: no limit), or Io TimedOut when the exchange has none left. `what` names the exchange in the error. Tagged `.NoDiscard`.
- **DnsTransport.ExchangeDeadline** · [`export const next_wait_duration = func(what: string) -> Result<durations.Duration>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/dns/dns-transport.nra#L217)
  `next_wait` as a Duration. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
