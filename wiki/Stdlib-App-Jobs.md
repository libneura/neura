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

- **Jobs** · [`export const Job = record (id: string, kind: string, payload: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra#L14)
  A caller-assigned unique ID, a handler name and its text payload.
- **Jobs** · [`export const Outcome = enum (Empty, Done, Retrying(string), Failed(string))`](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra#L18)
  What one run_next call did. Retrying and Failed carry the handler's error message, which is also stored with the job.
- **Jobs** · [`export const DefaultMaxAttempts: int32 = 5`](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra#L21)
  The attempts a job gets before run_next moves it to neura_failed_jobs: run_next's default.
- **Jobs** · [`export const DefaultBackoffSeconds: int64 = 30`](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra#L25)
  Seconds a failed job waits after its first failed attempt; the wait grows by this much with each further failed attempt: run_next's default.
- **Jobs** · [`export const enqueue = func(transaction: sql.Transaction, job: Job) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra#L32)
  Adds a job to an open transaction, due at once. Duplicate pending IDs fail the insert. Tagged `.NoDiscard`.
- **Jobs** · [`export const run_next = func(pool: sql.Pool, perform: func(sql.Transaction, Job) -> Result<Unit>, max_attempts: int32 = 5, backoff_seconds: int64 = 30) -> Result<Outcome>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/jobs.nra#L51)
  Claims the due job with the lowest ID and runs the handler in the same transaction as its removal. Empty means no job is due; a job that is waiting for its retry is skipped. Done means the handler's SQL and the removal committed together. When the handler or that commit fails, both roll back and a second, separate transaction records the attempt and the error message: the job is due again after backoff_seconds times the number of failed attempts (Retrying), or, at max_attempts, moves to neura_failed_jobs with its last error (Failed). An Err result means the queue itself could not be read or updated; nothing is recorded then. The handler must leave the transaction open so this function can commit or roll back. On PostgreSQL the claim locks the row with FOR UPDATE SKIP LOCKED, so consumers take different jobs; SQLite serializes them on its write lock. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

- Supply a unique pending job ID and install the [queue schema](https://github.com/libneura/neura/blob/main/examples/server/jobs-storage/migrations/0001_jobs_storage.sql). A rollback discards the enqueue along with the other changes.
- A consumer calls `run_next` to claim the due job with the lowest ID. The handler receives an open transaction and must leave it open. Success commits its SQL changes and the removal of the job together (`Outcome.Done`); `Outcome.Empty` means no job is due.
- A failed handler, or a failed commit of its work, rolls back, and a separate transaction records the attempt and the error in the job's row. The job is due again after `backoff_seconds` times its failed attempts (`Outcome.Retrying`), and skipped until then, so it does not block later jobs. After `max_attempts` it moves to `neura_failed_jobs` with its last error (`Outcome.Failed`). The defaults are 5 attempts and 30 seconds.
- `run_next` returns an error only when the queue itself cannot be read or updated. On PostgreSQL the claim uses `FOR UPDATE SKIP LOCKED`, so consumers take different jobs.
- Give external effects their own idempotency key because they can survive a rollback.
