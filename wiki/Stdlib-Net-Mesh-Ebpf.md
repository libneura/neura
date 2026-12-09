# `Std.Net.Mesh.Ebpf`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Mesh.Ebpf`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Mesh.Ebpf`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Ebpf** · [`export const MaxNameLength: int = 15`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L29)
  The longest program or map name in bytes (the kernel's 16-byte name with its NUL).
- **Ebpf** · [`export const InstructionBytes: int = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L31)
  The size of one eBPF instruction in bytes.
- **Ebpf** · [`export const MaxInstructions: int = 1000000`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L33)
  The most instructions a privileged loader accepts.
- **Ebpf** · [`export let AttachPoint = enum (  SockOps,  SkMsg,  SkLookup )`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L36)
  Where a socket program runs.
- **Ebpf** · [`export let MapKind = enum (  SockMap,  SockHash )`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L46)
  The kind of socket redirect map.
- **Ebpf** · [`export let EbpfProgram = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L55)
  An eBPF socket program: a name, an attach point, its license, and its bytecode. Tagged `.Final`.
- **Ebpf.EbpfProgram** · [`export last name: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L57)
  The program name.
- **Ebpf.EbpfProgram** · [`export last attach_point: AttachPoint`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L59)
  Where it attaches.
- **Ebpf.EbpfProgram** · [`export last license: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L61)
  The license string the kernel checks for GPL-only helpers.
- **Ebpf.EbpfProgram** · [`export last instructions: uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L63)
  The bytecode, 8 bytes per instruction, in the target's byte order.
- **Ebpf.EbpfProgram** · [`export let init = func(program_name: string, point: AttachPoint, program_license: string, code: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L66)
  A program (the bytecode is copied). Use `validate` before loading.
- **Ebpf.EbpfProgram** · [`export let instruction_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L78)
  The number of instructions. Tagged `.NoDiscard`.
- **Ebpf.EbpfProgram** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L81)
  Equal when the name, attach point, license and bytecode are.
- **Ebpf.EbpfProgram** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L98)
  Combines the name and the bytecode.
- **Ebpf.EbpfProgram** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L107)
  Text such as "EbpfProgram(redirect, SkMsg, 12 instructions)".
- **Ebpf** · [`export let RedirectMap = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L113)
  A socket redirect map description. Tagged `.Final`, `.Immutable`.
- **Ebpf.RedirectMap** · [`export last name: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L115)
  The map name.
- **Ebpf.RedirectMap** · [`export last kind: MapKind`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L117)
  The map kind.
- **Ebpf.RedirectMap** · [`export last key_size: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L119)
  The key size in bytes (4 for a SockMap).
- **Ebpf.RedirectMap** · [`export last max_entries: int`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L121)
  The most entries.
- **Ebpf.RedirectMap** · [`export let init = func(map_name: string, map_kind: MapKind, key_bytes: int, capacity: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L124)
  A map description. Use `validate_map` before creating it.
- **Ebpf.RedirectMap** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L132)
  Equal when every field is.
- **Ebpf.RedirectMap** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L141)
  Combines the fields.
- **Ebpf.RedirectMap** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L144)
  Text such as "RedirectMap(socks, SockHash, key 12 bytes, 1024 entries)".
- **Ebpf** · [`export let LoadedProgram = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L150)
  A program loaded into the kernel, by its host handle. Tagged `.Final`, `.Immutable`.
- **Ebpf.LoadedProgram** · [`export last handle: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L152)
  The host's handle (a file descriptor on Linux).
- **Ebpf.LoadedProgram** · [`export last attach_point: AttachPoint`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L154)
  The program's attach point.
- **Ebpf.LoadedProgram** · [`export let init = func(host_handle: int64, point: AttachPoint)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L157)
  Wraps a host handle.
- **Ebpf.LoadedProgram** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L163)
  Equal when the handles are.
- **Ebpf.LoadedProgram** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L171)
  The low bits of the handle.
- **Ebpf.LoadedProgram** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L174)
  Text such as "LoadedProgram(7, SkMsg)".
- **Ebpf** · [`export let LoadedMap = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L180)
  A redirect map created in the kernel, by its host handle. Tagged `.Final`, `.Immutable`.
- **Ebpf.LoadedMap** · [`export last handle: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L182)
  The host's handle.
- **Ebpf.LoadedMap** · [`export last map: RedirectMap`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L184)
  The map description.
- **Ebpf.LoadedMap** · [`export let init = func(host_handle: int64, description: RedirectMap)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L187)
  Wraps a host handle.
- **Ebpf.LoadedMap** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L193)
  Equal when the handles are.
- **Ebpf.LoadedMap** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L201)
  The low bits of the handle.
- **Ebpf.LoadedMap** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L204)
  Text such as "LoadedMap(8, socks)".
- **Ebpf** · [`export let validate = func(program: EbpfProgram) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L210)
  Checks a program: a name of 1 to 15 bytes of letters, digits, `_` and `.`; a non-empty license without NUL; 1 to 1000000 whole 8-byte instructions. Tagged `.NoDiscard`.
- **Ebpf** · [`export let validate_map = func(map: RedirectMap) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L225)
  Checks a map: a valid name, at least one entry, and a key of 4 bytes for a SockMap or 1 to 512 bytes for a SockHash. Tagged `.NoDiscard`.
- **Ebpf** · [`export let load = func(program: EbpfProgram) -> Result<LoadedProgram>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L241)
  Validates and loads `program` (`neura.net.ebpf.prog_load`). A program the verifier rejects fails with InvalidInput whose message holds the verifier log. Tagged `.NoDiscard`.
- **Ebpf** · [`export let create_map = func(map: RedirectMap) -> Result<LoadedMap>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L252)
  Validates and creates `map` (`neura.net.ebpf.map_create`). Tagged `.NoDiscard`.
- **Ebpf** · [`export let attach_cgroup = func(program: LoadedProgram, cgroup_path: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L269)
  Attaches a SockOps program to the cgroup at `cgroup_path` (cgroup v2). Needs the host's eBPF service and the file capability for the path (`CapabilityDenied` outside an `--allow-fs` prefix); a path that is not a cgroup v2 directory is `InvalidInput`, a cgroup the program is attached to already `AlreadyExists`, and a program holds at most 64 attachments. Tagged `.NoDiscard`.
- **Ebpf** · [`export let attach_map = func(program: LoadedProgram, map: LoadedMap) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L278)
  Attaches an SkMsg program to a redirect map. Needs the host's eBPF service; a map the program is attached to already is `AlreadyExists`. Tagged `.NoDiscard`.
- **Ebpf** · [`export let attach_netns = func(program: LoadedProgram, netns_path: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L287)
  Attaches an SkLookup program to the network namespace at `netns_path` (such as "/proc/self/ns/net"). Needs the host's eBPF service and the file capability for the path, as `attach_cgroup` does; a path that is not a namespace file is `InvalidInput`. Tagged `.NoDiscard`.
- **Ebpf** · [`export let map_update = func(map: LoadedMap, key: uint8[list], socket_handle: int64) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L299)
  Stores the socket whose host ID is `socket_handle` under `key` in a redirect map (`neura.net.ebpf.map_update`). The key must have the map's key size, and the ID must name a TCP stream of this run that `TcpSocket.connect` or `TcpServer.accept` opened; any other number fails with InvalidInput. The library does not hand a program a socket's ID: `map_update_socket` is the form for a socket. Tagged `.NoDiscard`.
- **Ebpf** · [`export let map_update_socket = func(map: LoadedMap, key: uint8[list], socket: tcp.TcpSocket) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L309)
  Stores a connected TCP socket under `key` in a redirect map, as `map_update`. Tagged `.NoDiscard`. Since 0.3.1.
- **Ebpf** · [`export let detach = func(program: LoadedProgram) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L315)
  Detaches everything the program attached and unloads it (`neura.net.ebpf.close`). A program closed already, or a handle that is not a program's, fails with InvalidInput. Tagged `.NoDiscard`.
- **Ebpf** · [`export let close_map = func(map: LoadedMap) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L322)
  Closes a map (`neura.net.ebpf.map_close`). While a program is attached to the map it fails with the Other error "ebpf: a program is attached to the map" and closes nothing: `detach` the program first. A map closed already, or a handle that is not a map's, fails with InvalidInput. Tagged `.NoDiscard`. Since 0.3.1.
- **Ebpf** · [`export let is_valid_name = func(name: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/net/mesh/ebpf.nra#L331)
  Whether `name` is 1 to 15 bytes of letters, digits, `_` and `.`. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

The contract of this module is [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) of the standard library specification, under its package, together with the module's source comments. This module was added in 0.3.0 and is proposed: it was implemented by autonomous agents and awaits the owner's confirmation. A member marked `@stub` in the source traps as unsupported in 0.3.0. The design note [`docs/design/Net030.md`](https://github.com/libneura/neura/blob/main/docs/design/Net030.md) in the repository records how each item of the networking specification is provided, the tests, and the host service each stub needs. The source and the [language status](Status) identify shipped behavior.
