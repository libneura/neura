# W8: authenticated and authorized synthetic records

W8 measures actual authentication and authorization inside the same
plain loopback HTTP/1.1 services as W1. It uses no production identity
provider, user accounts, session database or real secrets. It does not
benchmark TLS, OAuth/OIDC, login, real authorization infrastructure or
token rotation and replay protection. **Do not expose this fixture,
reuse its keys, or treat its custom W8 scheme as production auth.**

Each `GET /private?<id>` has one optional `Authorization` header
containing `W8 <principal>.<lowercase HMAC-SHA256>`. The key is distinct
for each synthetic identity (`alpha`, `beta`, `auditor`), generated as
32 random bytes for one comparison campaign. Each signature covers
the exact ASCII message:
`w8-v1\nGET\n/private\n<id>\n<principal>`. The server strictly parses
the input and checks the fixed-length HMAC with its constant-time
comparison API. Separately, the policy grants `alpha` even-key records
and `beta` odd-key records. `auditor` is recognized but not authorized
for private records.

- A correctly authenticated and authorized caller receives 200 and
  exact record JSON: `id`, `tenant`, and `restricted = 1 + id % 997`.
- Absent, malformed, duplicate or invalid credentials receive 401
  and the same toy challenge and non-sensitive error body.
- A valid signature with insufficient permission receives 403 and
  **no private record fields**.
- Malformed method, route or record key is rejected before authentication.

Both peers recompute HMAC on every well-formed attempt and perform
the same policy check. No pre-authenticated shortcuts, accepted fixed
tags, response caching, prevalidated permissions or weakened signature
comparison in one peer. Pin the JDK's JCA HmacSHA256 provider, Neura's
stdlib HMAC implementation, engine artifacts and execution flags.
Library internals can differ; this is an application comparison, not
isolated HMAC throughput.

## Local correctness

From the repository root with the normal W1 prerequisites:

```sh
sh tests/bench-service/tomcat-build.sh fetch build/w8-java
sh tests/bench-service/tomcat-build.sh build build/w8-java
javac --release 21 -cp 'build/w8-java/classes:build/w8-java/*' \
  -d build/w8-java/classes tests/bench-service/w8/TomcatPrivate.java
build/neura build tests/bench-service/w8/private.nra -o build/w8-private.nvr
synthetic_dir=$(mktemp -d)
python3 tests/bench-service/w8/probe.py create-keys --output "$synthetic_dir/keys"
```

The generator writes the synthetic keys only to a new mode-0600 file.
Never put keys, signatures or authorization headers into benchmark
reports, and do not log the received request authorization field.
Both services use that same test file. Keep it only for the active
campaign. Run services one at a time, with numeric loopback only:

```sh
build/neura-server-host --listen 127.0.0.1:18081 \
  --config-file "$synthetic_dir/keys" build/w8-private.nvr

# Separately, in the equivalent resource domain:
java -Xms512m -Xmx512m -XX:+UseG1GC -XX:ActiveProcessorCount=2 \
  -Djdk.virtualThreadScheduler.parallelism=2 -Djdk.virtualThreadScheduler.maxPoolSize=2 \
  -cp 'build/w8-java/classes:build/w8-java/*' TomcatPrivate 18082 128 128 \
  "$(mktemp -d)" "$synthetic_dir/keys"
```

For either port:

```sh
python3 tests/bench-service/w8/probe.py check --port PORT --keys "$synthetic_dir/keys"
python3 tests/bench-service/w1.py --workload w8 --port PORT --count 20 \
  --synthetic-w8-keys "$synthetic_dir/keys" --output new-file.json
```

The probe includes tenant-specific allows/denials, a valid identity
without grants, missing/duplicate credentials, an altered tag, unknown
identity and a signature bound to a different key or identity. It is
not a statement about overall production authentication security.
The mixed fixture counts sixteen authorized, two authentication-denied
and two authorization-denied arrivals per twenty. Both runtime
endpoints compiled and passed the small isolated loopback checks.
No controlled performance measurements have been made.

## Sustained qualification

Plan with `w8/profile.json` using the shared matrix. Pin the synthetic
algorithm and authorization cases, not the actual secret file, in
the nonempty `auth` settings field. Require `workload` and `image` digests
in addition to the engine/generator artifacts. Use the same
HTTP/keep-alive profile, service/generator resource caps (including
all required workers and helper threads), seed, class mix and cache
policy. Prepare/sign fixture requests in the separately measured
generator budget, retain scheduled-arrival times and never place
that work in just one service's resource domain.

Correct 401 and 403 responses count as **correct policy decisions**,
not successful data access. Report authorized goodput, authentication
denials and authorization denials separately. `auth_decisions`
observations contain `allowed`, `unauthenticated` and `forbidden` objects;
each records `offered`, `correct`, `incorrect` and arrival-relative
`p99_ms`. Include failed outcomes for every class and reconcile class
counts with total offered, correct and incorrect outcomes. Missing or
incorrect policy responses must not be reclassified as successful
denials. Freeze <0.1% failed work and p99 ≤10 ms **in each class and
overall**, 100 ms absolute deadline and zero wrong policy responses to
qualify. Correct-on-time load shedding can still appear in raw
reports but doesn't count as a policy decision. Do not infer
general-purpose NPI or authentication capability from this single
synthetic benchmark.
