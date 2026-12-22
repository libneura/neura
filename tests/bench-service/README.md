# W1 sustained comparison matrix

Build the test targets in a Linux Release SDK build with testing enabled,
then run the focused diagnostics:

```sh
ctest --test-dir build -L '^nvm-scheduler-diagnostics$' --output-on-failure
```

The label selects bounded scheduler, replay, local service, and
benchmark-accounting checks supported by the build. It does not run
matched sustained benchmarks, qualify scheduler modes, or replace the
full reference, replay, security and service conformance suites.

`w1.py` validates the wire contract with a few requests. It is not a
production load generator. `matrix.py` freezes a run plan, checks live
cgroup boundaries and reduces normalized observations from an independent
generator. It does not start services, create cgroups, send load or
qualify Java parity. The supplied JDK fixture is for smoke testing only.

## Freeze and start

Run on a dedicated Linux cgroup v2 host. Provision a finite CPU quota and
memory ceiling, with swap disabled, in separate delegated service and
generator cgroups. Enable cpuset controls and reserve disjoint physical
cores including SMT siblings. Benchmark on the same cores, CPU frequency
policy, isolation level and memory budget for both services. Verify that
ancestor caps and other activity do not introduce tighter limits; the
collector checks the supplied domains, not every ancestor's policy or
the scheduler placement of unrelated processes. Start each complete
service process tree inside its cgroup, before it spawns any workers.
Place the loopback generator in the second cgroup. The coordinator
should run outside both.

Choose a maintained virtual-thread Java framework and pin its entry
command, dependencies, Java release and warmup policy. Verify actual
virtual-thread use and W1 response parity. Keep Neura's isolation
explicit and comparable; record worker-start, request reuse, max-worker
and per-client caps. A single generator address may hit a per-client
cap even spread over many connections. Warm up both before any sampled
slot. Keep cold launch, readiness and first successful response as
separate observations. Recreate both cgroups before every slot so peak
memory covers only that slot's startup, warmup and run.

Save `settings.json` with nonempty string keys `neura_start`,
`java_start`, `generator_start`, `jdk`, `java_framework`,
`neura_revision`, `hardware`, `isolation` and `generator_method`.
Include flags, all required helper processes, source/profile/version
provenance, route/connection behavior, resource limits and a reproducible
calibration procedure. Pin immutable build artifacts (archives/manifests
can represent a set of files), the matching NVR and runner configuration.

```sh
python3 tests/bench-service/matrix.py plan --settings settings.json \
  --artifact neura=path/to/neura-build.tar \
  --artifact java=path/to/java-build.tar \
  --artifact generator=path/to/loadgen \
  --artifact image=path/to/test-server.nvr \
  --output manifest.json
```

Default grid: seven loads, three repetitions, alternating engine order,
900 seconds per slot after at least 120 seconds of warmup (10.5 measured
hours, excluding warmup/setup/drain). The proposed SLO is p99 ≤ 2 ms and
strictly less than 0.1% unsuccessful work. The individual request
deadline is 100 ms, distinct from the p99 gate. Fix versions, seeds,
payloads, queue-growth criteria, warmup and load profiles before recording any
results. If the rate grid cannot bracket a stable operating point for
both sides, freeze a new grid and rerun both; do not edit results afterward.

## Capture

Only send traffic to 127.0.0.1. Calibrate the actual generator with the
same CPU budget, arrival process, response parsing and connection
configuration against an independently verified low-cost control.
Require calibrated capacity ≥1.5× offered rate and keep p99 generator
dispatch delay ≤0.2 ms. A server that cannot accept load is not proof the
client lacks capacity: preserve separate admission, delivery and
generator dispatch counters. Retain the complete per-slot arrival and
terminal outcome stream plus server/generator configurations and queue
time series.

From outside both cgroups, capture just before the first measured
arrival and after the final measured response/deadline. Keep both root
processes alive through the second snapshot so PID membership can be
verified; complete capture no more than two seconds outside the
measurement and drain window. Include any controller overhead as
measurement uncertainty, not artificially subtracted CPU. Store
startup/warmup observations separately.

```sh
python3 tests/bench-service/matrix.py capture \
  --service-cgroup "$SERVICE" --service-pid "$SERVER_PID" \
  --generator-cgroup "$GENERATOR" --generator-pid "$LOADER_PID" \
  --output before.json
# Run the measured interval and drain without tearing down either cgroup.
python3 tests/bench-service/matrix.py capture \
  --service-cgroup "$SERVICE" --service-pid "$SERVER_PID" \
  --generator-cgroup "$GENERATOR" --generator-pid "$LOADER_PID" \
  --output after.json
```

Missing kernel controls, missing processes or shared physical cores
fail explicitly. The shared development sandbox did not expose a
readable cgroup v2 mount; no competitive run was attempted there.

## Reduce

Convert trusted load-generator evidence to a JSON array in manifest
slot order. Each entry includes:

- A copy of the slot's `id`, `engine`, `rate` and `repetition`.
- `artifacts`, rehashed against the manifest on the measurement host; raw
  files must also be archived for independent verification.
- Whole `before` and `after` objects from the host captures.
- `actual_warmup_seconds`, `generator_dispatch_p99_ms`,
  `generator_calibrated_rate`, `elapsed_with_drain_seconds`.
- `outcomes`, counting each scheduled arrival exactly once: `ok`, `late`,
  `incorrect`, `rejected`, `timeout`, `failed`, `incomplete`. Count
  `ok` only for correct and on-time complete responses. Keep admission
  counters and failures broken down in the raw archive.
- `latency_sample_count` and `p99_ms` over the full arrival population.
  Measure from scheduled arrival through the terminal outcome; for
  unobserved completions use at least the arrival-relative deadline,
  never zero. Retain full tails and designate failures separately.
- `queue_growth`: `true` for an unstable/growing queue, `false` only when
  the predeclared stability check passed, `null` if not measured.

```sh
python3 tests/bench-service/matrix.py reduce --manifest manifest.json \
  --samples observations.json --output comparison.json
```

Report the whole rate curve, not the ratio alone. The reducer withholds
the ratio on missing slots, invalid controls or generator headroom,
nonmonotone gates, or when either competitive point is unbracketed.
At a bracketed accepted rate it takes the smallest goodput across the
repetitions, including elapsed time through drain. It reports whole-tree
service CPU per success, throttled time and cgroup memory peaks.
Aggregate and publish cgroup timeseries, interval memory and uncertainty
separately. This reducer validates normalized inputs, not truth of
the adapter's data, production framework configuration, unrelated
process interference, application safety or other workloads. Review
raw artifacts and controls before making a competitive claim.

## Pinned Java virtual-thread reference

`TomcatInfo.java` uses embedded Apache Tomcat 11.0.30, the HTTP/1.1 NIO
connector and an actual Jakarta servlet. It uses Tomcat's internal
[`useVirtualThreads` executor](https://tomcat.apache.org/tomcat-11.0-doc/config/http.html)
and refuses successful application work if the request is not executing
on a virtual thread. It binds to IPv4 loopback only, serves one route,
and shares the JDK smoke fixture's response and input contract. Each
request computes its own response, including a unique ID. No database,
benchmark shortcut, caching, TLS or compression. This is a reference
for **W1 only**, not a framework comparison or enterprise suite.

Build using a full JDK 21+ with `javac`, shell, `curl` and `sha256sum`.
The build has no other dependencies or annotation-processing plugins.
Both exact transitive artifacts are listed with SHA-256 in
`tomcat.sha256`. Use a clean directory for each archived build:

```sh
sh tests/bench-service/tomcat-build.sh fetch build/w1-java
sh tests/bench-service/tomcat-build.sh build build/w1-java
java -version
javac -version
```

For competition, pin the exact distribution, update and build of a
maintained JDK 25 LTS, record its digest and command line, and reuse it
throughout the matrix. JDK 25 includes
[JEP 491](https://openjdk.org/jeps/491), reducing pinning at monitors.
The smoke environment used Debian OpenJDK 21.0.13.1. The Tomcat point
release and its dependencies are frozen for one evidence release;
change them only in an explicitly versioned baseline.

Example two-physical-core, 1 GiB service-domain profile (apply this
cgroup budget externally to the entire Java or Neura service, as
described above). Earmark two other physical cores for the generator.
Use the following command inside the service domain. The final
directory must exist and be empty.

```sh
instance=$(mktemp -d)
java -Xms512m -Xmx512m -XX:+UseG1GC -XX:ActiveProcessorCount=2 \
  -cp 'build/w1-java/classes:build/w1-java/*' TomcatInfo 18082 128 128 "$instance"
```

The last numeric inputs are HTTP port, maximum connections and listen
backlog. The documented profile uses 64 generator lanes without
pipelining; the per-connection request limit is disabled on the Java
side and the idle/read timeout is 5 s. Match the connection policy on
Neura or record a separate named profile. A bounded number of TCP
connections is not itself a general-purpose request queue bound.
The JVM's virtual-thread scheduler pool is left at its defaults.
Earlier versions of this command and of the W2-W10 commands set
`jdk.virtualThreadScheduler.parallelism` and `maxPoolSize` to 2. The caps
were removed as a precaution, since defaults cannot be called a handicap.
No effect was found when measured (W1, JDK 21, four fresh JVM starts
each: closed-loop peak and p99 at 46,000 requests/s did not differ). CPU affinity or the cgroup quota
bounds the service; GC, compiler, poller and server threads are charged
to the same budget. Heap size is not the physical memory limit. Do not
set Tomcat platform-thread `maxThreads` and assume it controls a
virtual-thread executor.

Run the low-rate wire check before taking any measurements:

```sh
python3 tests/bench-service/w1.py --port 18082 --output build/w1-java/wire.json
```

For a measured slot, warm each service independently at the offered
rate for at least the manifest duration. Predeclare a stability
criterion (for example, three consecutive equal-length warmup windows
with stable goodput, p99 and no increasing queue). Abort unstable
slots and report them; never include warmup, startup or an actively
compiling JVM window in the warm sample. Preserve JIT/GC diagnostics
and CPU time from the warm sample rather than moving them outside its
accounting. Startup is a separate result.

The independently versioned [W2 PostgreSQL read fixture](w2/README.md)
uses the same planner/reducer with a different profile. It must not be
combined with W1 into a score without a separately defined aggregate.

The separate [W3 fan-out fixture](w3/README.md) compares shared-deadline
handling against three bounded loopback origins and requires independent
downstream accounting before a ratio can be reported.

[W4 parsing and SHA-256](w4/README.md) uses seeded POST bodies, a
language-independent byte/digest oracle and a CPU/memory-matched
profile.

[W5 idle transport sockets](w5/README.md) reports a bounded no-traffic
epoch and checks original socket liveness, full-tree descriptor counts,
and cgroup memory when separate qualifying resources are visible.

[W6 overload and recovery](w6/README.md) freezes a continuous three-phase
run from a verified W1 baseline and separates goodput, explicit
shedding, uncontrolled losses and recovery evidence.

[W7 durable PostgreSQL writes](w7/README.md) requires matching transaction
and durability settings, an independently reconciled database result
per slot and a disposable local database.

[W8 authentication and authorization](w8/README.md) applies real HMAC
and tenant checks to ephemeral synthetic credentials. It accounts for
eligible data access and correct authentication/authorization denials
as separate decision classes.

[W9 chunked streaming](w9/README.md) verifies ordered payload blocks
and paced readers over loopback. Its matched profile requires
accounting for buffering, both reader classes and bounded cleanup.

[W10 mixed-service soak](w10/README.md) composes the synthetic routes on
one listener, with a bounded localhost smoke and a separately authorized
24-hour evidence plan and auditor, not a sustained traffic generator.

[Prepared worker compatibility](prepared/README.md) checks the
experimental Linux opt-in against the unchanged v1 wire contract.
A compatible minimal route is not a W1 or W3 throughput result.

The [Linux release evidence index](RELEASE_EVIDENCE.md) checks exact
commit, binary/SDK digests, deterministic and reference coverage, and
the full set of controlled W1–W10 receipts. It never emits a release or
performance headline.
