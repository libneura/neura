# W5: idle HTTP/1.1 connection footprint

A connection is an open transport socket, not a parked application
task. Verify each connection by serving a short W1 JSON request,
then hold **all** verified sockets without sending application bytes
for one shared idle epoch. A second distinct W1 request must succeed
on each original socket with a new response identity. No replacements,
retries, pipelining, application heartbeats or dropped observations.
Transport closes, unexpected inbound data and bad/missing probe
responses each fail that slot. Report attempted, established, held and
revalidated counts separately.

The pinned Tomcat 11.0.30 reference uses the same W1 virtual-thread
handler and a **10-second** connection-head and keep-alive timeout,
to match Neura's plain HTTP/1.1 head timeout. The idle epoch is 1 s,
between establishment and revalidation. These are not 100,000
requests, a claim of all-day liveness, or idle application threads.
Neura currently has no normal server CLI setting for that timeout.
If a connection reaches it before the final probe, report the failure;
do not raise the timeout on Java only, reduce the slot count, refresh
connections in the idle interval or subtract establishment failures.
The 100,000 target may need an independently reviewed idle policy and
a versioned profile instead of a successful run on the current host.

## Small loopback smoke

Build the pinned Tomcat classes from the W1 instructions and the
dedicated W5 entry point:

```sh
sh tests/bench-service/tomcat-build.sh fetch build/w5-java
sh tests/bench-service/tomcat-build.sh build build/w5-java
javac --release 21 -cp 'build/w5-java/classes:build/w5-java/*' \
  -d build/w5-java/classes tests/bench-service/w5/TomcatIdle.java
build/neura build tests/server/fixtures/test-server.nra -o build/w5-test-server.nvr
```

Start each service separately and test/stop it before the next one.

```sh
build/neura-server-host --listen 127.0.0.1:18081 \
  --max-connections 128 build/w5-test-server.nvr

# Separately:
java -Xms512m -Xmx512m -XX:+UseG1GC -XX:ActiveProcessorCount=2 \
  -Djdk.virtualThreadScheduler.parallelism=2 \
  -Djdk.virtualThreadScheduler.maxPoolSize=2 \
  -cp 'build/w5-java/classes:build/w5-java/*' TomcatIdle 18082 128 128 "$(mktemp -d)"
```

```sh
python3 tests/bench-service/w5/idle.py --port PORT --count 24 --workers 4 --output new-file.json
```

Without explicit qualification setup, the runner refuses more than 32
simultaneous sockets. It always closes every admitted socket after
probing or on failure. In the development sandbox 24/24 sockets stayed
open and responded on both engines, with no resource-qualification
claim.

## Controlled opt-in scale run

Use a dedicated Linux host with no unrelated workloads. Prefer a
dedicated loopback namespace so ephemeral ports, socket memory and
kernel limits are isolated. Run W5 separately from throughput
workloads. The profile freezes 32, 1,000, 10,000, 50,000 and 100,000
connections; perform three independent trials per engine and level,
keeping both engines' limits, source addresses, client worker count,
listener backlog and ordering policy fixed. Alternate trial order.
Do not run larger levels before establishing that the preceding
level is viable. Freeze actual service and generator CPU, affinity,
memory and PID limits before running. No resource controller is
changed by this tool.

1. Provision disjoint service/generator cgroups with explicit
   finite CPU and memory budgets, zero swap and no shared physical
   core (including SMT siblings). Keep all required workers/zygotes
   in the application cgroup. Place the **runner** in the generator
   cgroup. PID accounting and cross-domain `/proc/<pid>/fd` visibility
   are required. Reserve extra cores for the controller.
2. Provision `RLIMIT_NOFILE` for both processes and record hard and
   effective soft limits. Generator requires `count + 256` minimum.
   Set `--server-fd-floor` to the greater of `count + 256` and the
   server's configured descriptor budget. For Neura set it to at
   least `3 × (max_connections + max_workers + ready_workers) + 256`
   and verify the host's startup logs did not report shortage. Those
   flags are separate from the benchmark target; audit both runtimes'
   capacity and startup logs.
3. The destination is one fixed IPv4 loopback address and port.
   TCP source tuples must be available simultaneously: one
   `ip_local_port_range` may be smaller than the offered socket count.
   On the dedicated host provision enough local 127/8 source
   addresses, pass each with `--source`, and document all namespaces,
   reserved ports and TIME_WAIT headroom. The preflight's source
   capacity is *only an upper bound*, not proof availability.
   Never use a connection replacer to recycle ports behind the
   validator. Keep OS TCP buffers, FD/PID limits, listen queues and
   memory policy comparable.
4. Start a fresh service and generator domain for each trial. Wait
   for readiness, take a bounded cold-to-ready observation separately
   and warm the application probe outside the idle epoch. Confirm
   the CPU and memory budgets and service configuration before
   opening the connection pool. Use the same NVR/Java artifacts,
   host arguments, OS/kernel and checksum-identified runner across
   repetitions. Verify the first and second probes plus every socket
   between them; failures make the epoch ineligible.

```sh
# Only inside the provisioned generator cgroup on an isolated host.
# SERVICE_FD_FLOOR is the recorded server-side budget, not a requested override.
python3 tests/bench-service/w5/idle.py --qualify --port PORT --count 100000 \
  --workers 256 --service-pid "$SERVER_PID" --service-cgroup "$SERVICE" \
  --generator-cgroup "$GENERATOR" --server-fd-floor "$SERVICE_FD_FLOOR" \
  --source 127.0.0.1 --source 127.0.0.2 --source 127.0.0.3 --source 127.0.0.4 \
  --output new-qualified-epoch.json
```

A qualified output includes cgroup CPU and memory measurements before,
during and after the hold, and descriptor snapshots over the full
service process tree. Compare absolute cgroup `memory.current` and
`memory.peak`, the idle delta versus a warm empty service, and report
`memory.stat` categories (including socket/kernel charges where
available). Cgroup memory is the domain's total charged memory; do not
add per-process RSS and double-count shared pages. If separately
collecting PSS and kernel charges for attribution, report those
breakdowns as supplementary. Descriptor totals count descriptors per
process; unique socket inode counts distinguish inherited descriptors.
Program CPU and memory are separate from the generator's, including
probe phases. Missing PID membership, OOM or unreadable accounting
invalidates the resource claim. Check raw evidence and equivalent
profile settings across repetitions before comparing results. The
runner has no shared-host fallback and does not report a Java ratio
or NPI from an idle epoch.
