# W4: parse integer records and hash the result

One HTTP/1.1 POST to `/digest` sends between 1 and 128 records, with at
most 4096 body bytes. A record is an unsigned canonical decimal
integer from 0 to 999,999,999, followed by exactly one ASCII LF.
There is no sign, whitespace, CR, leading zero, blank line or partial
last record. Request bodies are ASCII byte sequences. Both services
parse each digit with checked width, accumulate into an integer, append
its four unsigned big-endian bytes, then compute one SHA-256 over the
concatenated bytes. The response is 200 JSON with integer `count` and a
lowercase hexadecimal `sha256`. Invalid input within the probe limits
returns 400 and `{"error":"invalid"}`; don't compare host-level
transport rejections as parser results. Malformed requests are not
included in the nominal throughput profile.

No original input, parsed number, or digest is cached in the service.
No precomputed digest or hidden number generation in either handler.
Only the body is sent; the request slot and seed are not available to
the servers. Both endpoints process exactly the deposited bytes and
run standard SHA-256. Neura calls `Std.Crypto.Hash.Sha2.sha256` and
Tomcat uses Java's JCA SHA-256. Pin JDK provider, Neura execution tier
and CPU/ISA/crypto intrinsics policy before measuring. Layouts and
library implementations may differ as implementation choices; do not
describe this application-level comparison as isolated interpreter or
same-machine-code parity. Any comparison with pure software or with
accelerated providers disabled is a separate named profile applied to
both.

`../digest_contract.py` specifies the corpus generator (fixed integer
recurrence, version-independent) and independent Python struct/hashlib
oracle. Each arrival has 64–127 rows, including zero and the largest
legal value. Other values span one to nine decimal places with
deterministic variation. For a sustained run, prepare or prefetch
payload and expected digest outside the service CPU budget and predeclare
the generator's own resource limits. Include request-body transmission
and response validation in end-to-end arrival-relative latency. Do not
charge preparation to one service or substitute unchanged bodies.

## Local correctness check

From the repo root with a full JDK and the pinned Tomcat jars:

```sh
sh tests/bench-service/tomcat-build.sh fetch build/w4-java
sh tests/bench-service/tomcat-build.sh build build/w4-java
javac --release 21 -cp 'build/w4-java/classes:build/w4-java/*' \
  -d build/w4-java/classes tests/bench-service/w4/TomcatDigest.java
build/neura build tests/bench-service/w4/digest.nra -o build/w4-digest.nvr
```

Start one service at a time, bound to numeric loopback only:

```sh
build/neura-server-host --listen 127.0.0.1:18081 build/w4-digest.nvr

# Separately, inside the equivalent service resource domain:
java -Xms512m -Xmx512m -XX:+UseG1GC -XX:ActiveProcessorCount=2 \
  -Djdk.virtualThreadScheduler.parallelism=2 \
  -Djdk.virtualThreadScheduler.maxPoolSize=2 \
  -cp 'build/w4-java/classes:build/w4-java/*' TomcatDigest 18082 128 128 "$(mktemp -d)"
```

For either port, `python3 tests/bench-service/w4/probe.py --port PORT`
tests canonical and malformed data, both count boundaries, byte order
and mutation of the digest by actual body values. For eight distinct
seeded cases run
`python3 tests/bench-service/w1.py --workload w4 --port PORT --output new-file.json`.
Neither diagnostic is a performance result.

## Sustained qualification

Freeze `w4/profile.json` with the common matrix planner. Use two
separate physical cores for the service (one CPU thread per core),
a two-core CPU quota, 1 GiB memory limit and swap disabled. Reserve two
different physical cores for the generator. Apply identical budgets
to the entire Neura and Java service process trees and record cgroup
throttling, memory, total CPU seconds per completed request, queueing
and latency distributions. Compare cold startup separately. Capacity
points require p99 ≤10 ms and failure <0.1%; a successful arrival
must finish within 100 ms. The manifest requires `workload` and
`image` artifact digests and a `crypto` setting documenting provider,
ISA/tier and VM flags. Record cache/warmup and generator calibration;
make sure the generator has spare capacity even with POST bodies.
Report W4 on its own. Neither a microbenchmark nor a single W4 result
is a general-purpose North Star score.

Both wire fixtures passed all local probe cases and eight seeded
requests on the development host. Sustained, equivalent-resource
measurements have not been performed.
