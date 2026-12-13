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
each engine in isolation. Start fresh service, downstream and generator
processes for the second engine only after all three from the first have
stopped. Reusing a PID is only valid if its Linux start ticks differ.
Do **not** run a 24-hour test on the shared development sandbox;
`/proc/self/cgroup` can say `0::/` even if neither the cgroup2 mount
nor the CPU topology needed for validation is visible.

### Runner preflight and go/no-go

Use an already-authorized dedicated Linux host. These are checks, not
instructions to raise limits, mount filesystems, or change an isolation
policy. Under the exact identity that will observe the run:

1. Check the cgroup2 mount and the CPU topology:
   `findmnt -n -t cgroup2 -o TARGET`; for every CPU in each
   `cpuset.cpus.effective`, verify
   `/sys/devices/system/cpu/cpu<N>/topology/thread_siblings_list`
   is readable. Use three distinct, nonnested domain cgroups pinned to
   disjoint physical cores including SMT siblings. Place the controller
   and unrelated services outside those allocations. Allocate Java's
   active processors and carrier settings to match the service profile;
   don't run the two engines concurrently.
2. Use fresh accountable cgroups; record the parent hierarchy and check
   no tighter inherited CPU, memory or PID limit undermines the stated
   budget. In **each** run domain, verify finite positive `cpu.max`,
   `memory.max`, and `pids.max`, zero `memory.swap.max`, and readable
   `cpu.stat`, `memory.current`, `memory.peak`, `memory.events`,
   `pids.current`, `pids.events`, and `cgroup.procs`. Pin the root
   PID to the named domain. Inspect `/proc/<pid>/limits` and confirm
   descriptor headroom for both endpoints and the three listeners.
   Account kernel tasks including threads separately from process and
   descriptor counts. Independent observer access to each named root,
   owned listener and cgroup member descriptor count must be available
   without weakening the service's isolation. Missing access is a stop.
3. Verify space for the driver's 512 MiB raw journal cap plus its
   1 MiB reserve and additional independent lifecycle/gauge evidence;
   preserve the first run before starting the second. Pin exact source,
   built Neura host/SDK, binary image, JDK/Tomcat dependency lock,
   launch arguments, and workload and driver hashes. Use only synthetic
   credentials. Check the W10 local wire cases on both deployments,
   and the separate W2/W3 prerequisite checks below. Require independent
   measured generator/downstream headroom and actual readiness and queue
   gauges; a guessed zero from a private or unavailable queue is a stop.
4. Prove the complete observation path in a short diagnostic on the same
   runner (startup, first valid response, sampled metrics, exact
   parent/child tracking, drain and evidence writing). Keep it explicitly
   outside qualification. Once authorized, use fresh plans, cgroups and
   process generations, then collect the complete 24 hours and audit
   them before switching engines. A limit-hit increment, resource drift,
   missing records, unexpected failure or restart is not a passing soak.
   Preserve the failure receipts and logs; never stitch epochs together.

Use `python3 tests/bench-service/w2/preflight.py controlled --help` for
the independent W2/W3 resource and matched diagnostic requirements.
W2 needs a real disposable PostgreSQL service and W3 needs its local
downstreams. These tests cannot be substituted by W10, and a passing
W10 request-isolated comparison does not qualify the planned persistent
parallel runtime. Verify that the exact proposed release configuration
provides the required lifecycle, isolation, queue and failure controls
before attempting production qualification. Two serial W10 runs are
already more than 48 hours including warmup, independent readiness,
and drain; the 24-hour production service soak can't be compressed.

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
CPU/throttling, descriptors, process counts, kernel task count and
PID-limit and OOM events. The finite kernel task limit must hold from
plan through final sample and match for each engine. An increment or
reset of `pids.events:max` invalidates the run. Compare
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
  --run run.json --started new-journal/started.json --completed new-journal/completed.json \
  --arrivals new-journal/arrivals.ndjson --gauges gauges.ndjson \
  --lifecycle lifecycle.ndjson --output neura-report.json
python3 tests/bench-service/w10/soak.py pair --neura-plan neura-plan.json \
  --neura-report neura-report.json --java-plan java-plan.json \
  --java-report java-report.json --output paired.json
```

The auditor requires sustained-mode start and completion from the same
fresh driver epoch and exact plan, matches its frozen time window and
limits, and recomputes the original raw journal SHA-256, length and
outcome counters while reading the rows. Do not normalize those arrival
lines before audit. Earlier loose evidence without both receipts is
diagnostic only. This consistency gate is not trusted attestation:
it cannot validate unobserved or fabricated telemetry. Pairing
requires matching artifact/profile digests, service/generator/dependency
budgets and hardware settings, disjoint lifecycle windows, and fresh
process generations. The output contains no W10
throughput ratio, Java parity, NPI or production-readiness claim.

## Bounded open-loop driver

`drive.py` is the single-owner W10 generator. It only connects to the
explicitly confirmed target at **127.0.0.1**, not DNS names, arbitrary
addresses, external dependencies, redirects or ambient proxies. It opens
one HTTP/1.1 connection per scheduled request. The sustained driver pins
this exact generator source as the plan's `generator` artifact; pin the
imported case/oracle modules in the workload bundle too. Its receive loop
has no background socket reader during paced pauses.

First run the correctness probe above. A secondary **short-only** check:

```sh
python3 tests/bench-service/w10/drive.py smoke --port PORT --keys "$fixture/keys" \
  --confirm-owned-loopback --output-dir new-smoke-journal
```

The journal preserves 22 scheduled results, including both deliberate
fault modes and reader modes, at 10 offers/s and a maximum of four live
sockets. This is not a W10 sustained evidence stream. The measurements
from that mode must not be fed to a 24-hour audit.

### Explicit start handshake

Only use the following on a dedicated, authorized Linux host, after
provisioning the three accounted cgroups and agreeing to the 24-hour
run. The Java listener must use IPv4 sockets (use
`-Djava.net.preferIPv4Stack=true`); the driver verifies a unique
127.0.0.1 listener owned by the actual planned service PID using procfs.
The sustained driver is not enabled by smoke mode or the presence of
a plan file alone. Its hard bounds are the exact 10/s, 86,400-second
offer window, one-second deadline from each scheduled arrival, at most
64 simultaneously live request sockets, 128 pending ordered results
plus the bounded disk queue, 8 KiB per outgoing request, 160 KiB
per inbound HTTP response on the wire, 16 GiB inbound/4 GiB
reserved outbound total and 512 MiB raw disk. It stops collecting
a run if the send/drain/disk-finalization window cannot complete
within two seconds after the scheduled interval. It does not
automatically extend a run to make its sample count look complete.

1. Start the already-validated application service and downstream
   in their pinned CPU, memory and process domains. Observe readiness,
   first valid response and independent control/calibration with live
   monitors; carry out the prescribed warmup before authorizing the
   measured start.
2. Start this process in the **generator** cgroup, with a new empty
   output directory path, absent plan file path and absent start file
   path. The command waits for the remaining setup, without requests.
   Each waiting phase is bounded at ten minutes.

   ```sh
   python3 tests/bench-service/w10/drive.py run --port PORT --keys "$fixture/keys" \
     --confirm-owned-loopback --authorize-controlled-24h \
     --plan planned.json --start-file new-start.json --output-dir new-journal
   ```

3. Read `new-journal/prepared.json`, take its **actual** PID, and
   create `planned.json` using the W10 plan command above. Use
   `--artifact generator=tests/bench-service/w10/drive.py`.
   The driver checks all three live cgroup domains, PID generations,
   resources, pinned plan and listener ownership and then publishes
   `new-journal/armed.json`. A different process cannot resume the
   old plan by presenting only an old file.
4. Have the controller create `new-start.json` **atomically** only
   after it observes the current `armed.json` and all gates. Include
   that file's `nonce`, `plan_sha256`, `port` and a
   `measurement_start_ns` on the same host's monotonic clock, from
   0.25 to 30 seconds ahead. Align the gauges and lifecycle journal to
   this timestamp. The driver opens no socket before its own scheduled
   arrival. A stale/mismatched authorization does not start traffic.
5. Keep periodic gauges, readiness, process transitions and cold-start
   evidence as described above; the driver writes arrivals only. Align
   the normalized run JSON's measurement start/end/drain timestamps
   to `completed.json` after verifying the actual capture and echo
   its exact frozen metadata. The journal uses absolute
   `due_ns`, `dispatch_ns`, `terminal_ns` and first observed payload
   timestamp, plus the full status and bounded, independent oracle
   outcome. Saturated socket admission or expired dispatch becomes
   an explicit incomplete slot, not a postponed or reoffered request.
   Preserve all records for the audit, including controlled rejection,
   timeout, failed and late statuses. Counters include bytes read and
   outbound bytes *reserved* (partially sent data after disconnect is
   not reported as an exact transmission total).

A bounded single writer appends ordered NDJSON and periodically
flushes/fsyncs; it never holds the entire run in memory. A slow disk can
delay dispatch, which is visible as lateness rather than hidden by a
closed-loop schedule. SIGINT/SIGTERM cancels pending I/O and closes live
sockets; evidence may end at the durable prefix. A failed or interrupted
run has no complete marker. Preserve the incomplete journal rather than
joining it with a later measured epoch.

```sh
python3 tests/bench-service/w10/drive.py inspect --directory new-journal
```

Inspection is the **only** resume operation: it reads and bounds-checks
the durable prefix, validates a matching checksum when available, and
does not modify the journal, reopen sockets or resume measurement.
Use a fresh plan, nonce and directory for any new run.

The raw journal uses the same scheduled/dispatch/terminal accounting
boundary as the W1 matrix and W6 recovery tools. In a supported
normalizer, W10's on-time `correct` can become `ok` only when that
workload's oracle accepts the response; do not treat all HTTP 4xx/5xx
as successes. Incomplete slots, late completions, and server-sent
429/503 remain distinct. This driver implements only W10's frozen
case/rate sequence; it cannot be repurposed as a W6 load run or a
general-purpose traffic generator.
