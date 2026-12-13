# Prepared worker compatibility check

This checks a small, supported HTTP request against both legacy v1
and the Linux experimental prepared-App host. It is strictly a
startup and wire diagnostic, not a paired capacity or latency result.

The experimental path is explicitly SHA-256-pinned and loopback
only. It uses a bodyless, validated serial App worker profile with
a bounded response and no outbound HTTP, TLS, SQL, auth environment
or other incompatible provider surface. Those constraints do not
match the feature set of the full v1 test image or the W3
outbound, scoped downstream workload. Do not silently drop needed
features or reuse the Java baseline to make these modes comparable.

Compile one identical image for both modes. Choose the small
exact /info wire shape first, or intentionally probe the full W1
reference image to see whether it is admitted:

```sh
build/neura build tests/bench-service/prepared/info.nra -o build/prepared-info.nvr
build/neura build tests/server/fixtures/test-server.nra -o build/w1-reference.nvr
build/neura build tests/bench-service/w3/fanout.nra -o build/w3-fanout.nvr
```

Use a host executable that includes the staged Linux opt-in route.
Pass the same binary for both modes to avoid build skew unless
you are explicitly checking compatibility across two known versions.
Launches use separate ephemeral ports on 127.0.0.1, bounded startup
and termination, three requests per ready host and no retries.
The exact W1 oracle still requires the expected method, query, peer,
and unique 16hex-8hex request ID. The minimal fixture removes extra
routes, **not** those wire requirements. Selecting the minimal
fixture does not qualify the original W1 benchmark. This does not
modify the v1 server or Java reference.

```sh
python3 tests/bench-service/prepared/check.py \
  --confirm-owned-loopback --fixture-kind w1-minimal-route \
  --v1-host build/neura-server-host --prepared-host build/neura-server-host \
  --w1-image build/prepared-info.nvr --w3-image build/w3-fanout.nvr \
  --output new-prepared-check.json
```

Switch to `--fixture-kind w1-reference --w1-image build/w1-reference.nvr`
for the original image. The report pins the host/image SHA for each
mode, rejects artifacts that changed during the check, distinguishes
a recorded startup refusal from a ready listener or timeout,
and retains bounded raw startup diagnostics. A vanished listener or
unsupported request ID is not reclassified as a passing response.
Exit 1 means the paired W1 wire contract was not shown. An optional
W3 image is only checked for startup admission: no W3 result claim
is made, even if the image binds someday. To claim W3 wire
compatibility, the opt-in mode must first support the same outbound
origins and scoped application semantics, then pass the existing
small W3 probe under the same conditions.

Record cold startup and individual request durations as diagnostics
only. No sustained generator or controller is involved. The report
never qualifies a throughput comparison, even when both hosts pass
the small response contract.

## Development evidence

A pre-fix opt-in binary admitted the minimal image and returned
three HTTP 200 responses with decimal IDs. The strict shared W1
checker rejected all three. With the canonical-ID implementation,
both v1 and opt-in passed all three strict observations using the
same minimal image. The unchanged full W1 image still starts in v1
and is refused before listening in this opt-in; the W3 image is also
refused before listening. No W3 result or production performance
claim follows from the startup diagnostic.

## External lifecycle observation

There is deliberately no admin listener or runtime metrics endpoint
on the prepared opt-in. With an already-approved local build and
the minimal image, collect a bounded observation:

```sh
python3 tests/bench-service/prepared/lifecycle.py \
  --confirm-owned-loopback --host build/neura-server-host \
  --image build/prepared-info.nvr --output new-lifecycle.json
```

The collector launches and owns one opt-in host, waits for its exact
readiness line and loopback bind, and validates at most twelve serial
requests. It records elapsed startup/first correct response,
external request counts, direct child PID generations and observed
rollover. Then it sends SIGTERM, observes idle keep-alive closure,
listener refusal, host exit and exact reaping of observed child
generations. It also checks for no remaining processes in the
session it created. A stopped or zombie process is not counted as
reaped. Where the kernel hides task child lists, use an explicitly
parent-scoped process listing. Protected child executable links can
remain unreadable; this is stated in the report, not weakened with
elevated inspection or a confinement change.

The report is a local mode-0600 artifact. It retains no raw bodies,
request IDs, headers, tokens, startup error text, or authority logs.
Only observable process and status summaries are recorded. A local
development probe passed nine of nine wire requests, saw a normal
worker rollover, and observed graceful shutdown and cleanup.
No archived commit attribution was asserted for that scratch build.

Only attach `--commit FULL_GIT_SHA` when independent build provenance
already binds that exact host executable to the revision. The Linux
release evidence index checks the report against the exact host and
image hashes. The observer never verifies internal request/queue
counters, an active drain state endpoint, an in-flight graceful
completion guarantee, full readiness instrumentation, diagnostics,
production telemetry or OpenTelemetry. None is promoted to M8
qualification by this narrow proof.
