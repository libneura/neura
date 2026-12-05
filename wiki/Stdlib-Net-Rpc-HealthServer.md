# `Std.Net.Rpc.HealthServer`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Rpc.HealthServer`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Rpc.HealthServer`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **HealthServer** · [`export let HealthRegistry = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L139)
  Serving statuses by service name, with subscribers, shared by tasks. Tagged `#Final`, `#Synchronized`.
- **HealthServer.HealthRegistry** · [`export let init = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L143)
  A registry with only the server entry `""` set to SERVING.
- **HealthServer.HealthRegistry** · [`export let set_status = func(service: string, value: health.ServingStatus)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L148)
  Sets the status of `service` (registering it) and sends a change to its subscribers.
- **HealthServer.HealthRegistry** · [`export let clear_status = func(service: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L153)
  Unregisters `service`; its subscribers get SERVICE_UNKNOWN.
- **HealthServer.HealthRegistry** · [`export let shutdown = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L158)
  Marks every registered service NOT_SERVING, as a server does when it shuts down.
- **HealthServer.HealthRegistry** · [`export let check = func(service: string) -> Result<health.ServingStatus>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L164)
  The status of a registered `service`, or a NOT_FOUND status error. Tagged `#NoDiscard`.
- **HealthServer.HealthRegistry** · [`export let subscribe = func(service: string, to: channels.Sender<health.ServingStatus>) -> int`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L175)
  Sends the current status of `service` to `to` at once (SERVICE_UNKNOWN when not registered), then every change; returns the subscriber id.
- **HealthServer.HealthRegistry** · [`export let unsubscribe = func(id: int) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L179)
  Removes a subscriber; returns whether it existed.
- **HealthServer.HealthRegistry** · [`export let.override to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L183)
  The number of registered names.
- **HealthServer** · [`export let register = func(registry: HealthRegistry, server: grpc.GrpcServer)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/net/rpc/health-server.nra#L189)
  Installs `Check` over `registry` on `server`, and `Watch`, which answers UNIMPLEMENTED with `Health.WatchUnavailable`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under `Std.Net.Rpc`, together with the module's source comments. This module was added in 0.3.1 so that the connection tasks of `Std.Net.Rpc.GrpcServer` can share one health registry, while `Std.Net.Rpc.Health` stays usable beside native bindings. The source and the [language status](Status) identify shipped behavior.
