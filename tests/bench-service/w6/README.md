# W6: overload and recovery

W6 sends the W1 HTTP/1.1 JSON workload through three consecutive
phases on one warmed server. There are no external services, pauses,
server restarts or unreported retries. Run only on isolated loopback
against infrastructure you control.

1. **Stable:** 60 s at floor(0.8 × measured W1 sustainable goodput).
2. **Overload:** 60 s at ceil(2 × the same sustainable goodput).
3. **Recovery:** 60 s back at the stable rate. Immediately lower the
   scheduled offer; don't first wait for overloaded work to drain.

Rates are specific to each engine's verified, bracketed W1 goodput.
This is an overload-resilience test at equivalent utilization, not a
same-absolute-offer Java throughput ratio. Compare both curves and
report both fixed offered rates alongside measured goodput.

## Freeze a plan; keep the load generator separate

First qualify a matching W1 manifest and raw normalized observations
on a dedicated Linux host. The W6 planner reevaluates that evidence
and refuses missing, invalid or unbracketed points. It freezes W1
manifest and sample digests, matching resource-domain identity,
both engines' artifact digests and per-phase rates. Do not move the
test to different cores, memory limits, JDK, ingress settings or
isolation mode. If you change them, rerun W1 before W6.

```sh
python3 tests/bench-service/w6/overload.py plan \
  --w1-manifest w1-manifest.json --w1-samples w1-observations.json \
  --output w6-plan.json
```

The profile caps offers at 32,000 arrivals/s and six million attempts
per engine. Use one independent, verified open-loop generator with
the same connection policy and adequate spare capacity even at
the overload rate. Keep the exact load plan running in consecutive
phases without resetting transport connections. No automatically
injected traffic is needed to produce or evaluate a plan. Use fixed
listener/queue/admission limits and archive the configurations.
Never increase daemon queues, drop semantically correct application
work or count client-generated overload responses as service
rejections just to satisfy the gate.

At each boundary record before/after counters from the live service
and generator cgroups, with no more than 20 ms gap between snapshots.
Do not stop load for a resource capture; reuse the shared boundary
snapshot when possible. Charge all service workers, reactor threads,
zygote, JVM compiler, GC and host processes. Record memory peak,
CPU and throttling, server queue/load counters and process
init/restart observations. Do not use a concurrent workload or run
W6 in the shared development sandbox; its cgroup controls could not
be verified.

## Outcomes and recovery

Record every scheduled arrival once. Validate W1 JSON and ID;
correct, completed, on-time work alone is goodput. Count 429 or
503 as a controlled rejection only if **the server** wrote it.
Distinguish late successes, incorrect payloads, timeouts,
transport/application failures and incomplete arrivals. Count an
outcome against its scheduled phase even if the result arrives in a
later phase. Count one latency per offered slot using scheduled,
not dispatch, time. If the completion is unavailable, record at
least the 100 ms deadline. Preserve raw timing and outcomes.

Normal steady state has the W1 gates (p99 ≤2 ms, <0.1% errors).
Overload needs correct results, p99 ≤100 ms across all arrivals,
evidence of prompt 429/503 (rejection p99 ≤25 ms), <1% combined late,
incorrect, timeout, failed and incomplete work, and goodput not less
than 80% of the prior W1 sustainable capacity. The queue must be
bounded and not tend upward; OOM and service restart invalidate a
run. A service that simply refuses everything or silently drops
connections does not pass. If no explicit rejections occur at the
planned load, report the observed load curve rather than calling
it demonstrated overload handling.

Recovery is evaluated with one-second scheduled-arrival bins.
Within five seconds after the rate change, the W1 gates must be
restored continuously through the end of the phase, with at least
five healthy bins. Initial transient losses remain visible in the
aggregate recovery row; it has a 100 ms p99 safety ceiling and
no incorrect work. A brief healthy interval followed by collapse
does not pass.

The reducer accepts a normalized JSON array of three rows per
engine. Use the common W1 matrix observation fields, copying each
planned slot identity plus `phase` and recording `server_restarts`
(including worker-pool host/JVM restarts; normal Neura per-request
worker lifetimes are not restarts). All phases reuse the same
cgroup inodes and paths. Set `elapsed_with_drain_seconds` to the
planned interval; per-phase goodput is credited arrival outcomes
per interval, not instantaneous completion rate. Drain only at
the end of the run; preserve outcomes by arrival and include full
CPU accounting. Supply `rejection_p99_ms` for overload and
`one_second_arrival_bins` for recovery. Each bin includes zero-based
`second`, complete `outcomes`, `latency_sample_count` and `p99_ms`.
Keep all raw events and metadata so another reviewer can reproduce
the normalization. The evaluator cannot verify fabricated or lost
raw evidence.

```sh
python3 tests/bench-service/w6/overload.py evaluate \
  --plan w6-plan.json --engine neura --samples w6-neura.json \
  --output w6-neura-report.json
```

## Tiny loopback diagnostic

Start either pinned W1 reference or the Neura W1 fixture as documented
in the parent runbook. Then:

```sh
python3 tests/bench-service/w6/overload.py smoke --port PORT --output new-smoke.json
```

This is 24 arrivals total (eight each at 10/20/10 arrivals/s), two
sequential keep-alive lanes, and no public destination option. It
exercises the response oracle and per-phase outcomes only. It does
not attempt real overload, measure recovery capacity or qualify
production behavior.

## Authorized continuous driver

`run.py` runs only the known W1 response contract at an explicitly
confirmed, owned numeric loopback port. Reuse a qualified W1 domain
and generate a fresh W6 plan with the planner above. The plan freezes
the precise sequence, connection count and W6 driver checksum.
This is separate from W10's 24-hour driver; the two share the
single-owner bounded raw journal and read-only inspection,
not interchangeable request streams.

A short diagnostic runs exactly 24 arrivals across the same phase
transitions (10/20/10 offers/s) on at most four sockets:

```sh
python3 tests/bench-service/w6/run.py smoke --engine neura --port PORT \
  --confirm-owned-loopback --output new-smoke-journal
```

The short diagnostic retains the 100 ms per-arrival deadline so
timeouts and generator backlog remain visible. A slow shared host can
miss that deadline even at low offer rates. Neither a clean result
nor captured misses in this smoke qualify a real overload run.

For a **controlled** 180-second warm run, put the generator process in
its own finite CPU/memory cgroup with physically separate cores, and
provide the Neura/Tomcat root PID and resource domain. Launch the
reference with an explicit IPv4 listener (for Java use
`-Djava.net.preferIPv4Stack=true`). Start the driver with a new output
directory and an absent start file:

```sh
python3 tests/bench-service/w6/run.py run --engine neura --port PORT \
  --confirm-owned-loopback --authorize-controlled-overload \
  --plan w6-plan.json --service-pid "$SERVER_PID" \
  --service-cgroup "$SERVICE" --generator-cgroup "$GENERATOR" \
  --start-file new-start.json --output new-w6-journal
```

It checks exact live CPU/memory budgets, boot topology, PID ownership,
and the specific 127.0.0.1 listener. No traffic is sent until the
controller reads `armed.json` and explicitly authorizes this nonce,
port and plan SHA using an atomically created JSON start file with
`measurement_start_ns` on the same host monotonic clock, 0.25–30 seconds
ahead. Only do this once the load generator has been calibrated,
application warmed and resource/generation monitoring is ready. The
driver verifies root process generation at phase starts and at drain.
Sustained maximums are 32,000 offers/s, 6,000,000 arrivals, the pinned
W1 connection count (up to 64), a 100 ms arrival deadline, 1 KiB
decoded response body, bounded wire data, and a 4 GiB raw disk cap.
The three phases share the same keep-alive lanes; a lost lane can
reconnect only for a **new** scheduled arrival. An occupied lane or
expired dispatch creates an explicit incomplete record, not a retry
or delayed offer. A writer stall or cancellation yields partial
evidence; the same epoch cannot restart.

Keep external cgroup and queue measurements. Reuse a phase-boundary
capture as the prior phase's after and next phase's before, no drain
or pause between offered phases. The normalizer verifies captures
within 20 ms of the boundaries, and the unchanged W6 evaluator
requires full measured intervals. The controls JSON contains
`service_generation` (from an independently observed root PID start
tick) and `phases` keyed by stable, overload and recovery. Include
`before`, `after`, `actual_warmup_seconds`,
`generator_calibrated_rate`, `queue_growth` and `server_restarts` in
each phase. Verify queue growth and process generation for the full
epoch, not by copying the driver's endpoint observations. Keep raw
controller evidence; the driver does not invent queue measurements.

```sh
python3 tests/bench-service/w6/run.py inspect --directory new-w6-journal
python3 tests/bench-service/w6/run.py normalize --engine neura --plan w6-plan.json \
  --directory new-w6-journal --controls measured-controls.json --output observations.json
python3 tests/bench-service/w6/overload.py evaluate --engine neura --plan w6-plan.json \
  --samples observations.json --output w6-report.json
```

Normalization checks the raw checksum, exact per-phase arrivals,
same-generation evidence, confirmed server 429/503, unique valid JSON
identities, arrival-based timing and per-second recovery bins. The
original overload and recovery gates remain in force. Inspection is
read-only and cannot launch or resume a run. No controlled large
or cgroup-qualified overload comparison has been run here.
