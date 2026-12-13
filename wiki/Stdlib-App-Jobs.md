# `Std.App.Jobs`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Enqueue a background job in the transaction that records the change it depends on.

Import this module as `Std.App.Jobs`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra) defines the shipped declarations.

## API and shared contracts

- [Exported declarations for `Std.App.Jobs`](#exported-declarations)
- [Detailed contracts](#detailed-contracts)
- [Jobs and streamed uploads](Sql#jobs-and-streamed-uploads)
- [SQL transactions](Stdlib-Data-Sql)
- [Example worker](https://github.com/libneura/neura/blob/main/examples/server/jobs-storage/worker.nra)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Jobs** · [`export const Job = record (id: string, kind: string, payload: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra#L11)
  A caller-assigned unique ID, a handler name and its text payload.
- **Jobs** · [`export const enqueue = func(transaction: sql.Transaction, job: Job) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra#L15)
  Adds a job to an open transaction. Duplicate pending IDs fail the insert. Tagged `.NoDiscard`.
- **Jobs** · [`export const run_next = func(pool: sql.Pool, perform: func(sql.Transaction, Job) -> Result<Unit>) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra#L28)
  Claims a committed job in ID order and runs the handler in the same transaction as its removal. Ok(false) means no job was claimed. An error rolls back both removal and handler SQL. The handler must leave the transaction open so this function can commit or roll back. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

- Supply a unique pending job ID and install the [queue schema](https://github.com/libneura/neura/blob/main/examples/server/jobs-storage/migrations/0001_jobs_storage.sql). A rollback discards the enqueue along with the other changes.
- A consumer calls `run_next` to claim one committed job in ID order. The handler receives an open transaction and must leave it open. Success commits its SQL changes and the removal of the job together.
- A failed handler leaves the job available for retry. Give external effects their own idempotency key because they can survive a rollback. `Ok(false)` means the consumer claimed no job.
