# Runtime performance experiment

The [performance proposal](https://github.com/libneura/neura/blob/340b7744756dcb21662380b1565e2cfc963011d6/NorthStar.md)
asks for **1.50×** the correct work of the fastest eligible managed peer on
each workload, combined by weighted geometric mean. The Go goal is also
1.50×. Safe Rust has a separate 0.90× milestone. Browser parity is a
separate requirement. The source baseline for this experiment is
`d94e2500a12d8d5b339fde37b269ea29203538f8` on `experiment/concurrent-gc`.

## Measurement plan

This is a local interpretation of the proposed weights, frozen after
exploratory profiling and before the extended comparison. Each row below
splits its weight equally among its named workloads. All are required
for this experiment's combined index. No weight moves to a faster or
available case when a comparison fails or is missing.

| Category | Weight | Workloads and sizes |
| --- | ---: | --- |
| General | 30% | Collatz 100000, Mandelbrot 80, text split 15000, parse results 500, hash map 200000, closures 400, dispatch 600, fannkuch 9, matrix multiply 90, n-body 2500, SHA-256 500000, sieve 3000000, sort 250000, spectral norm 64 |
| Memory | 20% | String building 400000, object churn 1000, binary trees 16 |
| Backend | 20% | W1 information, W4 body parsing and digest |
| Full stack | 15% | W2 PostgreSQL read, W7 durable write, W8 tenant policy |
| Concurrency | 10% | W3 structured fan-out, channel workers 2250000 |
| Startup | 5% | Minimal standalone process through exit, warm file cache |

The [17 fixed workloads](peers/README.md) use the declared full inputs
and output checks. Report warm and fresh-process measurements separately.
Use the warm track for the fixed-work ratios and the median of process
medians for each peer. A warm fork runs 12 warmups and seven samples.
There are five independent forks on both tracks. Inspect the spread
between forks and keep every sample, including runs where warmup proved
insufficient. Freeze the runtime and peer builds during a comparison.
Keep a second paired measurement with each revision's own compiled
images so that compiler improvements count there.

Run the extended diagnostic on one Linux logical CPU with the
[peer runner's settings](peers/README.md), including the 512 MiB RSS
eligibility check. The available peers are Corretto 21.0.13.1 with
Serial GC, .NET 10.0.16 Release, Go 1.27.5 with GOAMD64=v4 and no PGO,
and safe Rust 1.101.0 with native CPU targeting, one codegen unit and
fat LTO. Java and C# cover 17 cases, Go eight and Rust five.
The fastest measured managed peer of a case is the minimum time
across the available Java, C# and Go measurements. Keep this diagnostic
distinct from a full comparison including optimized AOT, PGO, Node and Bun.
Additional implementations and sizes go in their own tables.

For each service use the [versioned profiles](../bench-service/README.md)
including the complete offered-rate grid, 64 connections, response validation,
warmup, repetitions, latency, generator headroom and resource requirements.
Report shorter runs and closed-loop saturation tests separately. For channel
workers use the fixed input, virtual clock, one worker and output digest in
[the fixture manifest](held-out-extensions.json). Measure independent
launches of the minimal command 300 times in randomized order, with
the runner, SDK and a greeting as controls.

Divide reference time by Neura time for fixed work and startup. Divide
Neura goodput by reference goodput for services. Take the exponential
of the weighted sum of log ratios. Faster execution against the previous
revision measures progress only. A missing eligible reference, incorrect
output or unverified resource limit prevents a complete score. The
additional checks for GC pauses, memory, eight-core scaling, safety and
deployment guarantees still apply.

## Browser checks

Use the [app harnesses](../apps/web/) on Chromium and Firefox. Check
30 fresh profiles per browser on the stock full-stack bundle and repeat
Chromium at 4× CPU throttling. Compare 1,000 rendered keyed rows with
200 changes to individual rows and 50 reversals. Keep first commit,
interaction latency, long tasks, retained state and transferred bytes
separate. Run the production Preact comparison on the same host. It is
one reference for the row workload. A throttled desktop process cannot
establish mobile parity.
