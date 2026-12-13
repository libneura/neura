# W10: fixed-offer mixed-service soak

One service listener composes the actual W3, W4, W8 and W9 routes
plus a W1-style JSON identity read. Twenty arrivals consist of seven
light reads, five authenticated tenant reads (W8's 80/10/10
allow/challenge/forbidden submix), four parse/hash POSTs, three
downstream fan-outs and one 128 KiB chunked stream. The first cycle
each hour replaces one normal fan-out with a deterministic downstream
failure (502) or application deadline (504), on alternating hours.
Streams alternate between fast and paced readers. Correctly returning a
planned 401, 403, 502 or 504 is a verified outcome, not a successful
application data response.

This is the **request-isolated Neura host** and a persistent Tomcat
reference. It does not demonstrate one long-lived Neura VM with shared
globals, recovery that preserves state, ordinary tasks on multiple
workers, shared-service collector behavior, or deterministic
record/replay across service lifetimes. The fixture also does not
substitute fake DB results for untested W2/W7 database operations.
Do not treat a passing HTTP mix as complete enterprise qualification.

## Local wire check

From the repository root, using a full JDK and the pinned dependencies:

```sh
sh tests/bench-service/tomcat-build.sh fetch build/w10-java
sh tests/bench-service/tomcat-build.sh build build/w10-java
javac --release 21 -cp 'build/w10-java/classes:build/w10-java/*' \
  -d build/w10-java/classes tests/bench-service/w3/TomcatFanout.java \
  tests/bench-service/w4/TomcatDigest.java tests/bench-service/w8/TomcatPrivate.java \
  tests/bench-service/w9/TomcatStream.java tests/bench-service/w10/TomcatMixed.java
build/neura build tests/bench-service/w10/mixed.nra -I tests/bench-service -o build/w10-mixed.nvr
fixture=$(mktemp -d)
python3 tests/bench-service/w8/probe.py create-keys --output "$fixture/keys"
```

Run the three-service W3 fixture with
`python3 tests/bench-service/w3/downstream.py` in a separate terminal.
Set `P0 P1 P2` to the three printed ports in order. Use only ephemeral
synthetic keys and numeric loopback; stop servers and remove the
mode-0600 key file after use.

```sh
build/neura-server-host --listen 127.0.0.1:18081 --config-file "$fixture/keys" \
  --allow-http-client="http://127.0.0.1:${P0},http://127.0.0.1:${P1},http://127.0.0.1:${P2}" \
  --config "w3.port0=$P0" --config "w3.port1=$P1" --config "w3.port2=$P2" build/w10-mixed.nvr

# Separately:
java -Xms512m -Xmx512m -XX:+UseG1GC -XX:ActiveProcessorCount=2 \
  -Djdk.virtualThreadScheduler.parallelism=2 -Djdk.virtualThreadScheduler.maxPoolSize=2 \
  -cp 'build/w10-java/classes:build/w10-java/*' TomcatMixed 18082 128 128 \
  "$(mktemp -d)" "$fixture/keys" "$P0" "$P1" "$P2"
```

For either port, run
`python3 tests/bench-service/w10/probe.py --port PORT --keys "$fixture/keys"`.
Each runtime compiled and passed 22 fixed wire cases, including both
injected faults and both reader modes. The probe makes one loopback
request at a time. It does not measure service capacity or retention.

## Dedicated opt-in 24-hour campaign

The frozen profile offers 10 arrivals/s for 86,400 measured seconds
(864,000 slots), after 120 seconds of warmup. Each planned connection
serves one request; no retries, no collapsed or replaced slots.
An independent open-loop generator must use the exact request and
oracle sequence in `../mixed_contract.py`. Paced readers pause 15 ms
after each 32 KiB, excluding the last block, with no concurrent
prefetch. Keep generator, downstreams and service separately pinned
to disjoint physical cores, finite CPU and memory budgets and zero
swap. Verify requester and downstream spare capacity, preserve full
application, helper and kernel socket accounting, and use the same
peer inputs, profiles, readiness probes and resource controls. Run
each engine in isolation. Do **not** run a 24-hour test on the shared
development sandbox; it does not expose qualifying cgroup controls.

```sh
python3 tests/bench-service/w10/soak.py plan --authorize-controlled-24h --engine neura \
  --settings settings.json --output neura-plan.json \
  --artifact neura=neura-bundle.tar --artifact java=java-bundle.tar \
  --artifact image=build/w10-mixed.nvr --artifact workload=workload-oracles.tar \
  --artifact generator=calibrated-loadgen --artifact downstream=downstream-fixture.tar \
  --service-cgroup "$SERVICE" --service-pid "$SERVER_PID" \
  --generator-cgroup "$GENERATOR" --generator-pid "$GENERATOR_PID" \
  --downstream-cgroup "$DOWNSTREAM" --downstream-pid "$DOWNSTREAM_PID"
```

The planner only checks controls and writes configuration, never sends
load. Provide nonempty `launch`, `hardware`, `pacing`, `queue`,
`isolation`, `cold_probe`, and `shutdown` settings. Record commands,
physical resource budgets, observable queue source, cold validation
and drain. Preserve actual process policy differences; do not call them
equivalent lifecycle semantics. Start independent startup/readiness
observation before launch, take first successful validated response
separately, and sample readiness and all process/queue metrics after
warmup. Pin results against the actual deployed commands and binaries.

Take 1,441 domain snapshots every 60 s including start and end,
within 2 s of each due time. Use actual observed readiness and
queue depth from the predeclared source. Never submit zero for an
unobservable queue; preserve raw evidence and report the gate
unavailable if the implementation cannot expose it.

```sh
python3 tests/bench-service/w10/soak.py gauge --plan neura-plan.json \
  --due-second "$DUE" --queue-depth "$MEASURED_QUEUE" --queue-source "$PINNED_QUEUE_SOURCE" \
  --ready --output gauge.json
```

The audit checks precise coverage, exact fault outcomes, queues/readiness,
zero wrong outputs, p99 ≤200 ms and failure <0.1% by class and
15-minute window. Domain gauges include charged physical memory,
CPU/throttling, descriptors, process counts and OOM events. Compare
the second-hour and last-hour medians with a +64 MiB, +16 FD and
+8 process retention allowance, and keep absolute peaks. This cannot
rule out a leak slower than those allowances.

## Raw evidence contract and reports

Keep arrival, periodic gauge and lifecycle streams as one JSON
object per line. Provide `run.json` with `engine`, `profile_sha256`,
`artifacts`, `boot_id`, `generator_calibrated_rps`,
`ready_and_first_oracles_passed`, and absolute monotonic timestamps
`cold_launch_ns`, `ready_ns`, `first_correct_ns`,
`measurement_start_ns`, `measurement_end_ns`, `drain_end_ns`.

- Arrivals are ordered by `slot` and include `case`, `due_ns`,
  `dispatch_ns` or null, `terminal_ns`, `outcome`, `status` and
  `oracle_passed`. Retain `response_id` for W1-style reads and
  `verified_payload_bytes` for streams. Status categories are
  `correct`, `rejected`, `timeout`, `failed`, `cancelled`,
  `incomplete`, `incorrect`, and `late`. Rejection means a
  server-sent 429 or 503. Keep error evidence and all due slots
  including unissued ones. Archive redacted raw verifier evidence,
  never synthetic keys or authorization headers.
- Gauges use all fields from the sampler; do not rewrite missing
  cgroup data, root identity, queue readings or readiness.
- The independent lifecycle observer logs each domain's
  `event` (start/stop or restart/failure), `domain` (service,
  generator, downstream), `pid`, `monotonic_ns` and `exit_status`
  on termination. A restart, missing event or early/abnormal
  termination invalidates the run. Neura normal per-request worker
  exits are not service root restarts.

```sh
python3 tests/bench-service/w10/soak.py audit --plan neura-plan.json \
  --run run.json --arrivals arrivals.ndjson --gauges gauges.ndjson \
  --lifecycle lifecycle.ndjson --output neura-report.json
python3 tests/bench-service/w10/soak.py pair --neura-plan neura-plan.json \
  --neura-report neura-report.json --java-plan java-plan.json \
  --java-report java-report.json --output paired.json
```

The auditor hashes supplied evidence and rejects missing coverage;
it cannot validate unobserved or fabricated telemetry. Pairing
requires matching artifact/profile digests, service/generator/dependency
budgets and hardware settings. The output contains no W10
throughput ratio, Java parity, NPI or production-readiness claim.
