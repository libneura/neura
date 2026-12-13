# W2: PostgreSQL indexed read

Each service handles `GET /record?<id>` on the same HTTP/1.1 loopback
transport as W1. The query is a canonical decimal key in [0,65535].
Each valid request binds one parameter to
`SELECT points, balance FROM bench_w2.records WHERE id = $1::int4`
(`?` in JDBC), reads exactly one row and emits JSON integer fields
`id`, `points` and `balance`. No result caching, interpolation, computed
substitutes or server-side checking against the seed formula. The
loader validates the returned values independently using
`../record_contract.py`. Invalid routes/queries are non-successes,
and DB failures cannot become a 200.

## Disposable database only

Do not use a production or shared database. Provision one local,
loopback-only PostgreSQL 18.7 instance on an unused port, with password
authentication (SCRAM in `pg_hba.conf`). Do not reuse any existing role or
password. In an administrative psql session create a dedicated database
named `w2` owned by an administrative role, never by the application
role. Create `w2_reader` as a login with no role memberships or elevated
permissions, and set a throwaway password interactively with
`\password w2_reader`. Revoke PUBLIC database privileges and grant only
CONNECT to the reader:

```sql
CREATE ROLE w2_reader LOGIN NOSUPERUSER NOCREATEROLE NOCREATEDB NOREPLICATION NOBYPASSRLS;
CREATE DATABASE w2;
REVOKE ALL ON DATABASE w2 FROM PUBLIC;
GRANT CONNECT ON DATABASE w2 TO w2_reader;
```

Connect the **setup session** to `w2`, then apply `seed.sql` with
`psql -X -v ON_ERROR_STOP=1`. Setup is the only phase that writes rows.
Use independent database ACLs, not a claim that a read-only session
setting by itself enforces authorization. Setup gives
`w2_reader` usage of one schema and SELECT of one table, and configures
read-only defaults and a 1 s statement timeout. No credentials in
committed configuration, connection URLs, shell history or artifacts.
Pass `NEURA_W2_PASSWORD` from the disposable secret environment.

Preflight the indexed lookup plan, row count (65,536), schema/dataset
identity, and actual service connections using administrative
observation outside any measured window. Start only one W2 server
at a time. Use the same database instance (never run loads
concurrently), pooled connection ceiling (8), warm datasets,
server-side read privileges and request profile. Keep the same DB
memory/cores/connection settings, independent of both service and
generator allocations. Include database CPU and physical memory in
the result, not in just one side's budget. PostgreSQL network access
is limited to local loopback for this fixture.

## Building and running

From the repo root, with the PostgreSQL-enabled Neura host and a full
JDK available:

```sh
sh tests/bench-service/w2/build.sh fetch build/w2-java
sh tests/bench-service/w2/build.sh build build/w2-java
build/neura build tests/bench-service/w2/record.nra -o build/w2-record.nvr
```

Java keeps Tomcat and virtual-thread settings from W1. The reference
uses JDBC 42.7.15 and HikariCP 7.0.2 plus their locked runtime
dependencies. The pool admits up to 8 active and 64 waiting DB
requests, with a 1 s acquire timeout. It disables cross-request query
preparation via the driver's `prepareThreshold=0`. Neura uses the
native SQL pool; pin provider and record lease/reset/driver round
trips. Those differences are measured service behavior, not grounds
for silently changing budgets. With 64 generator lanes the additional
pool waiter cap is a safety fence, not a normal throttling goal.

```sh
# First endpoint, for its own run:
build/neura-server-host --listen 127.0.0.1:18081 --request-timeout 2 \
  --config "sql.w2.url=postgresql://w2_reader@127.0.0.1:${DB_PORT}/w2?sslmode=disable&connect_timeout=1" \
  --config sql.w2.password_env=NEURA_W2_PASSWORD \
  --config sql.w2.max_connections=8 --config sql.w2.max_waiting=64 \
  --config sql.w2.acquire_timeout=1 build/w2-record.nvr

# Second endpoint, after stopping the first:
java -Xms512m -Xmx512m -XX:+UseG1GC -XX:ActiveProcessorCount=2 \
  -Djdk.virtualThreadScheduler.parallelism=2 -Djdk.virtualThreadScheduler.maxPoolSize=2 \
  -cp 'build/w2-java/classes:build/w2-java/*' TomcatRecord 18082 128 128 "$(mktemp -d)" "$DB_PORT"
```

The diagnostic command for either port is
`python3 tests/bench-service/w1.py --workload w2 --port PORT --output new-file.json`.
It sends eight correctness checks, not a load test. For sustained tests
use the shared matrix planner with `--profile tests/bench-service/w2/profile.json`.
Pin the seed, NVR and provider/driver artifacts, PostgreSQL settings and
server commands. Put W1 and W2 results in separate manifests; report
each ratio separately. W2 proposes 10 ms p99, a 100 ms goodput deadline,
<0.1% failure and seven predeclared loads. Verify a fully warmed pool
and DB buffers, include all scheduled outcomes and account for DB
saturation separately. If any service or generator/DB resource gate
fails, do not use the point for an aggregate.

This checkout had no local PostgreSQL server, client, or container
runtime. There is no end-to-end W2 measurement or claim about runtime
performance; dependency/build and contract tests do not validate DB
connections or actual lease behavior.

For the matrix manifest, use artifact names `postgres`, `seed` and
`image` in addition to `neura`, `java` and `generator`. Add a nonempty
`postgres` settings record pinning the server configuration, separate
resource boundaries and connection policy. Every normalized sample
requires a `database` object with that same `settings` string,
`cpu_seconds`, `peak_memory_bytes`, `max_client_connections` and an
`eligible` Boolean. Set `eligible` to true only after the predeclared
DB headroom, isolation and resource checks pass; retain the raw
evidence. A missing or failed DB record withholds the W2 ratio rather
than treating an unmeasured dependency as free.
