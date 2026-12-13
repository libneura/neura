# W9: chunked response streams and paced readers

`GET /stream?<blocks>` returns 1–2,048 blocks of exactly 4 KiB each.
The first four bytes of each block are its zero-based big-endian
sequence number; the rest follow a fixed byte pattern. Parse and
compare **every block in order**; retain counts and integrity details,
not a copy of the potentially large response. No cached whole response,
Content-Length, compression, range request, static file shortcut or
full-payload aggregation is used on either endpoint.

Both application implementations retain one mutable 4 KiB block and
publish it each iteration: Neura uses `Std.App.BodyWriter.write`;
Tomcat writes and flushes the servlet output stream on a virtual
thread. The exact TCP packet/H1 chunk boundaries need not be identical
and are not treated as logical block boundaries. Neither API call
proves that every byte reached the reader before returning.
Neura can buffer through worker IPC and the host socket path;
Tomcat has a servlet/connector buffering path. Both use kernel
send/receive queues. Attribute those layers and archive buffer
settings; don't use the size of the application's block as a
memory footprint claim.

## Build and isolated diagnostic

Using the same pinned Tomcat jars and full JDK as W1:

```sh
sh tests/bench-service/tomcat-build.sh fetch build/w9-java
sh tests/bench-service/tomcat-build.sh build build/w9-java
javac --release 21 -cp 'build/w9-java/classes:build/w9-java/*' \
  -d build/w9-java/classes tests/bench-service/w9/TomcatStream.java
build/neura build tests/bench-service/w9/stream.nra -o build/w9-stream.nvr
```

Launch one endpoint at a time, only on numeric loopback:

```sh
build/neura-server-host --listen 127.0.0.1:18081 \
  --max-response-bytes 8388608 --request-timeout 20 build/w9-stream.nvr

# Separately:
java -Xms512m -Xmx512m -XX:+UseG1GC -XX:ActiveProcessorCount=2 \
  -Djdk.virtualThreadScheduler.parallelism=2 -Djdk.virtualThreadScheduler.maxPoolSize=2 \
  -cp 'build/w9-java/classes:build/w9-java/*' TomcatStream 18082 128 128 "$(mktemp -d)"
```

Use `python3 tests/bench-service/w9/probe.py --port PORT`. It checks
incremental delivery before and after a producer-side pause on the
diagnostic-only `/early` route, an ordinary stream read in 128 paced
blocks, independent ping while the reader pauses, a 4 MiB-bounded
advertised stream where the client consumes one block and disconnects,
a subsequent independent ping, and rejection of an oversized request.
The diagnostic uses at most two live sockets and a five-second socket
watchdog. It makes no cgroup, sustained latency or performance claim.
Pacing a reader exercises the slow-client path; neither this probe nor
the subsequent ping proves exactly when the server blocked or released
all resources after disconnect.

## Matched qualifications

Use `w9/profile.json` with the shared matrix planner. Pin dependency,
generator, oracle and image artifacts. The dedicated independent
open-loop generator alternates fast and paced readers over the **same**
8 MiB responses and 64 available connection lanes. One request per
connection, no connection reuse, redirects, compression, retries or
early-read probe in the nominal workload. Charge the connection cost.
Measure from the scheduled arrival until first payload byte and validated
end-of-stream. For the paced class request a 16 KiB kernel receive
buffer before connecting, record its effective size (Linux may
double it), and stop consuming bytes for 20 ms after every 64 KiB
read, excluding the final block. Preserve evidence of actual pause
intervals and internal generator read-ahead. The generator must not
silently collect data on a background reader during a pause. Cap in-flight
streams and bytes, count every scheduled slot, and report backlog, late
completion, interrupted/truncated responses and verified payload bytes.
The small Python probe does not implement the sustained open-loop load.

The common **client** (whole response) deadline is 10 s. Neura adds
an absolute 20 s host deadline with the shown configuration, including
blocked writes; the blocking Tomcat servlet/connector has its own I/O
timeout and cancellation behavior, not an equivalent absolute handler
deadline. Don't report those server timeout semantics as matched.
Classify any client timeout as a failure. After the client deadline,
measure and charge pending server resources until verified bounded
cleanup. Require evidence that both service trees return to the declared
connection/queue/resource baseline within the same predeclared cleanup
grace period; a missing or mismatched cleanup guarantee withholds the
ratio. Keep deliberate disconnect/fault scenarios in a separate
qualification from normal streaming goodput.

Use equivalent CPU limits and a 1 GiB service cgroup memory ceiling,
and capture service and generator resource use separately. Include
kernel socket memory and per-process service/daemon contributions, and
report the generator's receive buffers separately. Report exact
on-time complete streams and bytes by class, not just bytes written
by the server. Frozen eligibility: overall p99 ≤5 s, each class's
first-byte p99 ≤150 ms, fast completion p99 ≤1.2 s, paced completion
p99 ≤5 s, total and class failure <0.1%, and no wrong payloads.
Failed starts/ends get at least the deadline in the corresponding
arrival-relative latency distribution, rather than being omitted.

The manifest requires `workload` and `image` artifact digests and a
`stream` settings string pinning reader/transport/buffering and
cleanup controls. Each normalized row's `stream` object must include:

- matching `settings`, true `cleanup_bounded`, `chunked_http1`,
  `client_deadline_enforced` and `reader_pacing_verified`, with raw
  telemetry retained for review;
- matching `slow_read_between_pauses_bytes`, `slow_read_pause_ms`,
  `slow_receive_buffer_bytes`;
- `classes` with `fast` and `slow` objects recording `offered`,
  `completed_on_time`, `verified_payload_bytes`, `first_byte_p99_ms`
  and `completion_p99_ms`.

Missing control evidence gives no validated W9 result; an
instrumented load generator and resource-matched measurements remain
necessary. No sustained W9 comparison was run in the development host.
