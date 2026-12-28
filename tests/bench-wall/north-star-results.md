# North Star experiment results

**The North Star is still open.** The runtime improved over the branch point. The measured peers still led on many workloads, and several required gates lack qualifying runs. The [measurement plan](north-star-attempt.md) links to the project proposal and defines the categories. The managed and Go targets are 1.50×, safe Rust has a separate 0.90× milestone, and browsers have a separate parity requirement.

## Final native comparison

The branch started at `experiment/concurrent-gc` (`d94e2500a`) and incorporated upstream through `d35a01d54`. Against that original branch point, `7b1649c52` achieved a **1.345× warm** geometric mean across 17 fixed workloads (17/17 faster) and **1.421× fresh-process** (17/17 faster). This comparison includes upstream changes. Both builds produced identical output for every pair. Compiler changes can affect the number of steps.

Both arms used release builds, the full input sizes, their own compiled images and one pinned logical CPU on the same shared Linux VM. Each warm process ran 12 warmups and seven timed executions. Each fresh process ran once, including launch. Five process pairs per case alternated which revision ran first. The table gives medians of warm process medians in milliseconds, median paired speedups, and warm pair wins. The geometric mean weights each case equally. Scheduling delays and concurrent testing affected individual samples.

| Workload | Base ms | Branch ms | Warm | Wins | Fresh |
| --- | ---: | ---: | ---: | ---: | ---: |
| binary-trees | 560.314 | 318.748 | 1.657× | 5/5 | 1.745× |
| closures | 9.408 | 5.873 | 1.667× | 5/5 | 1.670× |
| collatz | 2.387 | 2.338 | 1.006× | 4/5 | 1.534× |
| dispatch | 6.650 | 4.548 | 1.400× | 5/5 | 1.411× |
| fannkuch | 34.449 | 30.979 | 1.163× | 5/5 | 1.171× |
| hash-map | 120.214 | 60.919 | 1.911× | 5/5 | 1.021× |
| mandelbrot | 0.712 | 0.701 | 1.010× | 4/5 | 1.634× |
| matrix-multiply | 1.788 | 0.826 | 2.001× | 5/5 | 1.639× |
| nbody | 0.802 | 0.663 | 1.312× | 4/5 | 1.306× |
| object-churn | 77.563 | 51.211 | 1.515× | 4/5 | 1.649× |
| parse-results | 31.907 | 30.049 | 1.062× | 4/5 | 1.501× |
| sha256 | 9.059 | 7.884 | 1.060× | 3/5 | 1.370× |
| sieve | 31.293 | 11.176 | 1.980× | 5/5 | 1.410× |
| sort | 41.364 | 39.321 | 1.044× | 4/5 | 1.034× |
| spectral-norm | 0.666 | 0.587 | 1.016× | 3/5 | 1.565× |
| string-building | 45.136 | 25.881 | 1.744× | 5/5 | 1.335× |
| text-split | 43.397 | 40.965 | 1.082× | 4/5 | 1.442× |

## Distance to the goal

The wider [peer comparison](peers/README.md) and supplemental implementations ran earlier, at `b3245f2d3`. Warm throughput relative to the fastest measured managed peer per case was **0.637× for general computation** and **0.343× for the memory workloads**. Across those 17 workloads the ratios were 0.571× against the fastest measured managed peer, 0.713× against Go and 0.522× against safe Rust. These are fixed-work diagnostics. Combining them with speedups from a different run would give a misleading estimate of the final index.

| Area | Evidence gathered during development | What remains open |
| --- | --- | --- |
| HTTP | Six paired closed-loop trials with the profile-guided build at `d80e79045` gave 1.499× the base throughput on W1 and 1.247× on W4. Against Bun they gave 0.980× and 0.982× respectively. | The 64-connection tests used five seconds of warmup and eight seconds of measurement. They do not establish sustained goodput at the latency limits. |
| Request processing | The checked constant multiply improved W4 CPU time by a paired factor of 1.024× over 23 pairs. Packed byte stores added 1.016× over 19 pairs. | These runs exclude socket and network costs. Changes on W1 were inconclusive. |
| Database and full stack | Two PostgreSQL runs for each of Neura and Java verified all 16,384 W7 writes. All 27 initially uncertain outcomes had committed. W8 returned 4,096 correct responses in one diagnostic. | W2 had late responses. W3 had errors and expired requests. Durable writes alone do not meet the latency requirement. |
| Concurrency | With 2,250,000 jobs at `348b3c57c`, the median warm time fell from 9.56 s to 1.11 s. Bun took 0.103 s. | The worker queue still trails the fastest peer. Eight-core scaling was unavailable. |
| Startup | An early standalone control measured 1.56 ms for the median minimal process over 100 launches with warm files. | The full startup comparison requires equivalent peers. |

## Browser results

The keyed-list prototype reduced the median of per-run p95 reversal times from 80.7 to 60.6 ms in Chromium and 97 to 78 ms in Firefox. Each browser had 13 paired trials on 1,000 keyed rows, with 200 edits and 50 reversals per run. Edit p95 went from 6.1 to 6.3 ms and 8 to 8 ms respectively. Chromium recorded 37 long tasks with the prototype versus 26 before it. The VM lost about 20% of CPU time to host contention during these trials. A separate Preact control was faster.

The final implementation at `816bee043` won 22 of 29 paired VM replays against the preceding list implementation, with median reversal CPU time down from 8.27 to 7.34 ms. Replaying excludes rendering. All 720 permutations of six rows matched the reference host operations. An earlier 30-profile cold-load comparison showed mixed results. Desktop throttling cannot establish mobile parity.

## Verification scope

The last native change passed the x86 encoder checks, 51 JIT tests, both region checks and focused append tests comparing heap contents and execution limits with Tier 0. The full 300-test Tier 3 run was at `25c7b0168`. The UI changes passed the HTML tests and the UI state, values, forms, commands and routing suites. There was no final full-repository certification run.

The principal changes cover native code generation, allocation and collection, task scheduling, HTTP parsing, compiler proofs and keyed UI reconciliation. The fixed-work results, earlier peer measurements, service tests and browser checks have different denominators. No missing category has been reweighted into a passing score.
