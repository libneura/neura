# `Std.App.Uploads`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Store an incoming request body in SQL and stream it back by key.

Import this module as `Std.App.Uploads`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/app/uploads.nra) defines the shipped declarations.

## API and shared contracts

- [Exported declarations for `Std.App.Uploads`](#exported-declarations)
- [Detailed contracts](#detailed-contracts)
- [Jobs and streamed uploads](Sql#jobs-and-streamed-uploads)
- [Request and response streams](Stdlib-App)
- [Example server](https://github.com/libneura/neura/blob/main/examples/server/jobs-storage/server/main.nra)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Uploads** · [`export const store = func(pool: sql.Pool, key: string, body: app.BodyReader, limit: int64) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/uploads.nra#L20)
  Saves a request body in chunks and returns its size. Holds no transaction while it waits for the client: the chunks commit one at a time under a staged metadata row of their own, which download ignores, and one short transaction then publishes them under the key. A key that is already published fails with ConstraintViolation before the body is read; of two uploads of one key at once, the second to finish fails with ConstraintViolation. A read error, a size violation (uploads.too_large) or a failed publication deletes the staged rows. When the request ends before that cleanup runs, as when the host stops the worker of a client that disconnected, the staged rows stay until reclaim removes them; they never hold the key. Empty bodies are a metadata row with size zero. Tagged `.NoDiscard`.
- **Uploads** · [`export const store_with = func(pool: sql.Pool, key: string, body: app.BodyReader, limit: int64, publish: func(sql.Transaction, int64) -> Result<Unit>) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/uploads.nra#L29)
  Like store, and runs publish in the short transaction that publishes the upload, with its size: SQL that publish writes, such as an enqueued job, commits together with the upload or not at all. An error from publish deletes the staged upload and is returned. Tagged `.NoDiscard`.
- **Uploads** · [`export const store_in = func(transaction: sql.Transaction, key: string, body: app.BodyReader, limit: int64) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/uploads.nra#L61)
  Streams the upload into an existing transaction. Propagate any error to roll the transaction back, including metadata or jobs written alongside the upload. Warning: the transaction stays open while the client sends the body, and on SQLite every transaction holds the database's write lock, so a slow client blocks all other writers until the upload ends or the request's deadline passes. Prefer store or store_with, which hold no transaction while they read. Tagged `.NoDiscard`.
- **Uploads** · [`export const reclaim = func(pool: sql.Pool, older_than_seconds: int64) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/uploads.nra#L90)
  Deletes staged uploads that store or store_with began at least older_than_seconds ago and never published or deleted, with their chunks, and returns how many it deleted. It also deletes staged chunks whose staged row is gone, which a schema without the chunks' foreign key keeps when an upload's worker stops after its row was reclaimed. Run it from a periodic job with an age well above the server's request deadline: a younger staged upload may still be in progress, and one reclaimed while in progress fails with uploads.reclaimed at its next chunk or at publication. Tagged `.NoDiscard`.
- **Uploads** · [`export const download = func(pool: sql.Pool, key: string) -> Result<app.Response>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/uploads.nra#L111)
  Returns a streamed binary response, or a SQL NotFound error for a missing or still staged upload. Reads one chunk at a time and waits for the writer before reading the next chunk. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

- Install the [storage schema](https://github.com/libneura/neura/blob/main/examples/server/jobs-storage/migrations/0001_jobs_storage.sql) and authorize access to the key before each read or write. Keys identify immutable uploads. Empty bodies are valid.
- `store` reads chunks of up to 16 KiB and holds no transaction while the client sends: each chunk commits on its own under a staged row with an ID of its own, and one short transaction publishes the upload under the key. A published duplicate key fails with `ConstraintViolation` before the body is read. A read error, exceeding the byte limit or a failed publication deletes the staged rows.
- Use `store_with` to [enqueue a job](Stdlib-App-Jobs) or write other SQL in the transaction that publishes the upload, so both commit together or not at all.
- Staged rows left by a request that ended before its cleanup, such as one whose client disconnected and whose worker the host stopped, never hold the key. `reclaim(pool, older_than_seconds)` deletes them; choose an age well above the request deadline.
- `store_in` writes into the caller's transaction, which stays open while the client sends the body. On SQLite that transaction holds the database's write lock, so a slow client blocks every other writer until the upload ends or the deadline passes. Prefer `store` or `store_with`.
- `download` waits for the response writer before reading the next chunk. An unknown or still staged key returns a SQL `NotFound` error.
