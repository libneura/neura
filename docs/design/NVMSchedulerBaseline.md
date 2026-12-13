# NVM scheduler baseline and W1 reproduction

**M0 evidence, not qualification.** Two source snapshots inform this audit:
`ff7e996cccf542eac6f33688cec899d50181d936` (historical main) and
`4ec20eabdb2a51e173c7281e46344c9cec85cd62` (candidate). Neither snapshot dates
all the measurements it contains. A source comparison or a recalculation
from a published table is not a rerun. No Java service ratio follows from
these observations.

## What the snapshots establish

| Boundary | Source findings |
| --- | --- |
| Task scheduling | Both versions of `src/nvm/machine.cpp` use an ordered task map and a runnable deque in `Scheduler`. Parking moves the active frames into the task. The reference scheduler runs one task at a time on one thread. Calls and loop back edges are polls; the default quantum is 1,024 polls, not an elapsed-time guarantee. |
| Concurrency | `docs/lang/Concurrency.md` §§10, 12 and 16 distinguish overlapping I/O from isolated `Parallel.map` items. A map speedup is not evidence of ordinary parallel `spawn`. The described task validation targets Linux, not every buildable platform. |
| Compilation | `src/ir-optimization/inlining.cpp` declines its inlining pass when `uses_tasks` is true. C15 in `src/neura-ir/task_analysis.cpp` rejects native bindings with scheduler operations. Do not remove either check on the strength of a timing result. |
| Memory | `src/nvm/heap.hpp` names objects with increasing handles within one execution. The historical non-moving collector is not a concurrent shared-heap implementation. The candidate's experimental background release can move disposal of eligible **detached storage** onto a helper. Marking and removal of handles remain foreground work. |
| Driver | `src/nvm/driver.hpp` and `src/nvm/pending_requests.cpp` are unchanged between these snapshots. The driver starts no threads; `PendingRequests::check` rebuilds native waits and check records from the pending entries. The file-service and `neura.net.connect` name-resolution limits in §10.4 concern that task path, not every network provider. |
| Request isolation | Historical `src/server/server_host.cpp` runs a fresh worker per application request. The Linux zygote reads and verifies the image once before forking; this is not an exec and full reload per request. The host manages transport connections independently. |

The candidate defaults to one request per process **but permits reuse**.
`--worker-requests N` accepts 1 through 1,000,000. Above one it requires
nonzero `--ready-workers`. The worker must finish an assignment, dispose
of its VM and services and acknowledge recycling. This is sequential reuse
of a process with a fresh VM, not multiplexing suspended executions,
snapshot cloning, or persistent application state. It trades away the
per-request OS boundary. Keep this a separate trusted-code experiment;
do not silently switch isolation for either a baseline or a deployment.
See `docs/runtime/ServerHost.md`, “Reusing worker processes”.

For the plain Linux zygote host, the documented process bound is
S-1 + S-2 + 2: eight active slots, two ready workers, host and zygote
by default. Exited workers can hold slots until reaped. This bound is not
a CPU budget. The candidate defaults to **four** active slots per client
address when S-1 is eight. Thirty-two connections from 127.0.0.1 still
have one address. Record `--max-client-workers` separately; do not infer
eight concurrent executions from an eight-worker cap. This does not
establish which client limits applied to older published measurements.

## Historical evidence ledger

| Published observation | Interpretation and reproduction boundary |
| --- | --- |
| 3.87, `docs/Benchmarks.md`, “0.2.1-rc.3 at the long sizes” | Geometric mean of **Neura seconds / Java seconds** across 17 whole-process median pairs, including startup and loading. Recomputing from the printed seconds gives 3.8682. Neura took more time; this is neither 3.87× throughput nor a warmed backend measurement. Binary trees (6.249 / 0.357 s) warrants profiling, not a diagnosis of GC alone. |
| 3,922 responses/s, `docs/design/Backend030.md` B-S2 | Arithmetic mean of 4,872, 3,677 and 3,217 on a busy machine, 32 keep-alive connections, eight workers, closed loop. No 503s reported. Not sustainable open-loop goodput at a fixed p99. |
| 1.01–1.03 ms CPU/request, B-S2 | Host plus reaped-child CPU counters. Do not confuse with **1.01 ms median wall latency** at 500 arrivals/s in B-S1. Neither substitutes for measuring the entire service process tree. |
| 3.3 µs, `docs/lang/Concurrency.md` §12 | (5.50 − 4.84) s / 200,000 messages. Two channel operations and scheduling per message, **not** isolated one-way handoff or round-trip latency. |
| 7.6×, same section | Plain loop / eight-way map = 20.67 / 2.72. One-worker map / eight-worker map is 20.31 / 2.72 ≈ 7.47×. Use the latter denominator convention for scaling within a scheduler. |
| 0.43 KB, §10 | Approximate incremental peak RSS per parked task from (38.5 − 11.4) MiB / 65,535; includes a terminating trap. Not a guaranteed object size or a full memory budget. |
| 2,631 ms p99 and 2,703 ms p99.9, §12 | Burst of 2,000 tasks, spawn to finish including trace writes. Not HTTP p99; there is no untraced paired baseline in that table. |

For historical-method reruns, build the relevant revision in Release mode,
GPU disabled, and record its full SHA, CMake cache, SDK and runtime digests.
Use the matching script revision. With the executables in `build/`:

```sh
python3 scripts/bench-wall.py --long --runs 5
python3 tests/benchmarks/concurrency.py --neura build/neura
python3 scripts/bench-server.py --neura build/neura --host build/neura-server-host \
  --budget s2 --connections 32 --workers 8 --warmup 10 --seconds 30 --report s2.json
```

The wall comparison requires both `javac` and `java`; check all outputs
and preserve individual timings. For B-S2, repeat in three alternating
pairs with the original control (`686c8194`), using distinct output files.
For parked tasks run `tests/backend/task-chain.nvra` as in §10 with
1, 16,384 and 65,536 task limits, recording child peak RSS and checking
the expected limit trap three times per setting. Report any differences
in hardware, available revisions, tooling or workload. These procedures
do not establish a competitive rate.

## W1-smoke-v1: a loopback contract check

This small diagnostic tests the same `GET /info?n=INTEGER` request against
the repository's real Neura handler and a JDK 21+ HTTP fixture. The Java
handler refuses to return success unless dispatched on a virtual thread.
The JDK HTTP server is deliberately dependency-free, **not** the tuned
production Java framework required for qualification.

From the repository root, run the offline checks and build the two inputs:

```sh
python3 -B -m unittest discover -s tests/bench-service
mkdir -p build/w1
build/neura build tests/server/fixtures/test-server.nra -o build/w1/test-server.nvr
javac -d build/w1 tests/bench-service/Info.java
```

Start **one** server in a separate terminal, run its client below, then
stop it before starting the other. Use unused loopback ports. Do not
expose this test image to other systems.

```sh
build/neura-server-host --listen 127.0.0.1:18081 build/w1/test-server.nvr
# Or, separately:
java -cp build/w1 Info 18082
```

```sh
python3 tests/bench-service/w1.py --port 18081 --output build/w1/neura.json
python3 tests/bench-service/w1.py --port 18082 --output build/w1/java.json
```

Choose a new output path for each run. Defaults: eight scheduled arrivals
at ten per second across two HTTP/1.1 keep-alive lanes. No redirect or
retry. Each lane keeps its original schedule even when blocked. A slot
already past its deadline is recorded as expired, not silently dropped.
Socket timeout is per blocking operation; the 2 s diagnostic deadline
is checked separately from the scheduled arrival through body validation.
This deadline is **not** the proposed 2 ms W1 p99 objective.

The client checks 200, JSON media type, a bounded complete UTF-8 object,
exact method, numeric query echo, peer and a unique request ID. It
retains all terminal outcomes, including errors, in nearest-rank latency
percentiles. Client failure detection time is not a successful server
response time. Goodput divides correct, on-time responses by the larger
of the scheduled window and elapsed time through final drain. The CLI
exits nonzero on any failed slot. A zero exit confirms the wire contract
only. The client cannot observe server admission, verify scheduler
isolation, or establish that the generator has spare capacity.

## Before comparing sustainable rates

1. Freeze the workload, payloads, success oracle, protocol, isolation,
   connection policy, deadlines, error threshold and SLOs before sampling.
   W1 proposes p99 ≤ 2 ms and errors < 0.1% under normal load. Do not
   retroactively tune a profile. A revision requires rerunning both sides.
2. Use a maintained production virtual-thread framework and publish JDK,
   carrier configuration, collector, heap, flags and build. Record
   cold launch to ready and first correct response separately. Stabilize
   both services, including JVM compilation, before warm measurements.
3. Run each entire service tree in an equivalent fresh resource domain.
   Match physical-core affinity, topology, CPU quota and memory ceiling.
   Include workers, zygote, compilation, GC, reactors, brokers and daemons.
   Record throttling, CPU-seconds/success, peak and sustained physical
   memory without double-counting shared pages. Record idle and shared
   infrastructure costs. Do not charge the load generator to either side.
4. Use a calibrated, independent open-loop generator with spare capacity,
   not this bounded smoke client. Sweep rates, measure at least 15 minutes
   at each candidate sustainable point, repeat independently in alternating
   order and retain all raw samples. Reconcile offered, admitted, successful,
   rejected, incorrect, failed, timed-out and incomplete work with server
   counters. Include arrival backlog, latency tails, GC and queue delays.
5. Only divide eligible Neura goodput by eligible Java goodput. Withhold the
   ratio for missing equivalence, unstable queues, incomplete data or failed
   gates. No W1 result alone qualifies an aggregate, NPI or production release.

M0 remains open pending instrumented reruns, bottleneck ranking, finalized
workload profiles and a resource-matched Java baseline. Replay fixtures,
isolation review and production soak evidence are independent requirements.

The sustained W1 procedure is in `tests/bench-service/README.md` with
a frozen draft profile, alternating repeated run planner, cgroup v2
capture and fail-closed result reducer. Smoke output is not a supported
sustained input. The shared development sandbox did not expose a cgroup
v2 mount suitable for qualification, and no sustained comparison ran.
The sustained Java W1 candidate is the version-pinned embedded Tomcat
virtual-thread reference in that runbook, not the JDK smoke server.
The Tomcat reference passed a local wire smoke; it has no matched,
warmed throughput measurement yet.

## Historical diagnostic commands and non-equivalent measurements

From the repository root, run
`python3 tests/bench-service/historical.py --neura MATCHING_BIN --host MATCHING_HOST`
to print the historical commands without executing them. The frozen
source reference is `ff7e996cccf542eac6f33688cec899d50181d936`. The
published host test names its comparison build as `686c8194`; it does
not establish that this historical source SHA is the exact measured
candidate. The computational 3.87 ratio uses the documented
`v0.2.1-rc.3` tag. The scheduler observations in Concurrency §12 name
the fixture, run date, hardware and settings but no measured commit;
report that provenance gap rather than assigning them a later SHA.

- `channel-pipeline.nra` gives aggregate overhead of **two** channel
  operations and scheduling versus an arithmetic loop. A one-way
  handoff times publish to recipient resumption; a round trip times
  send through receipt of the reply. Neither isolated value can be
  recovered by dividing the pipeline delta. No such historical value
  is claimed.
- `parallel-primes.nra` compares isolated map workers, not ordinary
  multicore tasks. Report the same-run output and elapsed time for each
  mode and separate loop-relative from one-worker-relative ratios.
- `task-chain.nvra` checks parked tasks up to the configured task-limit
  trap. Sample Linux child `ru_maxrss` from the very same execution,
  including the trap, and distinguish a delta across task counts from
  physical attributable resident memory. Do not mix sampled `/proc`
  RSS, child `ru_maxrss`, and full service cgroup measurements.
- B-S2 is closed-loop with the old host configuration, not W1
  capacity or the North Star. Task-burst traced p99 and p99.9 are
  distinct from an HTTP service SLO.

`--parked-smoke` limits execution to eight tasks and a five-second
wall cap. It checks the trap and captures Linux child `wait4` peak
RSS in the same run, but is not an estimate per task or a rerun of
the historical hardware. This bounded check passed with the staged
development SDK; historical full-scale timings, independent handoff
and round-trip metrics, and controlled host load are still unverified.

The Linux prepared-worker [compatibility diagnostic](../../tests/bench-service/prepared/README.md)
verified the exact W1 response contract on a small shared bodyless
image. The full W1 historical fixture and W3 feature set remain
outside the opt-in model. This is not a new W1 reference or score.

### Bounded stock scheduler stage diagnostic

Use an already built explicit SDK; this never starts a daemon or service:

```sh
python3 tests/bench-service/reference_stage.py --neura /path/to/sdk/bin/neura --cpu 0 --runs 3
```

Choose an allowed logical CPU. The runner pins each direct child to that
CPU; it does not reserve the physical core or simulate resource
accounting. The unmodified 2,000-request scoped lookup fixture computes
a checked sum against the Python oracle, then runs separately with
tracing to count the full set of task lifetimes and 6,000 sends and
receives each. Build and fresh-process execution use separate timing
records; the latter includes process startup, image load, computation
and teardown, not just scheduler instructions. The trace's
spawn-to-completion interval includes application work and tracing
overhead, not exclusively scheduler or queue delay. The child resource
record is not total cgroup memory or resource use. The report pins the
SDK executable and adjacent compiler/runner where present, fixture,
built image and driver by digest; an SDK identifying its commit as
unknown does not become exact-source release evidence.

This exercises the stock scheduler only. `--parallel-workers` is a
worker setting for `Parallel.map`, not a mode selector for ordinary
`scope`/`spawn`. Do not compare a specialized native private qualification
fixture to this and call it one-worker parity, or divide the result
by any existing Java service result. The competitive leg still requires
the *same* ordinary application in both supported Neura scheduler
modes and the controlled Java service harness for equivalent work.
