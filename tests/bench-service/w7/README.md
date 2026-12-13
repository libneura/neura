# W7: durable PostgreSQL transactional write

One `POST /write?<id>` with an empty body validates the canonical
nonnegative decimal ID, then inserts a receipt and an audit row with
the same key and `units = 1 + id % 997`. Both rows are written in
one transaction. Both endpoints explicitly execute
`SET TRANSACTION ISOLATION LEVEL READ COMMITTED` and
`SET LOCAL synchronous_commit = on` in that transaction.
Both use bound integer parameters, check that each INSERT affected
one row, and return HTTP 201 only after PostgreSQL acknowledges COMMIT.
Do not replace either write, use asynchronous commit, weaken durability,
batch multiple client requests into a transaction, or retry ambiguous
responses. The frontend comparison does not require identical driver
round trips; preserve driver/settings and account for them.

The local-only diagnostic also exercises an explicit rollback after the
first successful INSERT (`/rollback`), a CHECK violation on the second
INSERT after the first succeeded (`/fault`), malformed IDs/body (400),
and a duplicate committed key (409 without another write). These are not
part of the nominal throughput profile. HTTP response from the server
is necessary but not sufficient evidence of a correct transaction.

## Setup and configuration

Use a private disposable PostgreSQL 18.7 instance listening on
127.0.0.1 on its own unused port, with SCRAM and no real data or
credentials. Never point the write fixture at an existing database,
a proxy to a remote database or a production environment. With a
dedicated administrative setup role:

```sql
CREATE ROLE w7_writer LOGIN NOSUPERUSER NOCREATEROLE NOCREATEDB NOREPLICATION NOBYPASSRLS;
CREATE DATABASE w7;
REVOKE ALL ON DATABASE w7 FROM PUBLIC;
GRANT CONNECT ON DATABASE w7 TO w7_writer;
```

Set the throwaway writer password via interactive `\password w7_writer`.
Connect the setup session to `w7` and apply `seed.sql` with
`psql -X -v ON_ERROR_STOP=1 -f tests/bench-service/w7/seed.sql`.
Use a separate trusted read-only observer with SELECT on the two tables
and no application writer credentials. Preflight PostgreSQL
`fsync=on`, `full_page_writes=on`, non-`UNLOGGED` tables, the same local
storage and WAL settings for both runtimes, and the same transaction
and statement timeouts. Freeze exact server build, DB resource limits
and required settings; don't run both engines concurrently. The
observer checks committed state after reconnecting; it does not prove
durability under electrical power loss.

Build with a PostgreSQL-enabled Neura host and full JDK. Use the W2
build scripts and lockfiles for the exact Tomcat/JDBC/Hikari versions.

```sh
sh tests/bench-service/w2/build.sh fetch build/w7-java
sh tests/bench-service/w2/build.sh build build/w7-java
javac --release 21 -cp 'build/w7-java/classes:build/w7-java/*' \
  -d build/w7-java/classes tests/bench-service/w7/TomcatWrite.java
build/neura build tests/bench-service/w7/write.nra -o build/w7-write.nvr
```

Provision `NEURA_W7_PASSWORD` via the disposable secret environment, not
as a CLI argument, SQL URL, committed file or measurement artifact.
Start one service at a time, using an empty initialized database for
every engine/level/repetition:

```sh
build/neura-server-host --listen 127.0.0.1:18081 --request-timeout 2 \
  --config "sql.w7.url=postgresql://w7_writer@127.0.0.1:${DB_PORT}/w7?sslmode=disable&connect_timeout=1" \
  --config sql.w7.password_env=NEURA_W7_PASSWORD \
  --config sql.w7.max_connections=8 --config sql.w7.max_waiting=64 \
  --config sql.w7.acquire_timeout=1 build/w7-write.nvr

# Separately:
java -Xms512m -Xmx512m -XX:+UseG1GC -XX:ActiveProcessorCount=2 \
  -Djdk.virtualThreadScheduler.parallelism=2 -Djdk.virtualThreadScheduler.maxPoolSize=2 \
  -cp 'build/w7-java/classes:build/w7-java/*' TomcatWrite 18082 128 128 "$(mktemp -d)" "$DB_PORT"
```

The Java and Neura SQL pools cap active connections at eight, waiting
requests at 64 and acquisition at one second. Only POST routes can use
the write workload; the role only has INSERT permission for the two
tables. Never enable remote destinations in these scripts.

## Validate through both HTTP and persistent rows

Against a fresh fixture run `python3 tests/bench-service/w7/probe.py
--port PORT --confirm-fresh-disposable-w7`. Stop the tested server, then
run the database observer against that same disposable instance in a
new local read-only session:
`psql -X -q -v ON_ERROR_STOP=1 -f tests/bench-service/w7/observe.sql > observed.csv`.
The observer commands must use the dedicated local database and
observer role. Prepare the expected sorted arrivals file:

```csv
id,outcome
10,confirmed
11,absent
12,absent
```

Run `python3 tests/bench-service/w7/audit.py --arrivals arrivals.csv
--observed observed.csv --output audit.json`. The analyzer independently
validates exact units in both rows, rejects orphan/duplicate/unexpected
keys, requires every confirmed key and prohibits expected rolled-back
keys. Sent requests with no reliable outcome are marked `uncertain`;
reconcile them against actual durable rows before reporting them, and
do not count them as on-time successes. The malformed and duplicate
probes share canonical key 10; row count and exact committed value
are checked once. For a separate fresh eight-arrival diagnostic,
use `w1.py --workload w7 --confirm-fresh-disposable-w7 --port PORT
--output new-file.json` and reconcile keys 0–7; do not rerun on the
same nonempty database.

## Sustained qualification

Use `w7/profile.json` with the shared W1 matrix planner. Positively
confirm the runner is targeting the correct disposable server before
sending any writes. W7 p99 ≤30 ms and failure <0.1% complement the
100 ms arrival deadline. Keep the same resource boundary as W2,
including separately measured database CPU/memory/active connections,
bounded admission and consistent durability policy. Use fresh measured
IDs in [0, 50,000,000) for every slot; use a distinct >=50,000,000
namespace for warmup with separately verified rows. Never reinitialize
the database during the sample. Retain the observer's raw captured CSV
and adapter flight log for every arrival, then add the verified result
of `audit.py` as `commit_audit` in each normalized sample. Classify only
an on-time verified 201 as `confirmed` for the reduction; classify late,
timed-out or disconnected possible commits as `uncertain`. Expected absent
means an application-approved no-write, not lack of an HTTP response.
A missing commit audit, missing DB resource evidence or an unexplained
outcome withholds the W7 ratio. Never use W7 alone as a general score.

Both endpoint sources compiled. The local development sandbox had
no PostgreSQL server/client or container runtime. The SQL scripts,
real transactions, rollback behavior and observation have **not** been
executed there. Offline audit tests use fixtures and supply no
performance, durability or PostgreSQL integration claim.

Every W7 sample's `database` object has the W2 accounting fields, plus
observed Booleans `fsync`, `full_page_writes`, `logged_tables` and
`synchronous_commit` (all must be true) and `isolation: "read committed"`.
Retain both server setting evidence and exact transaction statements.
The reducer checks that confirmed, absent and reconciled uncertain
arrivals sum to the phase's offered work.
