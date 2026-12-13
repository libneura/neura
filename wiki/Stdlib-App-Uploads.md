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

- **Uploads** · [`export const store = func(pool: sql.Pool, key: string, body: app.BodyReader, limit: int64) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/uploads.nra#L13)
  Saves a request body in chunks and returns its size. A duplicate key, a read error or a size violation rolls back the upload. Empty bodies are represented by a metadata row with size zero. Tagged `.NoDiscard`.
- **Uploads** · [`export const store_in = func(transaction: sql.Transaction, key: string, body: app.BodyReader, limit: int64) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/uploads.nra#L21)
  Streams the upload into an existing transaction. Propagate any error to roll the transaction back, including metadata or jobs written alongside the upload. Tagged `.NoDiscard`.
- **Uploads** · [`export const download = func(pool: sql.Pool, key: string) -> Result<app.Response>`](https://github.com/libneura/neura/blob/main/stdlib/std/app/uploads.nra#L46)
  Returns a streamed binary response or a SQL NotFound error. Reads one chunk at a time and waits for the writer before reading the next chunk. Tagged `.NoDiscard`.
<!-- END SOURCE API -->

## Detailed contracts

- Install the [storage schema](https://github.com/libneura/neura/blob/main/examples/server/jobs-storage/migrations/0001_jobs_storage.sql) and authorize access to the key before each read or write. Keys identify immutable uploads. Empty bodies are valid.
- `store` reads chunks of up to 16 KiB. A duplicate key, a read error or exceeding the byte limit rolls back the upload. The transaction holds a connection while the client sends the body.
- Use `store_in` to write the upload and [enqueue a job](Stdlib-App-Jobs) in one transaction. Propagate errors so the caller can roll back both changes.
- `download` waits for the response writer before reading the next chunk. An unknown key returns a SQL `NotFound` error.
