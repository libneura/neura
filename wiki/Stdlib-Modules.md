# `Std.Modules`

[Standard library index](Stdlib) · [Module interfaces](Module-Interfaces#injection) · [Language status](Status)

Import `Std.Modules` to obtain a certified module handle or run a separately built provider in an isolated session. The [module source](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra) declares the operations and their result types.

Both operations require an [operator pin](Module-Interfaces#trusting-an-archive) for the complete archive. Without a matching pin they return error 14.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Modules** · [`export const Injection = enum<T> (Ok(T), Error(uint32))`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L26)
  A certified module handle or the unsigned host error code.
- **Modules** · [`export let inject = func<T>(archive: List<uint8>, max_steps: int64) -> Injection<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L30)
  Verify a finite provider against an injectable contract and a positive step limit. Supply the handle type as the argument T, as in inject<module<Switch>>(archive, 1000).
- **Modules** · [`export const OpenOutcome = enum (Ok(Session), Error(uint32))`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L42)
  A running provider or an unsigned host error code.
- **Modules** · [`export const CallOutcome = enum (Ok(string), Error(uint32))`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L44)
  The operation's text result or the unsigned host error code.
- **Modules** · [`export const CloseOutcome = enum (Ok, Error(uint32))`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L46)
  Successful release or the unsigned host error code.
- **Modules** · [`export const Session = class`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L50)
  State of one isolated provider. Obtain it with open and release it with close. Tagged `.NotThreadSafe`.
- **Modules.Session** · [`export const call = func(operation: string, arguments: List<string>) -> CallOutcome`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L59)
  Invoke an operation. A trap or exhausted budget ends the session.
- **Modules.Session** · [`export const close = func() -> CloseOutcome`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L63)
  End this session. Subsequent calls return error 1.
- **Modules** · [`export let open = func(archive: List<uint8>, contract: string, grants: List<string>, max_steps: int64, max_cells: int64) -> OpenOutcome`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L68)
  Validate a provider against the contract's ContractDigest, then initialize it in a fresh NVM. The grants must include every capability the contract declares and the outer host must permit them.
- **Modules** · [`export let call = func(session: Session, operation: string, arguments: List<string>) -> CallOutcome`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L75)
  Invoke a named operation with text or scalar arguments.
- **Modules** · [`export let close = func(session: Session) -> CloseOutcome`](https://github.com/libneura/neura/blob/main/stdlib/std/modules.nra#L79)
  Release the session and its resources.
<!-- END SOURCE API -->

## Detailed contracts

Use `inject<module<Toggle>>(bytes, 100)` for a finite provider. The runner checks the step bound, circuit results and contract laws before returning `Injection.Ok(handle)`. See [Direct certified injection](Module-Interfaces#direct-certified-injection).

Pass the archive bytes, the contract's `ContractDigest`, the granted capability names and positive step and cell limits to `open`. Call an operation by name with copied text arguments. Call `close` when done. A provider trap or an exhausted limit retires that session. See [Injection](Module-Interfaces#injection) for the error codes and a complete example.
