<!-- Generated from docs/runtime/Sql.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# SQL

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

`Std.Data.Sql` reaches SQLite and PostgreSQL through connection pools that live in the host. Under [`neura-server-host`](Server-Host) the host owns every connection: a request's worker holds only numbered leases, and when the request ends the host rolls back whatever the request left open and returns its connections to their pools. `neura run` and `neura test` serve the same calls in process with `--sql-pool`, so repository code is tested the way it runs. The contract is the SQL section of [the backend design note](https://github.com/libneura/neura/blob/main/docs/design/Backend030.md#sql); this page describes what 0.3.1 does.

Windows includes SQLite. PostgreSQL on Windows is a limit of 0.3.1: configuring a PostgreSQL pool there reports `this build has no PostgreSQL adapter (a Windows limit of 0.3.1)`.

## A repository

<!-- example: check -->
```neura
import Std.Data.Sql as sql;
import * from Std.Core.Result;

let Parts = module (
    /// @brief The quantity of the part with `code`, or an error of kind NotFound.
    export let quantity_of = func(pool: sql.Pool, code: string) -> Result<int64> {
        return match (pool.query_one("SELECT quantity FROM parts WHERE code = $1", code)) {
            Result.Ok(row) => row.int64("quantity"),
            Result.Err(problem) => Result<int64>.Err(problem),
        };
    };
);
```

A server image gets its pool from `context.sql_pool("main")`, which fails when the host has no pool of that name, so a missing pool fails the [startup check](Server-Host#running-the-host). `examples/server/parts-sql.nra` is a complete create, read, update and delete backend; the same code runs against SQLite and PostgreSQL.

## Checked statements

An `sql` island checks a single statement at compile time using the migrations declared in the nearest `neura.toml`. The compiler reads the migrations without opening a database. The [checked parts example](https://github.com/libneura/neura/blob/main/examples/server/checked-parts/server/main.nra) declares one pool in its [project](https://github.com/libneura/neura/blob/main/examples/server/checked-parts/neura.toml).

<!-- example: fragment: requires the checked-parts project and migrations -->
```neura
const restock = func(pool: sql.Pool, id: int64, amount: int32) -> Result<Part?> =>
    sql<Part?>(pool) {
        UPDATE parts SET quantity = quantity + {amount} WHERE id = {id}
        RETURNING id, code, quantity, note
    };
```

The first argument can be a pool, connection or transaction. If the project has several pools, specify the schema with `pool: "main"`. A handle for a different pool returns `InvalidInput`. Each hole evaluates once in order and becomes a bound parameter. Holes can stand only for values. Quotes and comments protect literal braces.

| Form | Payload of the returned `Result` |
| --- | --- |
| `sql(pool)` | Rows affected as `int64` |
| `sql<Part>(pool)` | First row as a record, or an error of kind `NotFound` |
| `sql<int64>(pool)` | First row of a single-column result, or `NotFound` |
| `sql<Part?>(pool)` | First row or `nil` |
| `sql<string?>(pool)` | First value, or `nil` for a missing row or a SQL `NULL` |
| `sql<FrozenList<Part>>(pool, limit: 100)` | At most 100 rows. A list always requires a limit |

Record members match the names of projected columns, including `AS` aliases, in any order. A nullable column needs an optional member. Use `int64` for `BIGINT` or an SQLite `INTEGER PRIMARY KEY`, `int32` for `INTEGER`, `string` for `TEXT`, `bool` for `BOOLEAN`, `float64` for floating point values and `List<uint8>` for binary data. Reading an `int32` column into `int64` is allowed. The row accessors still check the values the database actually returns. `SUM` is nullable (an empty table sums to `NULL`): of an `INTEGER` column it is `int64`, of a floating point column `float64`, and of a `BIGINT` column `int64` on SQLite; PostgreSQL sums `BIGINT` as `numeric`, which arrives as text, so on a PostgreSQL pool `SUM` of a `BIGINT` column is a `string?` holding the decimal digits.

The checker handles table creation and removal, adding, renaming or dropping columns, and simple changes of nullability. Index and data migrations leave column types unchanged. Supported statements include `SELECT` with inner and left joins, predicates, ordering and grouping, and `INSERT`, `UPDATE`, `DELETE` with optional `RETURNING`. Unknown columns, incompatible parameters, views and unmodelled functions produce [E1045](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1045.md). This check covers names, types and nullability. Constraints and provider-specific execution errors remain database checks. For dynamic statements or SQL outside this subset use the string API above.

SQLite returns NULL for division or remainder by zero. The checker treats the result as nullable unless
the divisor is a nonzero integer literal. Use `COALESCE` to choose a fallback when that suits the application.

The server bundle records each checked pool's migration digest in `server.json`. The digest covers the SQL
provider, ordered filenames and their exact contents. The same declaration can have different types or
nullability on SQLite and PostgreSQL. The host checks every pin before opening any pool or applying a
migration. Rebuild checked images and precompiled packages made with the earlier, provider-independent digest.

## Configuring pools

`neura-server-host --sql-pool <name>=<url>` declares a pool; its other settings are configuration keys `sql.<name>.<setting>`, given with `--config` or in the `--config-file`. These keys and every password stay in the host: they are removed from the configuration before any worker starts, and `Context.config` answers `None` for any key that starts with `sql.`, even when an environment variable under the configuration prefix names it. The variable a `password_env` setting names, and every `PG*` variable when a PostgreSQL pool is configured, is left out of the workers' environment, with `--allow-env` or without ([worker environment](Server-Host#worker-environment)).

| URL | Database |
| --- | --- |
| `sqlite:<path>` | An SQLite file, created when missing. A relative path is relative to the host's working directory |
| `sqlite::memory:` | A private in-memory database; its pool has one connection |
| `postgresql://user@host:port/database?options` or `postgres://...`, or a libpq `key=value` string | PostgreSQL, in builds with the PostgreSQL provider. The URL must not hold a password |

| Setting | Meaning | Default |
| --- | --- | --- |
| `sql.<name>.url` | The URL, instead of `--sql-pool` | |
| `sql.<name>.password` | The PostgreSQL password, in the host's configuration only | |
| `sql.<name>.password_env` | The environment variable that holds the password; the start fails when it is not set | |
| `sql.<name>.max_connections` | S-9, connections open at once (1 to 1,024) | 8 |
| `sql.<name>.max_waiting` | S-10, acquires waiting at once; one more fails with `PoolExhausted` | 64 |
| `sql.<name>.acquire_timeout` | S-10, seconds an acquire waits before `TimedOut` (1 to 600) | 5 |
| `sql.<name>.page_rows` | S-11, the most rows one page may ask for; more is `TooLarge` | 1,000 |
| `sql.<name>.migrations` | The migration directory; a relative path is relative to the directory of the last `--config-file`, or to the working directory | |
| `sql.<name>.migrations_sha256` | Required migration digest, supplied by `neura run` for a checked pool | |
| `sql.<name>.migrate` | `manual` or `on_start` | `manual` |
| `sql.memory_bytes` | The bound on the memory SQLite holds in the whole host, for every pool together (8,388,608 to 17,179,869,184); see [Memory bounds](#memory-bounds) | 268,435,456 |

The host checks every setting before it starts and lists every problem: an unknown setting, a pool with settings and no URL, a URL it cannot parse, a password in a URL, an SQLite pool with a password. It then opens one connection of each pool and checks its migrations; a pool that does not connect fails the start.

PostgreSQL connects with `sslmode=verify-full` unless the URL names another mode, which the host accepts only when the URL itself names its hosts (`host` or `hostaddr`) and every one is a loopback address (`localhost`, `127.0.0.1`, `::1`) or a Unix socket directory, and names no `service`. A URL without a host, or with an empty entry in its host list, is refused with a weaker mode, because libpq would then take the host from its compiled default or a service file, which may name a remote server. Name the certificate authority with `sslrootcert=<file>` in the URL, for example `sslrootcert=/etc/ssl/certs/ca-certificates.crt` for a server whose certificate a public authority signed. Without it libpq reads `~/.postgresql/root.crt` of the user who runs the host, and `sslrootcert=system` would read the trust store of the statically linked OpenSSL's build prefix, not the system's.

A PostgreSQL pool connects with the parameters its URL gives and libpq's compiled defaults; the environment is not consulted. libpq would fill every parameter the URL leaves out from a `PG` variable (`PGHOST`, `PGHOSTADDR`, `PGPORT`, `PGSERVICE`, `PGSERVICEFILE`, `PGSSLMODE`, `PGSSLROOTCERT`, `PGSSLCERT`, `PGSSLKEY`, `PGPASSFILE`, `PGOPTIONS` and the others), so when the host is configured with a PostgreSQL pool it removes every environment variable whose name starts with `PG` before the program runs, and a connection is refused if one has been set again since. Programs therefore do not see those variables through `neura.env.get`. A URL that names a `service` still reads the service file, from `~/.pg_service.conf` or libpq's system configuration directory; the password file and client certificate files libpq reads by default from the home directory are read as before unless the URL names others. Give the password with `password_env` (read when the pool is configured, so `password_env=PGPASSWORD` works).

`neura run` and `neura test` take `--sql-pool <name>=<url>`, `--sql-pool <name>.migrations=<directory>` (applied before the program starts) `--sql-pool <name>.password_env=<variable>` and `--sql-pool <name>.max_value_bytes=<n>` (the bound on one value, from 1,024 to 67,108,864; 16,777,216 by default; see [Memory bounds](#memory-bounds)), and grant the `sql` group with them. Their pools have no deadline. A run through the [runtime service](Service) (`--runtime=auto` or `required`) does not carry pools to its worker, so `--sql-pool` with either is refused with status 1.

## Connections, transactions and cursors

| `Std.Data.Sql` | Meaning |
| --- | --- |
| `pool(name)`, `Context.sql_pool(name)` | The pool, or `NotFound`; `CapabilityDenied` without a host or `--sql-pool` |
| `Pool.acquire()` | A leased `Connection`, waiting at most S-10 |
| `Pool.begin()` | A `Transaction` on a connection of its own; closing it returns the connection |
| `Pool.execute`, `query_one`, `query_page` | One statement on a connection that is acquired and returned around it |
| `Connection.execute(sql, parameters...)` | The rows an `INSERT`, `UPDATE` or `DELETE` affected, with or without `RETURNING`; 0 for a query or a definition |
| `Connection.query_one(sql, parameters...)` | The first row, or `NotFound` |
| `Connection.query_page(sql, limit, parameters...)` | At most `limit` rows as an `ImmutableList<Row>`; a limit of 0 runs the statement and returns none; a limit above S-11 is `TooLarge` |
| `Connection.open_cursor(sql, parameters...)` | A `Cursor` whose `fetch(max)` returns the next rows; `has_more()`, `close()` |
| `Connection.begin()` | A `Transaction` on this connection |
| `Pool.begin_with(options)`, `Connection.begin_with(options)` | A `Transaction` with `new TransactionOptions(isolation, durable)`: an `Isolation` level (`Default`, `ReadCommitted`, `RepeatableRead`, `Serializable`), and whether a commit waits for the server's disk whatever its `synchronous_commit` is |
| `new Batch()`, `Batch.add(sql, parameters...)`, `add_values` | Statements to run together, with their parameters; nothing runs yet |
| `Transaction.execute_batch(batch)` | Runs the statements in order: the affected rows of each |
| `Transaction.commit_batch(batch)` | The same, and commits |
| `execute_values`, `query_page_values` | The same with a `List<Value>`, for a parameter list built at run time |
| `Transaction.commit()`, `rollback()`, `close()` | `close` without a commit rolls back; after a commit, `close` only releases |
| `in_transaction(pool, body)` | Runs `body` in a transaction: commits after `Ok`, rolls back after `Err`, and returns the connection |

`Connection`, `Transaction` and `Cursor` are closeable. A closed one, a transaction after its end, and a cursor after its close fail with `InvalidInput`; closing twice does nothing. A connection runs one statement at a time; while a cursor is open on it, other statements fail with `InvalidInput`. So do `commit`, `rollback` and `commit_batch`: nothing runs, and the transaction stays open and active until the program closes the cursor and ends it. A second `begin` on a connection with an open transaction is `InvalidInput`.

A commit that fails has rolled back, with one exception: when the connection fails after `COMMIT` was sent and before its answer, or the answer ends the session or is an error of the connection, `commit` fails with `OutcomeUnknown`, nothing is retried, and the host discards that connection. On PostgreSQL a statement that fails inside a transaction leaves it failed: later statements fail with `InvalidInput` and `commit` reports `InvalidInput` after rolling back. On SQLite the transaction stays usable and the failed statement has no effect.

On PostgreSQL the `BEGIN` of a transaction that may write is sent with the transaction's first statement, in one round trip. The transaction therefore starts then: `now()` is the time of the first statement, not of `begin`, and a connection that has been lost shows as `ConnectionLost` at the first statement, or at `commit` when there was none, while `begin` succeeds. When `BEGIN` fails, the server skips the statement, and every later call on the lease fails with `ConnectionLost`.

SQLite transactions begin with `BEGIN IMMEDIATE`, which takes the write lock at once. A transaction therefore never fails later on upgrading a read lock, and writers queue on the busy timeout instead.

### Batches

A batch runs its statements in order in the open transaction and stops at the first that fails; `failed_statement(error)` is that statement's index, from 0, and `None` when the error is not one of a statement: nothing ran, no answer came, the transaction did not begin, its commit failed, or its outcome is unknown. After a failed `execute_batch` the transaction is still open, as after a failed `execute`: on PostgreSQL it can only be rolled back, on SQLite what ran before the failure is still in it. `commit_batch` ends the transaction: it commits when every statement succeeded and otherwise rolls back. Only while a cursor is open on the connection is the call refused, as `commit` is, and the transaction stays active.

On PostgreSQL the batch is one round trip, together with the `BEGIN` it may bring along and the `COMMIT` of `commit_batch`. A statement that takes about 7 KiB or more with its parameters waits for the answers of the statements before it, one round trip more for each such statement. After an error the server skips the rest, so a `COMMIT` never follows a failed statement. The affected rows of `commit_batch` arrive after the commit: a program that must check them before it commits uses `execute_batch` and then `commit`. When the connection fails, the deadline passes or the request is cancelled after `commit_batch` has sent its `COMMIT` and before the server has answered all of it, the server may have committed, and the call fails with `OutcomeUnknown`, also where a single `execute` would have failed with `ConnectionLost`, `TimedOut` or `Cancelled`. So does an answer that ends the session or reports a failure of the connection, since a pooler or proxy can give it after the server has committed. The `COMMIT` is sent with the last statements: a batch that is interrupted while it still waits for the answers of earlier ones has not committed, and the call fails with the error of a single `execute`. `execute_batch` keeps the error, but the server answers the whole batch at its end, so a statement that ran into the deadline is not named: a program that has to know it runs the statements one by one.

The rollback after a failed `commit_batch` runs under the request's deadline. When that has passed, the host closes the connection instead, which rolls back as well. A batch is part of its transaction and no more: a `COMMIT` that the program writes as a statement ends the transaction there, and what it committed stays when a later statement fails.

<!-- example: fragment: the body of a function that is given the pool, id and taken -->
```neura
last batch = new sql.Batch();
last _ = batch.add("UPDATE parts SET quantity = quantity - $2 WHERE id = $1", id, taken);
last _ = batch.add("INSERT INTO movements (part, quantity) VALUES ($1, $2)", id, taken);
match (pool.begin_with(new sql.TransactionOptions(sql.Isolation.ReadCommitted, true))) {
    Result.Ok(transaction) => {
        last counts = transaction.commit_batch(batch);
        last _ = transaction.close();
        return counts;
    },
    Result.Err(problem) => {
        return Result<List<int64>>.Err(problem);
    },
}
```

The number of statements has no bound of its own. Each statement and parameter has the bounds of a single `execute`, and the whole batch has to fit the channel's 1 MiB where the program runs in a worker process: above that the call fails with `TooLarge`, nothing of the batch has run, and a `commit_batch` rolls its transaction back. A statement above its own bound ends the batch where it stands, like one that fails.

`durable` sets PostgreSQL's `synchronous_commit` to `on` for the transaction. That is also what it becomes where the server or role has `remote_apply`: the commit is then still on disk, also on a synchronous standby, but no longer waits until the standby shows it. Leave `durable` off to keep the server's setting.

A batch's results carry row counts and no rows: rows that a statement returns are dropped as they arrive, and the host never holds more of them than the largest row needs. A statement that needs the result of an earlier one belongs in a later call. On SQLite the options ask for nothing more than every transaction has: it is serializable, and its commit is on disk.

## Jobs and streamed uploads

The [upload server](https://github.com/libneura/neura/blob/main/examples/server/jobs-storage/server/main.nra) and [background worker](https://github.com/libneura/neura/blob/main/examples/server/jobs-storage/worker.nra) use the [same tables](https://github.com/libneura/neura/blob/main/examples/server/jobs-storage/migrations/0001_jobs_storage.sql). Both are ordinary programs. Run them against one persistent database. To try the example locally, build both images and start the server in the directory containing the migrations.

```sh
cd examples/server/jobs-storage
neura build --project . --target server --out dist/server --update-lock
neura build worker.nra -o worker.nvr
neura run dist/server -- --listen 127.0.0.1:8080 --sql-pool main=sqlite:uploads.db
```

From a second terminal in the same directory, upload a document, retrieve it and run the background worker. The example uses the whole query string as its key and grants access to anyone who can reach the listener. An application should authorize each key before reading or writing it.

```sh
curl --upload-file server/main.nra 'http://127.0.0.1:8080/file?demo'
curl 'http://127.0.0.1:8080/file?demo'
neura run --sql-pool main=sqlite:uploads.db worker.nvr
```

`Std.App.Jobs.enqueue(tx, job)` inserts a pending job, due at once, in the caller's transaction. Rolling back also removes the job. A separate consumer calls `run_next(pool, handler, max_attempts, backoff_seconds)` (5 attempts and 30 seconds by default), which claims the due job with the lowest ID; on PostgreSQL the claim uses `FOR UPDATE SKIP LOCKED`, so consumers take different jobs. The claim is a transaction of its own that counts the attempt and makes the job due again after `backoff_seconds` times its attempts, and it commits before the handler runs. A handler that traps, or a worker stopped by its step, heap or time limit, has therefore still used the attempt, and a poison job cannot block the queue. A job claimed after it has used `max_attempts` moves to `neura_failed_jobs` with its last error, without running (`Outcome.Failed`). The handler runs in a second transaction that also removes the job: a successful handler commits its SQL changes together with the removal (`Outcome.Done`). When the handler or that commit fails, both roll back and a third transaction stores the error message, cut at a UTF-8 boundary to `Jobs.MaxErrorBytes` (2048 bytes), in the job's row (`Outcome.Retrying`); after its last attempt the job moves to `neura_failed_jobs` (`Outcome.Failed`). The backoff is the attempt's lease: another consumer does not take the job before it. A handler that outlives it can be claimed again, and then its removal finds a newer attempt, so its changes roll back and only the newer attempt can commit; with `backoff_seconds` 0 two consumers can run the same job at once. A job waiting for its retry is skipped, so it does not block the jobs behind it. `Outcome.Empty` means no job is due. The handler must leave the transaction open. A handler that contacts another service should use an idempotency key because an external effect can outlive a rollback. The sample worker drains the due jobs, reporting failed attempts, and stops at an error only when the queue itself cannot be read or updated.

`Std.App.Uploads.store(pool, key, body, limit)` streams a `BodyReader` into immutable SQL storage and returns the number of bytes stored. Each chunk is at most 16 KiB. Empty bodies are valid. Reusing a key fails with `ConstraintViolation`. Exceeding `limit` returns `uploads.too_large` and deletes the partial upload. `store` holds no transaction while the client sends: each chunk commits on its own under a staged row with an ID of its own, which `download` ignores, and one short transaction publishes the chunks under the key. `store_with(pool, key, body, limit, publish)` also runs `publish` in that transaction; the example enqueues its receipt there, so a failed upload enqueues nothing. When a request ends before `store` can delete its staged rows (the host stops the worker of a client that disconnects mid-body), they stay until `reclaim(pool, older_than_seconds)` deletes them; they never hold the key. Choose an age well above the request deadline; the sample worker reclaims uploads staged for an hour. The server's body limit and deadline still apply. `download(pool, key)` produces a streamed binary response one chunk at a time.

`store_in(tx, key, body, limit)` writes into the caller's transaction instead, so the upload commits or rolls back with the caller's other changes. That transaction stays open for as long as the client takes to send the body, and on SQLite every transaction holds the database's write lock from `BEGIN IMMEDIATE`: a slow client then blocks every other writer of the database, which waits on the busy timeout, until the upload ends or the request's deadline passes. Use `store` or `store_with` unless the upload must share a longer transaction.

## Parameters and values

SQL is a string and values are parameters, written `$1`, `$2`, ... on both databases; text inside quotes is not a placeholder. The statement methods take the parameters as trailing arguments: a string is `Text`, a `char` `Text` of that one character, a signed integer `Int`, an unsigned integer `Int` when it is at most 2^63 - 1 and otherwise `InvalidInput`, each float width `Float` (widened exactly), a `bool` `Bool`, and a `Value` object itself. `null_value()` and `bytes_value(list)` make the values a literal cannot write. An integer literal written directly as an argument is an `int32`; give it a type, such as a `last limit: int64 = ...`, when it needs more.

On SQLite every placeholder must have the form `$n`, every `$n` must have a parameter, and every parameter must be used; `?`, `:name` and `@name` are `InvalidInput`. A call holds one statement: text after it other than white space and comments is `InvalidInput`. A migration may hold several.

`Row` is immutable. Its accessors take a column name (an exact match first, then one that differs in ASCII case only) and return a `Result`:

| Accessor | Accepts | Otherwise |
| --- | --- | --- |
| `int64`, `optional_int64` | `Int` | `InvalidInput` |
| `int32`, `optional_int32` | `Int` within the `int32` range | `InvalidInput` naming the value, never a wrapped number |
| `bool`, `optional_bool` | `Bool`; `Int` 0 or 1, which SQLite stores | `InvalidInput` |
| `float64`, `optional_float64` | `Float`; `Int` within ±2^53, which a `float64` holds exactly | `InvalidInput` |
| `text`, `optional_text` | `Text` | `InvalidInput` |
| `bytes`, `optional_bytes` | `Bytes`, copied | `InvalidInput` |
| `value(name)`, `at(index)` | Any | `NotFound` for a missing column |

A `Row` has no `char` accessor: read the column with `text` and take its character with `Character.from_text`. A missing column is `NotFound`; `NULL` read by a required accessor is `InvalidInput`, and by an `optional_` accessor `None`.

| Database type | Value |
| --- | --- |
| SQLite `INTEGER`, `REAL`, `TEXT`, `BLOB`, `NULL` | `Int`, `Float`, `Text` (`Bytes` when the stored text is not UTF-8), `Bytes`, `Null` |
| PostgreSQL `bool` | `Bool` |
| `int2`, `int4`, `int8` | `Int` |
| `float4`, `float8` | `Float`; `NaN` and the infinities included |
| `text`, `varchar`, `bpchar` | `Text` |
| `bytea` | `Bytes` |
| `uuid`, `timestamptz`, `numeric` | `Text`, in PostgreSQL's output form |
| Any other type, such as `jsonb`, `date` or an array | The statement fails with `Unsupported` naming the column and the type; cast it in the query, for example `document::text` |

PostgreSQL parameters are sent with their types: `Int` as `int8`, `Float` as `float8`, `Bool` as `bool`, `Bytes` as `bytea`, and `Text` untyped so that the server infers the column's type, which makes text usable for `uuid`, `timestamptz` and `numeric` columns.

## Errors

Every failure is an `Error.Custom` whose detail is an `SqlError`: its `kind`, the `action` that failed, and the database's `detail` (a constraint, column or type name, or its message; never row values). A PostgreSQL data exception (SQLSTATE class 22, such as `22P02` for text that is not a valid `uuid`) quotes the value in its message, so its detail is a fixed text with the SQLSTATE and, when the server names it, the column: `invalid data value for column code (SQLSTATE 22001)`. `kind_of(error)` reads the kind, through `Context` errors too, and `code()` is `sql.` and the kind in lower case with underscores, such as `sql.constraint_violation`.

| Kind | When |
| --- | --- |
| `NotFound` | No such pool; `query_one` found no row; no such column |
| `InvalidInput` | A malformed statement or placeholder, a closed or forged handle, a statement while a cursor is open, a `NULL` or a value that does not convert, a failed PostgreSQL transaction |
| `PermissionDenied` | The database refused the access |
| `ConnectionFailed` | A connection could not be opened |
| `ConnectionLost` | The connection failed during a statement |
| `TimedOut` | The request's deadline interrupted the statement, or an acquire waited S-10 |
| `Unsupported` | A column type that does not convert; a PostgreSQL `COPY` from or to the client; a PostgreSQL pool in a build without the provider |
| `CapabilityDenied` | No host pools: `neura run` without `--sql-pool`, or a host without pools |
| `TooLarge` | A page above S-11 rows, or a page or a statement above the channel's 1 MiB; a value, parameter or statement text above the pool's bound on one value, or a statement that needs more memory than SQLite may hold in the host ([Memory bounds](#memory-bounds)) |
| `Busy` | SQLite's lock is held past the busy timeout; PostgreSQL is out of resources |
| `OutcomeUnknown` | The connection failed between `COMMIT` and its answer, or the answer was one of the connection and not of the commit |
| `PoolExhausted` | S-10 acquires already wait on the pool |
| `ConstraintViolation` | A unique, foreign-key, check or not-null failure; the detail is the constraint's name (PostgreSQL) or SQLite's message, such as `UNIQUE constraint failed: users.email` |
| `Serialization` | A serialization failure or a deadlock (PostgreSQL), or an SQLite snapshot that cannot be upgraded |
| `Cancelled` | A statement cancelled before it finished; the hosts of this release do not cancel one, since a scope's cancellation does not reach SQL calls |
| `Other` | Anything else |

Retrying is the application's decision; the library and the host retry nothing.

## Deadlines and leases

Each statement runs on a host thread with the request's deadline. SQLite's busy timeout is the time left until the deadline (60 s under `neura run` and `neura test`, which have no deadline), and a progress handler interrupts a running statement when it passes. PostgreSQL statements are sent with libpq in non-blocking mode; at the deadline the host asks the server to cancel the statement, over a connection of its own as PostgreSQL's protocol requires, and closes the statement's connection. Either way the call fails with `TimedOut` and the host answers the request with 504.

The cancel request has one second in all. When the server does not confirm it in that time, because its host or a proxy no longer answers, the host waits no longer. The statement can then run on at the server, where the host cannot reach it: set the server's `statement_timeout` for the pool's role to bound it there. Until it ends there it also keeps its connection, so in such a failure the server can hold more connections of the pool than `max_connections`.

A connection is not used again after a cancel request, also when the server confirmed it. The request names a server process and not a statement, and a pooler or proxy may confirm it before the server has it; it would then end a statement of the next request. Its place in the pool is free at once, the next lease opens a connection, and later calls on the interrupted lease fail with `ConnectionLost`.

Opening a connection has 10 seconds, and the request that needs it waits no longer than its own deadline; `connect_timeout` in the pool's URL has no effect. When the deadline comes first, after the database's host has answered, the request fails, and the pool keeps the unfinished connection in its place: the next lease goes on with it, and begins another one when it was lost or its 10 seconds are over. So a pool recovers also when a connection takes longer to set up, over TLS and a long distance or at a busy server, than any one request may take. Nothing of a request is in a connection before it is complete.

The host keeps a session per request. When the request ends, by a response, an error, a trap or the deadline, the host closes the request's cursors, rolls back its open transactions, resets each connection (`DISCARD ALL` on PostgreSQL; on SQLite, no statement left and no transaction) and returns it to its pool. A connection whose state is unknown, one that failed after `COMMIT`, and an SQLite connection a lease left with session state (see below) are closed instead. Calls a program makes after its response has been sent fail with `ConnectionLost`, because the request's channel is closed by then.

On PostgreSQL the reset travels with the statement that ends the lease, when the library knows which one that is: `Pool.query_one` and `Pool.query_page` in a read-only request announce their only statement, and `Pool.begin` announces that the lease ends with the commit. `DISCARD ALL` then goes out in the same round trip. Behind a `COMMIT` it follows a synchronization point of its own, so the server answers the `COMMIT` before it starts on the reset. Behind a query and its `ROLLBACK` it shares their synchronization point, so the server usually sends the rows and the reset's answer together: a reset that takes long at the server counts against the query's deadline, and a connection lost during it can fail the query. When the query fails, the server skips both. The connection returns to its pool only when the server has confirmed that `DISCARD ALL` and nothing was sent after it; otherwise the host sends the full reset in its own round trips, as for every other lease, and closes the connection when that fails. A statement sent on the lease after the announced end finds a reset session with the same access rights.

With `Pool.begin`, session state therefore ends with the commit, and not with `close`: an advisory lock taken with `pg_advisory_lock`, a `SET` without `LOCAL`, a temporary table. Hold such state on a connection from `Pool.acquire`, whose `Connection.begin` keeps it until the connection is closed, or use the forms that belong to the transaction, such as `pg_advisory_xact_lock`.

The announcement is a value of the wait argument of `neura.sql.acquire` that the library passes and no member of `Std.Data.Sql` lets a program choose. An image made by hand can pass it, and gains nothing but an earlier reset of its own lease: the wait is the pool's S-10, a read-only lease stays read-only before and after the reset, and the host alone decides, from the server's answers, whether the connection may serve another request.

A handle is a number valid in one execution; a number the session did not hand out, or one already released, is `InvalidInput`.

### Read-only requests

Under `neura-server-host`, GET and HEAD requests receive read-only database leases. The compile-time
rule that a query cannot write ([E1043](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1043.md)) does
not see a statement's text or a closure stored in a global. On SQLite the host sets `PRAGMA query_only=1` for the
lease, refuses a statement that changes `query_only`, begins transactions as `BEGIN DEFERRED`, and restores
the connection when the lease ends.

On PostgreSQL the host starts each standalone query and each explicit transaction with
`BEGIN READ ONLY`. PostgreSQL fixes the transaction's access mode at its first snapshot. The host
takes that snapshot itself, with a statement of its own, before the first statement of an explicit
transaction. A standalone query needs none: it is the only application statement of its
transaction, and the server takes the snapshot before it analyses a query, so before anything the
query calls can run. It travels in one pipeline segment with its `BEGIN READ ONLY` and its
`ROLLBACK`: when the transaction cannot be started, the server skips the query. The extended protocol accepts one statement, beginning
with `SELECT`, `WITH`, `VALUES`, `TABLE` or `SHOW` after whitespace and comments. Use the SQL
transaction API rather than transaction-control statements. Standalone reads roll back after the
result is consumed or closed; reset discards session state before reuse. Read-only transactions
protect permanent database tables, not all side effects of callable functions or extensions.
Grant the pool role only the privileges the application needs, including function execution.

A refused write yields the handler's usual 500 if the error is not handled.
The startup check and the host's managed-session store, a separate database, are not affected.

## Files and session state on SQLite

An SQLite pool reaches one file: the database its URL names, with its `-wal` and `-shm` files beside it. A statement cannot open, create or write any other file, whatever capabilities the program has, because the `sql` group grants a database and not the file system:

- `ATTACH`, `DETACH` and `VACUUM INTO` are refused, however they are written: with comments, in any case, with a schema name, or with the target as a parameter.
- Plain `VACUUM`, with or without a schema name (`VACUUM;`, `VACUUM main;`), rebuilds the pool's own database and returns its free pages. SQLite runs it as an `ATTACH` of a transient database, which the host allows only while a statement it has compiled as a plain `VACUUM` runs. Run it as a statement of its own, outside a transaction; inside a migration it is refused.
- The pragmas that name a directory or a file (`temp_store_directory`, `data_store_directory`, `lock_proxy_file`) are refused, also when they only read.
- No statement writes a temporary file: SQLite is built with `SQLITE_TEMP_STORE=3`, so temporary tables and indexes, sorts and statement journals stay in memory, under the [bound on SQLite's memory](#memory-bounds). Setting `temp_store` is refused, since it would have no effect.
- The pragmas whose setting reaches past the connection are refused when they set a value and allowed when they read: `hard_heap_limit` and `soft_heap_limit` (the bound every pool shares, which one statement could otherwise lower for all of them or raise past the host's), `mmap_size` (memory outside that bound) and `threads` (host threads for sorts). Other pragmas that write, `journal_mode` and `locking_mode` among them, are session state: they apply to the pool's own database and connection, and the connection is closed when the lease ends (below).
- Each connection runs in defensive mode (`SQLITE_DBCONFIG_DEFENSIVE`: no `writable_schema` edits of the schema table), with `trusted_schema` off and extension loading off; the build has no `load_extension` at all, and none of the functions or modules that reach files or pages (`readfile`, `writefile`, `edit`, FTS and its tokenizers, `sqlite_dbpage`).
- The pool opens its own URL as a plain file name: a `file:` URI with query parameters is not interpreted.

A refused statement fails with `PermissionDenied` and SQLite's text, `not authorized` or `authorization denied`, which names no file.

On PostgreSQL, what a statement reaches is the server's: `COPY ... FROM PROGRAM`, `COPY ... TO` a file and the server's file functions run on the database server, as its operating-system user, and only for roles the server allows; they never reach the host's files. Grant a pool's role no more than its program needs.

`COPY ... FROM STDIN` and `COPY ... TO STDOUT` move data between the server and the client's connection, and a statement of this library has no way to carry that data. They fail with `Unsupported` when the server announces the transfer, in a migration too, or with `TimedOut` when the deadline comes first; use `INSERT`, `query_page` or a cursor. The host then gives the connection up, since what the server still sends for a `COPY` cannot be told apart safely from the answer to a later statement: later calls on that lease fail with `ConnectionLost`, an open transaction is rolled back, and the next lease gets another connection. `COPY ... FROM STDIN` stores nothing. `COPY ... TO STDOUT` is cancelled first; outside a transaction, a query with side effects inside it may have finished before that.

A connection is lent to one lease at a time, and a lease must not leave state behind for the next. A statement that changes session state marks its connection: a pragma that writes (such as `PRAGMA foreign_keys = OFF`; the pragmas that take an argument only to read, `table_info`, `table_xinfo`, `table_list`, `index_info`, `index_xinfo`, `index_list`, `foreign_key_list`, `foreign_key_check`, `integrity_check` and `quick_check`, do not), or a temporary table, index, view, trigger or virtual table. When the lease ends, the pool closes a marked connection instead of keeping it, and the next lease gets a fresh one with WAL mode and `foreign_keys` on. A statement is marked when it is prepared, so one that then fails marks its connection too. Migrations run on the same connections under the same rules.

`sqlite::memory:` is a database that exists only in its one connection, so closing that connection would discard the database. On such a pool, a statement that would change session state is refused instead: it fails with `Unsupported`, and its detail says that a `sqlite::memory:` pool cannot keep session state. The database and the connection stay as they were. A lease released with a transaction open, also after its request's deadline, has the transaction rolled back with a few seconds of its own, so the connection is kept.

## Memory bounds

One statement cannot make the host hold memory without bound:

- **One value.** A string or blob that a statement builds, binds as a parameter or reads, and the text of one statement, are bounded per pool. On SQLite the bound is `SQLITE_LIMIT_LENGTH` and `SQLITE_LIMIT_SQL_LENGTH` of every connection, so `randomblob`, `zeroblob`, `printf('%*c')`, `group_concat`, `||` and a recursive CTE that grows a string fail at the bound instead of past it; on PostgreSQL the host refuses a longer parameter or statement before sending it. A value over the bound fails with `TooLarge`, whose detail names the bound; no value is truncated. A server host's pools have the bound the worker channel can carry: the smaller of a page's 1,000,000 bytes and the channel's 1 MiB frame (1,048,576 bytes) less its 5-byte header, so 1,000,000 bytes. A program's own pool under `neura run` or `neura test` has 16,777,216 bytes unless `--sql-pool <name>.max_value_bytes` sets another, from 1,024 to 67,108,864. A database that already holds a longer value keeps it: reading the value through such a pool fails with `TooLarge`, while `length()`, other columns and a plain `VACUUM` work.
- **SQLite's memory as a whole.** Rows wider than one value (many columns), sorts (`ORDER BY`, `GROUP BY`) and other work over many large values can need memory that no single bound covers, so the host bounds the memory SQLite holds in the whole process: 256 MiB unless `sql.memory_bytes` (`neura-server-host`) or `--sql-memory-bytes <n>` (`neura run`, `neura test`) sets another, from 8 MiB to 16 GiB. It is `sqlite3_hard_heap_limit64`, with SQLite's memory statistics turned on for it, and a soft limit at half of it so page caches give memory back first. A statement that would pass it fails with `TooLarge` and leaves its connection usable. Sorts, temporary tables and a plain `VACUUM`'s copy of the database are held in this memory too, since SQLite writes no temporary file: a sort or a `VACUUM` larger than the bound fails with `TooLarge`, and a program that sorts more needs the setting raised. The bound is shared by every pool and every connection of the process, the only form SQLite has: while one statement holds memory near it, statements on other pools and leases fail with `TooLarge` too, until that statement ends. An operator who gives SQL sessions to workers that run code they do not trust should size it for the pools together, so that one request near the bound cannot keep the others from working.
- **Result rows.** Rows are read one at a time: SQLite steps one row per read, and the PostgreSQL provider reads every statement in single-row mode, also for `execute`, so a query's rows are dropped as they arrive. A page is bounded by S-11 rows and 1,000,000 bytes, and a row larger than a page is refused before it is copied; a cursor skips it. On PostgreSQL a row larger than the pool's bound on one value is `TooLarge` and also ends the statement, and its connection is closed instead of going back to the pool, since libpq keeps an input buffer as large as the largest row it received for as long as the connection is open; later statements on the same lease fail with `ConnectionLost`.
- **One PostgreSQL row is not bounded.** libpq receives a whole row message before it returns the row: when the message's header arrives it enlarges its input buffer to the message's length, and only then builds the row's result from it ([`pqParseInput3`](https://github.com/postgres/postgres/blob/REL_18_STABLE/src/interfaces/libpq/fe-protocol3.c), single-row mode included). Its public interface does not report how much it has buffered, so the host cannot stop a row at a budget; it can only refuse the row once it has arrived. PostgreSQL sends one row of up to about 1 GB, so a program or a worker with a PostgreSQL session can make the host hold up to about 1 GB for the row and as much again for its result, about 2 GB, with one statement such as `SELECT repeat('x', 999999999)`, and that much for each statement in flight: up to the pool's `max_connections` at once for each pool. What bounds it today: `sql.<name>.max_connections`, which bounds the statements in flight on a pool, and not giving PostgreSQL pools to servers whose workers run code you do not trust. Request deadlines bound how long a statement runs, not how much of a row arrives before them.

## Migrations

A pool's migrations are regular files `NNNN_name.sql` in the directory `sql.<name>.migrations` names,
numbered from `0001` without gaps, each with one or more statements. Use letters, digits and `_` in
`name`. Entries without the `.sql` suffix are ignored. A gap, a repeated number, a misnamed file,
an empty file, a symbolic link or a file containing a NUL byte fails the check with [E1044](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1044.md).

The host records applied migrations in `neura_migrations(version, name, checksum, applied_at)`, with
the SHA-256 of each file and the UTC time. It applies each migration and its record in one transaction,
in order, forward only. A failed migration rolls back and nothing after it runs. Leave transaction
control to the host. The host refuses a script that tries to commit independently, and checks the
recorded filename as well as the checksum on subsequent runs.

| Mode | At start |
| --- | --- |
| `manual` (the default) | The host refuses to start while any migration is pending and names them |
| `on_start` | The host applies the pending ones before the startup check |

`neura-server-host migrate [options] <image.nvr>` applies them and exits without listening. An applied migration whose file has changed, or an applied version the directory lacks, refuses the start and names the file; nothing is repaired or re-run. Hosts that start together serialize on a PostgreSQL advisory lock or on SQLite's write lock; the second finds nothing pending.

## Record and replay

The SQL services are host services like any other: with `--record-dir` each request's statements and their answers are in its trace, and `neura run --replay <trace> <image>` reproduces the request with no host and no database.

## Host services

| Service | Arguments | Success |
| --- | --- | --- |
| `neura.sql.pool` | Pool name | none; `NotFound` (1) without such a pool |
| `neura.sql.acquire` | Pool name, wait in nanoseconds (`int64`; 0 or less: the pool's S-10; -2^63+1 and -2^63+2 also announce that the lease ends with its first statement or with the commit of its transaction) | Connection handle (`int64`) |
| `neura.sql.release` | Connection handle | none |
| `neura.sql.begin`, `commit`, `rollback` | Connection handle | none |
| `neura.sql.in_transaction` | Connection handle | Whether the host has a transaction open on the connection (`bool`). It is the host's own record, without a call to the database: `commit` and `rollback` end the transaction, whatever they answer, unless an open cursor refuses them or the connection was already lost: after such a loss the record stays `true` until the lease is returned, although the database has ended the transaction. The library asks after one of them failed with `InvalidInput`, so an image that ends a transaction imports the service, and a host without it refuses that image before it runs |
| `neura.sql.begin_with` | Connection handle, isolation (`int32`: 0 the database's default, 1 read committed, 2 repeatable read, 3 serializable), durable (`bool`) | none |
| `neura.sql.execute` | Connection handle, SQL text, values | Affected rows (`int64`) |
| `neura.sql.execute_batch` | Connection handle, SQL texts, the number of values of each (`List<uint64>`), all values, commit (`bool`) | Affected rows of the statements known to have succeeded (`List<uint64>`), the error code or 0, its detail, the index of the statement that failed or -1 (`int64`) |
| `neura.sql.query` | As `execute`, and a row limit (`int32`) | Column names, values, a flag: more rows exist |
| `neura.sql.open_cursor` | As `execute` | Cursor handle, column names |
| `neura.sql.fetch` | Cursor handle, maximum rows (`int32`) | Values, a flag: more rows exist |
| `neura.sql.close_cursor` | Cursor handle | none |
| `neura.sql.detail` | none | The detail text of the execution's last failed SQL call |

All are version 1 with a `uint32` error code, in the `sql` capability group. A host call cannot carry a list of tuples, so *values* are four parallel lists: kinds (`List<uint8>`: 0 Null, 1 Bool, 2 Int, 3 Float, 4 Text, 5 Bytes), bits (`List<uint64>`: the Boolean, the `int64` bits, the `float64` bits, or the index into the next list), the Text values (`List<string>`) and the Bytes values (`List<List<uint8>>`). A page lists its values row by row. An error's detail travels separately and is read with `neura.sql.detail`, because a host error is a code only. The services do not overlap: a statement holds the execution, and every task in it, until it ends.

A request worker forwards each call to the host as a `Call` frame of operation 2, and the host answers with a `Return` ([message bodies](https://github.com/libneura/neura/blob/main/docs/design/Backend030.md#message-bodies)). Both frames are limited to the channel's 1 MiB. A statement with larger parameters fails with `TooLarge` without reaching the database. A `query_one` or `query_page` whose rows do not fit fails with `TooLarge` after the statement ran, so an `INSERT ... RETURNING` may have changed rows; read large results through a cursor, whose `fetch` stops each page before the limit and keeps the remaining rows for the next call. A single row larger than the limit fails its `fetch` with `TooLarge`, and that row is skipped.

## Building

SQLite 3.54.1 is compiled in by default (`NEURA_ENABLE_SQL`, on). The build takes the amalgamation that [the server component lock](https://github.com/libneura/neura/blob/main/packaging/server-components.lock.toml) pins, from `-DNEURA_SQLITE_AMALGAMATION=<sqlite-amalgamation-3540100.zip>` or, when that is not given, by downloading it at configure time; either way its SHA-256 must match the lock. It is compiled with `SQLITE_THREADSAFE=1`, `SQLITE_OMIT_LOAD_EXTENSION`, `SQLITE_DQS=0` and `SQLITE_TEMP_STORE=3`, and every connection runs in WAL mode with `foreign_keys` on, under the [file and session rules](#files-and-session-state-on-sqlite).

The PostgreSQL provider needs `-DNEURA_ENABLE_POSTGRES=ON` with `NEURA_ENABLE_SERVER_TLS`, `-DNEURA_LIBPQ_SOURCE=<postgresql-18.7>` and `-DNEURA_LIBPQ_BUILD=<its configured build tree>`, which holds the static `libpq.a`, `libpgcommon_shlib.a` and `libpgport_shlib.a` built against the pinned OpenSSL. Without it a PostgreSQL pool fails the start with `Unsupported`. The release archives of every target have the provider; [`packaging/build-server-components.sh`](https://github.com/libneura/neura/blob/main/packaging/build-server-components.sh) builds the three static libraries over its OpenSSL, with the configure options [the server host page](Server-Host#release-archives) lists.

The `server-sql` test runs the example backend with curl and the lease, deadline, migration and replay probes on SQLite. `server-sql-postgres` runs them against PostgreSQL 16, 17 and 18 in Docker, by image digest, with host networking on 127.0.0.1; it exists only in a build with the provider (`-DNEURA_ENABLE_POSTGRES=ON`) and is skipped there without Docker. `tests/server/sql_host_test.py --postgres --postgres-bin <directory>` runs them against the server programs in a directory instead. They include `neura_sql_postgres_lease_tests`, which puts an error, a delay and a lost connection at every step of a lease. No test in the repository puts a connection pooler between the host and the server. A pooler must support pipelined extended-protocol messages, as PgBouncer 1.22 does, and must use session pooling: with transaction pooling, `DISCARD ALL` can reach another server session than the statements before it.

## Not in 0.3.1

Overlapping and cancellable SQL calls (a statement holds its execution), cancellation of a statement when its client disconnects, the `Cancel` frame, named or positional parameters other than `$n`, and PostgreSQL types beyond the table above. The outcome-unknown path of `commit` is implemented and has no test with a connection cut between `COMMIT` and its answer.
