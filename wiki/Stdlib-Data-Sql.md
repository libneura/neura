# `Std.Data.Sql`

[Standard library index](Stdlib) · [Shared contracts and implementation decisions](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Data.Sql`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Data.Sql`](#exported-declarations)
- [SQL](Sql): pools, configuration, values, errors, deadlines, leases and migrations
- [Server host](Server-Host)

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Sql** · [`export const ErrorKind = enum ( NotFound, InvalidInput, PermissionDenied, ConnectionFailed, ConnectionLost, TimedOut, Unsupported, CapabilityDenied, Cancelled, TooLarge, Busy, OutcomeUnknown, PoolExhausted, ConstraintViolation, Serialization, Other )`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L120)
  What went wrong. Host codes map as docs/runtime/Sql.md lists. The library adds NotFound (no row for `query_one`, no such column) and InvalidInput (a closed connection, transaction or cursor, a NULL or a value that does not convert). Since 0.3.0.
- **Sql** · [`export const SqlError = class:errors.ErrorDetail`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L129)
  A failed SQL operation: its kind, what was attempted, and the database's detail (a constraint, column or type name, or its message; never row data). Since 0.3.0.
- **Sql.SqlError** · [`export last kind: ErrorKind`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L131)
  The kind of failure.
- **Sql.SqlError** · [`export last action: string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L133)
  What the library was doing, such as "execute".
- **Sql.SqlError** · [`export last detail: string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L135)
  The database's or the host's detail; may be empty.
- **Sql.SqlError** · [`export const init = func(error_kind: ErrorKind, action_text: string, detail_text: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L140)
  Builds an error; the library makes these.
- **Sql.SqlError** · [`export override const code = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L160)
  "sql." and the kind in lower case with underscores, such as sql.constraint_violation. Tagged `.Pure`.
- **Sql.SqlError** · [`export override const message = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L165)
  The kind, the action and the detail, such as "ConstraintViolation: execute: UNIQUE constraint failed: parts.code". Tagged `.Pure`.
- **Sql.SqlError** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L174)
  Equal when kind, action, detail and the statement of a batch are. Tagged `.Pure`.
- **Sql.SqlError** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L183)
  Combines the hashes of the kind, action and detail. Tagged `.Pure`.
- **Sql.SqlError** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L188)
  The message. Tagged `.Pure`.
- **Sql** · [`export let kind_of = func(problem: errors.Error) -> ErrorKind?`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L193)
  The ErrorKind of an SQL error, looking through Context errors; None for any other error. Tagged `.NoDiscard`.
- **Sql** · [`export let failed_statement = func(problem: errors.Error) -> int?`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L205)
  The index, from 0, of the statement of a `Batch` that failed; None when the error is not one of a statement: nothing ran, no answer came, the transaction did not begin, its commit failed, or its outcome is unknown. Tagged `.NoDiscard`. Since 0.3.1.
- **Sql** · [`export const ValueKind = enum (Null, Bool, Int, Float, Text, Bytes)`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L305)
  The SQL types a value can have. Since 0.3.0.
- **Sql** · [`export const Value = class`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L311)
  One SQL value: NULL, a Boolean, a 64-bit integer, a 64-bit float, UTF-8 text or bytes. Values are immutable; build them with `null_value`, `bool_value`, `int_value`, `float_value`, `text_value` and `bytes_value`. Since 0.3.0.
- **Sql.Value** · [`export last kind: ValueKind`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L313)
  The type of the value.
- **Sql.Value** · [`export const init = func(value_kind: ValueKind, integer_value: int64, real_value: float64, text: string, data: List<uint8>)`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L324)
  Builds a value from its parts; use the constructor functions of Std.Data.Sql.
- **Sql.Value** · [`export const is_null = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L339)
  Whether the value is NULL. Tagged `.Pure`.
- **Sql.Value** · [`export const as_bool = func -> bool?`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L343)
  The Bool payload, or None for another kind. Tagged `.NoDiscard`.
- **Sql.Value** · [`export const as_int64 = func -> int64?`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L348)
  The Int payload, or None for another kind. Tagged `.NoDiscard`.
- **Sql.Value** · [`export const as_float64 = func -> float64?`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L353)
  The Float payload, or None for another kind. Tagged `.NoDiscard`.
- **Sql.Value** · [`export const as_text = func -> string?`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L358)
  The Text payload, or None for another kind. Tagged `.NoDiscard`.
- **Sql.Value** · [`export const as_bytes = func -> List<uint8>?`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L363)
  A copy of the Bytes payload, or None for another kind. Tagged `.NoDiscard`.
- **Sql.Value** · [`export const byte_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L376)
  The number of payload bytes of Bytes; 0 otherwise. Tagged `.Pure`.
- **Sql.Value** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L394)
  Equal kinds and payloads; Floats compare by their bits, so NaN equals NaN. Tagged `.Pure`.
- **Sql.Value** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L414)
  Combines the kind and the payload. Tagged `.Pure`.
- **Sql.Value** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L427)
  NULL, true or false, the number, the text in single quotes with quotes doubled, or the bytes as X'..' hexadecimal. Tagged `.Pure`.
- **Sql** · [`export let null_value = func -> Value`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L439)
  NULL. Tagged `.NoDiscard`.
- **Sql** · [`export let bool_value = func(value: bool) -> Value`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L443)
  A Boolean. Tagged `.NoDiscard`.
- **Sql** · [`export let int_value = func(value: int64) -> Value`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L447)
  A 64-bit integer. Tagged `.NoDiscard`.
- **Sql** · [`export let float_value = func(value: float64) -> Value`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L451)
  A 64-bit float. Tagged `.NoDiscard`.
- **Sql** · [`export let text_value = func(value: string) -> Value`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L455)
  UTF-8 text. Tagged `.NoDiscard`.
- **Sql** · [`export let bytes_value = func(value: List<uint8>) -> Value`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L459)
  Bytes, copied. Tagged `.NoDiscard`.
- **Sql** · [`export const Columns = class`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L623)
  The column names of a result, shared by its rows. Since 0.3.0.
- **Sql.Columns** · [`export last names: List<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L625)
  The names in result order.
- **Sql.Columns** · [`export const init = func(list: List<string>)`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L628)
  Wraps the host's list.
- **Sql.Columns** · [`export const index_of = func(name: string) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L635)
  The index of `name`: an exact match first, then one that differs only in ASCII case; -1 when there is none. Tagged `.Pure`.
- **Sql.Columns** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L652)
  Equal names in the same order. Tagged `.Pure`.
- **Sql.Columns** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L669)
  Combines the names' hashes. Tagged `.Pure`.
- **Sql.Columns** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L679)
  The names separated by commas. Tagged `.Pure`.
- **Sql** · [`export const Row = class`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L706)
  One immutable result row. The typed accessors return Err for a missing column, a NULL in a required read, and a value that does not convert exactly; the `optional_` forms answer None for NULL. No integer is narrowed and no float rounded silently. Since 0.3.0.
- **Sql.Row** · [`export const init = func(names: Columns, values: List<Value>)`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L713)
  Builds a row; results make these.
- **Sql.Row** · [`export const column_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L720)
  The number of columns. Tagged `.Pure`.
- **Sql.Row** · [`export const column_name = func(index: int) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L724)
  The name of column `index`, from 0. Tagged `.Pure`.
- **Sql.Row** · [`export const at = func(index: int) -> Value`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L728)
  The value of column `index`, from 0. Tagged `.Pure`.
- **Sql.Row** · [`export const value = func(name: string) -> Result<Value>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L732)
  The value of the named column. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const int64 = func(name: string) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L742)
  The named column as an int64: an Int. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const optional_int64 = func(name: string) -> Result<int64?>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L746)
  The named column as an int64, None for NULL. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const int32 = func(name: string) -> Result<int32>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L759)
  The named column as an int32: an Int within the int32 range. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const optional_int32 = func(name: string) -> Result<int32?>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L763)
  The named column as an int32, None for NULL. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const bool = func(name: string) -> Result<bool>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L778)
  The named column as a Boolean: a Bool, or an Int 0 or 1 (SQLite stores Booleans so). Tagged `.NoDiscard`.
- **Sql.Row** · [`export const optional_bool = func(name: string) -> Result<bool?>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L782)
  The named column as a Boolean, None for NULL. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const float64 = func(name: string) -> Result<float64>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L798)
  The named column as a float64: a Float, or an Int that a float64 holds exactly. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const optional_float64 = func(name: string) -> Result<float64?>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L803)
  The named column as a float64, None for NULL. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const text = func(name: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L819)
  The named column as text: a Text. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const optional_text = func(name: string) -> Result<string?>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L823)
  The named column as text, None for NULL. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const bytes = func(name: string) -> Result<List<uint8>>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L836)
  The named column as bytes: a Bytes, copied. Tagged `.NoDiscard`.
- **Sql.Row** · [`export const optional_bytes = func(name: string) -> Result<List<uint8>?>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L841)
  The named column as bytes, None for NULL. Tagged `.NoDiscard`.
- **Sql.Row** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L854)
  Equal column names and values. Tagged `.Pure`.
- **Sql.Row** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L871)
  Combines the names and values. Tagged `.Pure`.
- **Sql.Row** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L881)
  The columns and values, such as "Row(id=7, name='bolt')". Tagged `.Pure`.
- **Sql** · [`export const Batch = class`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L953)
  Statements to run in order in one call, with their parameters. On PostgreSQL they travel in one round trip. Tagged `.NotThreadSafe`. Since 0.3.1.
- **Sql.Batch** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L962)
  An empty batch.
- **Sql.Batch** · [`export const add = func(text: string, values: ...) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L970)
  Adds a statement. Nothing runs before `Transaction.execute_batch` or `commit_batch`. Tagged `.NoDiscard`.
- **Sql.Batch** · [`export const add_values = func(text: string, values: List<Value>) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L979)
  Adds a statement whose parameters are a list. Tagged `.NoDiscard`.
- **Sql.Batch** · [`export const length = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L990)
  The number of statements. Tagged `.Pure`.
- **Sql** · [`export const Isolation = enum (Default, ReadCommitted, RepeatableRead, Serializable)`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1027)
  How strictly a transaction is separated from others that run at the same time. Default is the database's own level. SQLite transactions are always serializable. Since 0.3.1.
- **Sql** · [`export const TransactionOptions = class`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1033)
  How a transaction runs; `durable` means that a commit which returned Ok is on the server's disk, also where the server or the role has `synchronous_commit` off. On PostgreSQL it sets `synchronous_commit` to `on` for the transaction, also where it was `remote_apply`. Since 0.3.1.
- **Sql.TransactionOptions** · [`export last isolation: Isolation`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1035)
  The isolation level.
- **Sql.TransactionOptions** · [`export last durable: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1037)
  Whether a commit waits for the disk whatever the server's setting is.
- **Sql.TransactionOptions** · [`export const init = func(level: Isolation, wait_for_disk: bool)`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1040)
  Options for `Pool.begin_with` and `Connection.begin_with`.
- **Sql** · [`export const Pool = class`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1076)
  A pool the host declares, by name. Pools come from `pool(name)` or `Std.App.Context.sql_pool`; the connections stay in the host. Since 0.3.0.
- **Sql.Pool** · [`export last name: string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1078)
  The pool's name in the host's configuration.
- **Sql.Pool** · [`export const init = func(pool_name: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1081)
  Names a pool; use `pool(name)`, which checks that the host has it.
- **Sql.Pool** · [`export const acquire = func -> Result<Connection>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1088)
  Leases a connection, waiting at most the pool's S-10 timeout. PoolExhausted when too many acquires already wait, TimedOut after the wait. Tagged `.NoDiscard`.
- **Sql.Pool** · [`export const begin = func -> Result<Transaction>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1093)
  Leases a connection and begins a transaction on it; closing the transaction also returns the connection. Tagged `.NoDiscard`.
- **Sql.Pool** · [`export const begin_with = func(options: TransactionOptions) -> Result<Transaction>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1103)
  As `begin`, with an isolation level and durability. Tagged `.NoDiscard`. Since 0.3.1.
- **Sql.Pool** · [`export const execute = func(text: string, parameters: ...) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1113)
  Runs one statement on a connection of its own and returns the affected row count. Tagged `.NoDiscard`.
- **Sql.Pool** · [`export const query_one = func(text: string, parameters: ...) -> Result<Row>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1126)
  The first row of a query on a connection of its own, or NotFound. Tagged `.NoDiscard`.
- **Sql.Pool** · [`export const query_page = func(text: string, limit: int, parameters: ...) -> Result<immutable.ImmutableList<Row>>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1140)
  At most `limit` rows of a query on a connection of its own. A limit above the pool's page (S-11) is TooLarge. Tagged `.NoDiscard`.
- **Sql.Pool** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1154)
  The pool's name, such as "Pool(main)"; the host keeps its URL and password. Tagged `.Pure`.
- **Sql.Pool** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1158)
  Equal names. Tagged `.Pure`.
- **Sql.Pool** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1167)
  The name's hash. Tagged `.Pure`.
- **Sql** · [`export let pool = func(name: string) -> Result<Pool>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1172)
  The pool named `name`, or NotFound when the host has none; CapabilityDenied without a host. Tagged `.NoDiscard`.
- **Sql** · [`export const Connection = class implements Closeable`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1217)
  A leased connection. `close` returns it to the pool, rolling back any transaction left open; after close every operation fails with InvalidInput. Statements run one at a time; while a cursor is open on the connection, other statements fail with InvalidInput. Made by `Pool.acquire`; its constructor is internal. Tagged `.NoDiscard(reason: "a connection must be closed")`, `.NotThreadSafe`. Since 0.3.0.
- **Sql.Connection** · [`export last pool_name: string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1219)
  The pool's name.
- **Sql.Connection** · [`export const is_open = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1238)
  Whether `close` has not been called. Tagged `.Pure`.
- **Sql.Connection** · [`export const execute = func(text: string, parameters: ...) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1242)
  Runs one statement and returns the affected row count (0 for a query). Tagged `.NoDiscard`.
- **Sql.Connection** · [`export const execute_values = func(text: string, values: List<Value>) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1252)
  Runs one statement with a list of parameter values. Tagged `.NoDiscard`.
- **Sql.Connection** · [`export const query_one = func(text: string, parameters: ...) -> Result<Row>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1259)
  The first row of a query, or NotFound. Tagged `.NoDiscard`.
- **Sql.Connection** · [`export const query_page = func(text: string, limit: int, parameters: ...) -> Result<immutable.ImmutableList<Row>>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1270)
  At most `limit` rows of a query. A limit of 0 runs it and returns no row; a limit above the pool's page (S-11) is TooLarge. Tagged `.NoDiscard`.
- **Sql.Connection** · [`export const query_page_values = func(text: string, limit: int, values: List<Value>) -> Result<immutable.ImmutableList<Row>>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1281)
  At most `limit` rows of a query with a list of parameter values. Tagged `.NoDiscard`.
- **Sql.Connection** · [`export const open_cursor = func(text: string, parameters: ...) -> Result<Cursor>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1289)
  Runs a query whose rows are fetched in pages through the cursor, which must be closed. Tagged `.NoDiscard`.
- **Sql.Connection** · [`export const begin = func -> Result<Transaction>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1300)
  Begins a transaction on this connection; closing the transaction leaves the connection open. A second transaction while one is open is InvalidInput. Tagged `.NoDiscard`.
- **Sql.Connection** · [`export const begin_with = func(options: TransactionOptions) -> Result<Transaction>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1307)
  As `begin`, with an isolation level and durability. Tagged `.NoDiscard`. Since 0.3.1.
- **Sql.Connection** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1314)
  Returns the connection to its pool. Closing again does nothing and returns Ok.
- **Sql.Connection** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1325)
  The pool and state, such as "Connection(main, open)"; never the URL or a password. Tagged `.Pure`.
- **Sql** · [`export const Transaction = class implements Closeable`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1334)
  A transaction. It ends by `commit` or by `close`: `close` without a commit rolls back; after a commit that returned Ok, `close` only releases. A failed commit has rolled back, except OutcomeUnknown: the connection failed after COMMIT was sent, nothing is retried, and the connection is discarded. After the end every statement fails with InvalidInput. Tagged `.NoDiscard(reason: "a transaction must be closed")`, `.NotThreadSafe`. Since 0.3.0.
- **Sql.Transaction** · [`export last pool_name: string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1338)
  The pool's name.
- **Sql.Transaction** · [`export const is_active = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1356)
  Whether neither commit, rollback nor close has ended it. Tagged `.Pure`.
- **Sql.Transaction** · [`export const execute = func(text: string, parameters: ...) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1360)
  Runs one statement and returns the affected row count. Tagged `.NoDiscard`.
- **Sql.Transaction** · [`export const query_one = func(text: string, parameters: ...) -> Result<Row>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1370)
  The first row of a query, or NotFound. Tagged `.NoDiscard`.
- **Sql.Transaction** · [`export const query_page = func(text: string, limit: int, parameters: ...) -> Result<immutable.ImmutableList<Row>>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1380)
  At most `limit` rows of a query. Tagged `.NoDiscard`.
- **Sql.Transaction** · [`export const open_cursor = func(text: string, parameters: ...) -> Result<Cursor>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1391)
  A cursor over a query's rows, within the transaction. Tagged `.NoDiscard`.
- **Sql.Transaction** · [`export const execute_batch = func(batch: Batch) -> Result<List<int64>>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1403)
  Runs a batch and returns the affected row count of each statement. At the first statement that fails the batch stops, and `failed_statement` tells which one it is; the transaction stays open, as after a failed `execute`. Tagged `.NoDiscard`. Since 0.3.1.
- **Sql.Transaction** · [`export const commit_batch = func(batch: Batch) -> Result<List<int64>>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1414)
  Runs a batch and commits, in the same round trip on PostgreSQL. When a statement or the commit fails, the transaction has rolled back; OutcomeUnknown is as for `commit`. It has ended either way, unless a cursor is open on the connection: the call is then refused, and the transaction stays open and active. The affected counts arrive after the commit: a program that must check them first uses `execute_batch`. Tagged `.NoDiscard`. Since 0.3.1.
- **Sql.Transaction** · [`export const commit = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1447)
  Commits. Err means the transaction rolled back, or for OutcomeUnknown that its outcome is unknown; either way it has ended, unless a cursor is open on the connection: the call is then refused, and the transaction stays open and active. Tagged `.NoDiscard`.
- **Sql.Transaction** · [`export const rollback = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1459)
  Rolls back. While a cursor is open on the connection the call is refused, and the transaction stays open and active. Tagged `.NoDiscard`.
- **Sql.Transaction** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1472)
  Rolls back unless it was committed or rolled back, and returns the connection when the transaction came from `Pool.begin`. Closing again does nothing and returns Ok. On a connection of the program's own, an open cursor refuses the rollback: the transaction stays active, and can be closed after the cursor.
- **Sql.Transaction** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1502)
  The pool and state, such as "Transaction(main, active)". Tagged `.Pure`.
- **Sql** · [`export let in_transaction = func<T>(on: Pool, body: func(Transaction) -> Result<T>) -> Result<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1509)
  Runs `body` in a transaction of its own connection: commits when it returns Ok, rolls back when it returns Err, and returns the connection either way. The commit's error replaces an Ok. Tagged `.NoDiscard`.
- **Sql** · [`export const Cursor = class implements Closeable`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1549)
  The rows of a query read in pages. `close` ends the statement; the connection takes other statements only after it. Tagged `.NoDiscard(reason: "a cursor must be closed")`, `.NotThreadSafe`. Since 0.3.0.
- **Sql.Cursor** · [`export last columns: Columns`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1553)
  The column names.
- **Sql.Cursor** · [`export const has_more = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1568)
  Whether rows may remain to fetch. Tagged `.Pure`.
- **Sql.Cursor** · [`export const fetch = func(max: int) -> Result<immutable.ImmutableList<Row>>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1573)
  Up to `max` further rows; an empty list at the end. A `max` above the pool's page (S-11) is TooLarge. Tagged `.NoDiscard`.
- **Sql.Cursor** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1592)
  Ends the statement. Closing again does nothing and returns Ok.
- **Sql.Cursor** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/data/sql.nra#L1603)
  The columns and state, such as "Cursor(id, name; open)". Tagged `.Pure`.
<!-- END SOURCE API -->

## Detailed contracts

The pools live in the host: `neura-server-host` owns the connections its `--sql-pool` options declare, and `neura run` and `neura test` serve the same calls in process with `--sql-pool`. A request holds only leases, which the host rolls back and returns when the request ends.

- SQL is a string and values are parameters, written `$1`, `$2`, ... on both SQLite and PostgreSQL. The statement methods take the parameters as trailing arguments; a `Value` object stands for `NULL` (`null_value()`) and bytes (`bytes_value(list)`).
- `Row` accessors return a `Result`: a missing column is `NotFound`; a `NULL` in a required read, or a value that does not convert exactly, is `InvalidInput`. `int32` of 3,000,000,000 is an error, never a wrapped number.
- A transaction ends by `commit` or by `close`, which rolls back without a commit. `in_transaction(pool, body)` commits after `Ok` and rolls back after `Err`.
- Every failure is an `Error.Custom` holding an `SqlError`; `kind_of` reads its `ErrorKind`, such as `ConstraintViolation` with the constraint's name, `TimedOut` at the request's deadline, or `OutcomeUnknown` when the connection failed after `COMMIT` was sent.
- Calls do not overlap other tasks of the execution.
