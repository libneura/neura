# W3: structured HTTP fan-out

One HTTP/1.1 request starts exactly three child operations concurrently.
Each operation sends one HTTP/1.1 GET to one fixed loopback origin, and
must obtain one valid response. A request to `/ok?41` returns
`{"key":41,"values":[123,124,125]}` in branch order, independent of
completion order. Keys are canonical decimal integers 0–999999.
The service never accepts caller-supplied origins.

Both implementations use a shared 80 ms monotonic application deadline
starting after request validation and before fan-out. Each child uses
the remaining budget, and the response is checked against the same
absolute deadline after all joins. The coordinator cancels unfinished
children when the deadline expires and does not return partial success.
Neura uses a structured scope, cancellable outbound Fetch and required
joins. Tomcat uses bounded fan-out of three child virtual threads per
request, waits against the common deadline and cancels outstanding
futures with interruption before leaving the executor scope. Physical
reclamation can lag cancellation, for example if a downstream handler
is already running. This protocol does not promise remote rollback or
hard real-time response latency.

| Fixture route | Branch behavior | Ingress outcome |
| --- | --- | --- |
| `/ok` | Three correct replies after nominal 2/4/6 ms waits. | 200, all three values. |
| `/fail` | Branch 1 returns 503. | 502 `{"error":"downstream"}` if all branches finish before the deadline. |
| `/corrupt` | Branch 0 returns 200 but with invalid data. | 502, not success. |
| `/slow` | Branch 2 waits 500 ms. | 504 `{"error":"deadline"}`. |
| `/mixed` | Branch 1 fails and branch 2 waits 500 ms. | 504; deadline takes precedence. |

All routes are one GET per origin, without app retries. The controlled
downstreams never redirect (Neura Fetch and Java can have different
redirect behavior outside this fixture). They send small fixed-length
responses, then close the connection so connection pooling cannot
accidentally differ. Each listener uses 16 blocking handlers, at most
32 total accepted jobs (running plus queued), and a requested kernel
backlog of 32. The fixture uses finite socket timeouts and rejects
admission by closing excess sockets instead of queueing indefinitely.
Python timing is scheduling-dependent; verify measured downstream
latencies and capacity, do not assume a 2 ms sleep measures 2 ms
exactly. This narrow trusted-local fixture is not a general-purpose
proxy or an untrusted-network safety boundary.

## Build and run locally

With a full JDK and the pinned Tomcat jars from the W1 instructions:

```sh
sh tests/bench-service/tomcat-build.sh fetch build/w3-java
sh tests/bench-service/tomcat-build.sh build build/w3-java
javac --release 21 -cp 'build/w3-java/classes:build/w3-java/*' \
  -d build/w3-java/classes tests/bench-service/w3/TomcatFanout.java
build/neura build tests/bench-service/w3/fanout.nra -o build/w3-fanout.nvr
```

In a separate terminal run
`python3 tests/bench-service/w3/downstream.py`. It prints three ephemeral
ports. Set shell variables `P0`, `P1` and `P2` in the order printed.
Launch each service separately. Do not expose any listener publicly.

```sh
build/neura-server-host --listen 127.0.0.1:18081 \
  --allow-http-client="http://127.0.0.1:${P0},http://127.0.0.1:${P1},http://127.0.0.1:${P2}" \
  --config "w3.port0=${P0}" --config "w3.port1=${P1}" --config "w3.port2=${P2}" \
  build/w3-fanout.nvr

# Separately, inside the equivalent service resource domain:
java -Xms512m -Xmx512m -XX:+UseG1GC -XX:ActiveProcessorCount=2 \
  -Djdk.virtualThreadScheduler.parallelism=2 -Djdk.virtualThreadScheduler.maxPoolSize=2 \
  -cp 'build/w3-java/classes:build/w3-java/*' TomcatFanout 18082 128 128 \
  "$(mktemp -d)" "$P0" "$P1" "$P2"
```

For either port, run `python3 tests/bench-service/w3/probe.py --port PORT`
to exercise all outcomes or
`python3 tests/bench-service/w1.py --workload w3 --port PORT --output new-file.json`
for eight nominal slots. The probe allows limited startup warmup and
checks that slow cases terminate well before the slow branch's natural
finish. It does not measure a competitive p99 or prove that the remote
handler stopped.

## Sustained qualification

Freeze `w3/profile.json` through the common matrix planner. W3 nominal
traffic uses only `/ok`; compare failure modes in a separately versioned
fault profile rather than mixing expected 5xx into normal goodput.
The proposed client p99 is ≤25 ms from scheduled arrival and the
unsuccessful fraction must be <0.1%. The external goodput deadline is
100 ms, independently of the shared 80 ms application deadline.
Use an independently calibrated open-loop load generator and preserve
all failed, late, cancelled and incomplete arrivals in the denominator.

The `downstream` and `image` manifest artifact digests are mandatory in
addition to the engine and generator identities. Use a separate
downstream CPU/memory domain held constant across both engines,
independent of the service and generator. Pin downstream limits,
HTTP behavior and resources in a nonempty `downstream` settings string.
Each normalized sample requires `downstream` with matching `settings`,
`eligible`, `cpu_seconds`, `peak_memory_bytes`,
`max_active_per_origin` and `max_queued_per_origin`. Record raw
connection, queue and error evidence per origin; classify a saturated
or unmeasured dependency as ineligible, not as a service speedup.
The tiny Python fixture does not generate qualification evidence;
use separately instrumented controls and demonstrate downstream spare
capacity under the identical delay/error profile. The reducer reports
a standalone `w3_ratio`, never an aggregate. No sustained or
resource-matched W3 result has been established.

For a matched Java/Neura preflight on dedicated infrastructure use
the [shared W2/W3 preflight](../w2/README.md#shared-w2w3-preflight).
It checks the actual three owned loopback listeners and resource
domains before replaying the existing small W3 result/fault oracle.
Failure to observe cgroup or dependency identity is a blocker,
not substituted with a shared-host measurement.
