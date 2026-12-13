# W1 sustained comparison matrix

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
