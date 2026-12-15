# Runtime measurements on a four-CPU Linux VM

The 2026-12-15 UTC run used the `experiment/concurrent-gc` branch, starting at `ef73d430e`. These are local diagnostics. None establishes a North Star result.

## Scope and interpretation

Linux 6.18.64 x86-64 reports an AMD EPYC 9V74 and five virtual CPUs. The cgroup allows 400,000 µs per 100,000 µs period, 16 GiB of RAM and no swap. The working budget is **four virtual CPUs**, with affinity 0–3. The service and generator split those four CPUs 3+1. The scheduler sweep uses 1, 2 and 4. The serial confirmation runs use CPU 3. The machine offers neither exclusive physical cores nor writable cgroups. CPU time, cache locality and noisy neighbors can all affect the results.

At a fixed worker count, throughput speedup for equal work is old time divided by new time. Halving elapsed time doubles throughput. The 1.50× goal requires at most two thirds of the peer's elapsed time. Across worker counts, efficiency is one-worker time divided by worker count times elapsed time. Locks, serial work and memory bandwidth can change both ratios. The four-CPU adjustment changes available concurrency only. It leaves the workloads, target ratios, latency budgets and logical limits intact.

The Release build used GCC 14.2, CMake, Ninja, the pinned submodule, libffi and Clang 19. The unmodified revision could not build the browser runtime. Its browser baseline includes only the shared scalar-predicate build fix at `389e52cad`. Both sides use the same benchmark drivers. The browser uses the project's pinned Emscripten build. All peer values below come from this VM.

## Native execution

The full idiomatic inputs use 10¹² steps and 2³² heap cells as limits. The warmed runner retains the tier cache and creates a new VM per invocation. Each workload has equal weight in the geometric mean of peer time divided by Neura time. The peer run used the repository JMH and BenchmarkDotNet harnesses, Corretto 21.0.13.1 with default GC and a separate Serial GC run, and .NET SDK 10.0.405 Release. Each had eight warmups and seven samples. The first comparison gave 0.342× default Java, 0.299× Serial GC and 0.327× C#. A low-priority build ran on the fifth visible vCPU during part of that pass and shared the four-CPU quota. Treat the peer medians as indicative. They also use one process per workload and do not establish steady state for every JIT.

CPU sampling with a 1 ms profiling timer put 40.6% of binary-trees samples in typed edge traversal and 12.8% in sweep, 15.5% of object-churn in sweep and 15.0% of text-split in kernel invocation. Generated code dominated hash-map and sort. The VM denied access to a user-only retired-instruction counter even outside the command sandbox. The timer profiler groups anonymous code together, so it cannot attribute the cost to specific generated instructions. An experiment holding the next marked child outside the stack gave no consistent improvement and was removed. Collection scheduling and reachability rules are unchanged.

The first full before/after pass with five warmups and seven samples gave 1.005× across 17 programs. Its first workload overlapped the end of the WebAssembly build. The table uses a separate confirmation on CPU 3 within the four-CPU budget. Four rounds rotate baseline and candidate order by workload and round, with two warmups and five samples per process on the same compiled image. Values are pooled wall medians in milliseconds. All outputs, logical step counts and peak heap-cell counts must agree. The Java and C# columns reuse the peer measurements above.

| Workload | Before ms | After ms | Speedup | Java ms | C# ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| binary-trees | 1513.025 | 1452.274 | 1.042 | 57.713 | 170.291 |
| closures | 12.624 | 11.740 | 1.075 | 12.533 | 3.798 |
| collatz | 31.014 | 28.905 | 1.073 | 20.242 | 14.301 |
| dispatch | 15.071 | 17.775 | 0.848 | 13.609 | 5.401 |
| fannkuch | 38.245 | 38.874 | 0.984 | 16.659 | 19.820 |
| hash-map | 107.798 | 107.657 | 1.001 | 57.645 | 27.810 |
| mandelbrot | 0.893 | 0.927 | 0.963 | 0.756 | 0.485 |
| matrix-multiply | 2.502 | 2.299 | 1.088 | 1.219 | 0.824 |
| nbody | 1.123 | 0.947 | 1.186 | 0.596 | 1.459 |
| object-churn | 108.898 | 110.286 | 0.987 | 17.587 | 15.751 |
| parse-results | 81.398 | 79.122 | 1.029 | 18.844 | 14.158 |
| sha256 | 14.299 | 14.570 | 0.981 | 4.225 | 15.742 |
| sieve | 16.141 | 16.056 | 1.005 | 13.458 | 9.831 |
| sort | 68.753 | 73.011 | 0.942 | 29.389 | 26.245 |
| spectral-norm | 1.087 | 0.916 | 1.186 | 0.286 | 0.623 |
| string-building | 111.653 | 107.004 | 1.043 | 20.783 | 17.581 |
| text-split | 131.716 | 123.284 | 1.068 | 18.280 | 18.228 |

The warmed throughput ratio was **1.026×** before to after, and the equivalent CPU-time ratio was 1.027×. Relative to the peer medians, throughput went from 0.361× to 0.371× Java, 0.316× to 0.324× Serial GC and 0.345× to 0.354× C#. These estimates imply roughly 4.0× more speed is needed against default Java and 4.2× against C# to reach 1.50×. This small movement is sensitive to host variability.

Dispatch and sort exceeded the 5% regression investigation threshold in this table. Both had moved in the opposite direction in the first full pass. Twelve more paired processes per side with nine samples each gave 13.64 to 13.42 ms for dispatch and 69.33 to 68.88 ms for sort. The original table retains all observations. These runs cannot rule out smaller regressions.

The separate cold CLI pass, three samples per workload, gave 1.057× across all 17 with matching outputs, steps and heap cells. Cold runs include loading and runtime compilation.

Spectral-norm and string-building were slower by more than 5% in that cold pass. Fifteen more alternating runs per build measured 83.61 and 83.48 ms for spectral-norm, 146.89 and 146.66 ms for string-building. The slowdowns did not reproduce.

## Where the changes help

* The heap cursor scans the rest of its current page before searching the sparse page list. Five alternating microbenchmarks on CPU 3 within the four-CPU VM reduced the median time for 10 million dense visits from 90.81 to 15.54 ms. A stride of 16 took 11.65 and 6.48 ms for 625,000 visits. The final very sparse pass of only 2,300 visits took 0.242 and 0.257 ms. These numbers describe cursor walks, not overall GC pauses.
* Kernel scalar arguments are packed when the binding resolves them. Output, result and scratch initialization, charge order and error checks are preserved. The UTF-8 validator reads complete words with bounded copies, then checks each non-ASCII code point. In five alternating trials of 20,000 validations of roughly 4 KiB each, ASCII letters took 71.67 and 5.74 ms. A repeated short ASCII run plus é took 89.97 and 55.77 ms. Pure é took 80.95 and 85.22 ms. A million generated inputs matched the scalar validator under ASan and UBSan. Only the standalone differential check ran under these sanitizers.
* A single-use Linux worker inherits pristine tier metadata from the verified image in the zygote. The parent executes no image code. Each child mutates its own private copy. Reusable and exec workers retain their per-assignment setup. The three-run isolated comparison of this change gave 1,446 and 1,497 responses/s at saturation, with overlapping ranges.
* Default browser waits register the answer wake and clock timer before scheduling an idle proof. On wake, the pending callback is cancelled and a stale callback cannot run work in the next turn. A synthetic 1 ms timer with idle delivery held for 8 ms took 9.51 and 1.17 ms median in Node over 100 trials. This isolates the scheduling issue. Custom idle schedulers keep their existing contract.

## Scheduler on one, two and four virtual CPUs

The default-quantum scheduler harness ran three fresh launches per setting on each build, checked steps and output, and replayed the last one- and four-worker recordings on one worker. Auto chose parallel for independent arithmetic and reference for channel programs. The separate sweeps gave 89.9% and 74.3% four-worker efficiency. To reduce timing drift, the repeat below alternated the two binaries eight times per configuration on identical images with output and step checks. Timings include startup. No scheduler policy changed.

| Workload | Workers | Before ms | After ms | Before / after |
| --- | ---: | ---: | ---: | ---: |
| Independent arithmetic | 1 | 1040.75 | 980.99 | 1.061 |
| Independent arithmetic | 2 | 497.70 | 502.93 | 0.990 |
| Independent arithmetic | 4 | 297.03 | 286.10 | 1.038 |
| 100,000 one-way handoffs | 1 | 42.05 | 43.64 | 0.963 |
| 100,000 round trips | 1 | 70.20 | 67.97 | 1.033 |
| 200,000-message pipeline | 1 | 164.56 | 153.59 | 1.071 |

The arithmetic repeat scaled 3.50× before and 3.43× after, or 87.6% and 85.7% at four workers. The latter exceeds the 80% initial goal applied locally and falls short of 90%. At two workers the new build scaled 1.95×. The one-way cost was 436 ns after, above 300 ns. Multiworker channel workloads slowed down in both sweeps. For example, the updated four-worker one-way run took 1,102 ms. The recording measurement varied from 12.8% loss to an apparent 17.5% gain at four workers on arithmetic. The runs do not establish the 10% recording target or eight-core efficiency.

## Service throughput on three server CPUs and one generator CPU

The W1 service used HTTP/1.1 on loopback, the same request shape, eight Neura slots, two ready workers and a fresh worker per request. The peer was Tomcat 11.0.30 on Corretto 21 with virtual threads enabled and checked. The generator used 64 connections, the repository W1 parser, a 100 ms deadline, eight seconds of warmup at 1,000/s and four seconds per load. Each cell shows diagnostic timely responses/s and p99 across **all** scheduled outcomes in ms.

| Offered/s | Neura before | Neura after | Java virtual threads |
| ---: | ---: | ---: | ---: |
| 500 | 500 / 40.96 | 499 / 17.32 | 500 / 9.27 |
| 1000 | 903 / 137.21 | 997 / 54.60 | 1000 / 5.73 |
| 2000 | 672 / 182.35 | 752 / 180.49 | 1999 / 56.16 |
| 4000 | 614 / 184.63 | 752 / 180.97 | 4000 / 13.21 |

The closed-loop check used 32 clients, eight slots and three alternating pairs of 4 s windows after 1 s warmup. All counted responses were HTTP 200. It checked status only. For fresh workers with two ready, median throughput went from **1,195 to 1,341/s** (1.12×), below the provisional 1,500/s B-S2 budget. The opt-in reusable setting with eight ready and 1,000 requests per process fell from 3,055 to 2,584/s in that pass. Five additional pairs starting with the candidate showed the opposite direction, 3,018 to 3,199/s. Pooling all eight gave 3,036 and 3,038/s, essentially unchanged. Do not substitute reuse for per-request isolation.

The virtual machine has a read-only cgroup hierarchy. There is no dedicated pair of controlled CPU and memory groups, independent load-generator calibration or verified topology. The repository calls for dispatch p99 ≤0.2 ms, at least 1.5× load-generator headroom, service p99 ≤2 ms, fewer than 0.1% unsuccessful arrivals and a matrix of 120 s warmups and 900 s observations. Neither the generator nor the services passed the timing gates here. These short probes provide **no sustainable throughput ratio**. W2–W10, external dependencies, extended memory growth and overload recovery remain unqualified.

A discarded queue experiment woke one waiter when all waiting clients had the same eligibility. At closed-loop saturation it improved fresh-worker throughput from 1,514 to 1,734/s in isolation. At 2,000 scheduled arrivals/s it delivered only 417 and 439 timely responses/s, versus 715 and 917 with the original queue in alternating order. Both runs at 4,000/s also regressed. The production queue policy is unchanged. In the raw data, `admission-paired`, `saturation-paired`, `w1-after` and `repeat-*` include the discarded experiment. Use `retained-paired` and `w1-retained` for the shipped server.

## Browser and fullstack on the four-CPU VM

Headless Chromium 156 ran the same click driver, first-commit readiness check and positive long-task control on each arm. Preact 10.27.2 uses keyed components, local counters and commit marks. The driver verifies all 1,000 row identities and values after every reversal. This comparison measures dispatch to commit after mount. It excludes painting, download and framework startup. Each line pools three launches of 200 clicks and, for rows, 50 reversals per launch. Preact was measured alongside both arms. The table shows the Preact runs accompanying the updated build. CPU affinity was 0–3 even though the browser reports five virtual processors.

| Interaction | Median before / after ms | p95 before / after ms | Preact median / p95 ms |
| --- | ---: | ---: | ---: |
| Row component | 1.4 / 1.5 | 3.5 / 3.5 | 0.2 / 0.4 |
| Whole list control | 2.4 / 2.3 | 6.3 / 6.2 | — |
| Reverse 1,000 rows | 18.7 / 20.3 | 61.9 / 62.6 | 10.7 / 16.0 |

Both Neura controls met B-W5 (8 ms median, 16 ms p95). B-W6 missed 50 ms p95. The row runs had four tasks over 50 ms before and six after, missing B-W7. The longest reported task increased from 64 to 127 ms. Neither the list control nor Preact reported any such task. This evidence does not establish an interaction speedup or parity with modern frameworks.

Two more paired row launches brought each arm to 1,000 clicks and 250 reversals. The pooled row click median/p95 was 1.5/3.4 ms before and 1.4/3.5 ms after. Reversal median/p95 was 18.3/61.9 ms before and 19.4/65.4 ms after. Long-task counts were seven and eight. The 5.7% increase in pooled reversal p95 needs further investigation. The per-launch p95 ranges were 49.1–62.7 and 36.7–80.4 ms, and their medians were 61.9 and 56.8 ms. The direction is sensitive to aggregation. The timer microbenchmark gain has not translated to a reliable user-visible speedup.

The release Wasm runtime was 1,460,002 bytes, 355,603 after Brotli 11. The adapter was 42,335 and 10,043 bytes respectively. The example web counter transferred 531,027 bytes of initial assets at Brotli 11. This example is a small application and cannot qualify the full reference bundle.

The counter's cold first commit in 30 fresh Chromium profiles per build and CPU setting went from 331.4 to 321.4 ms median and 545.2 to 441.3 ms p95. Under 4× CPU throttling the median rose from 724.9 to 792.4 ms and p95 from 849.3 to 1,043.4 ms. Both builds meet the B-W4 thresholds for this example.

The throttled median slowdown exceeded 5% in the first pass. Repeating the 4× test with alternating builds across 16 more fresh profiles per build gave 767.3 and 777.7 ms, a 1.4% difference. The larger gap did not repeat.

## Verification and limits

The native suite passed 25 selected CTest checks, including the VM, heap, GC, tiers, JIT, conversion, benchmark fixtures and libclang. After the mixed-UTF-8 revision and removal of the queue experiment, all 22 checks in the follow-up selection passed, including server-host, format, kernel, GC and VM coverage. The two selections overlap. Linux worker tests used the PID snapshot fallback because this kernel has no per-thread children files. Node and Chromium each matched 45 Wasm oracle comparisons. Chromium exercised the front end through the reverse proxy, including GET, POST, the 502 path and optimized and unoptimized session isolation.

This is a bounded regression check. It leaves the full repository suite, other platforms, long-input and checked-arithmetic tracks, sustained memory qualification, Firefox and a wider set of framework comparisons open. The current measurements do not establish any of the three leadership objectives. The two largest remaining issues in the profiled execution results are repeated tracing of reachable records and time in generated code. The server still has to create and reap a process on every isolated request. On the web, keyed reversal still spans too much main-thread work. Further optimizations need per-instruction JIT and browser task profiles plus a calibrated backend host.

## Measurement commands

Use a four-CPU Linux allocation. Replace the paths with separate Release builds, each with its matching CLI tools, shared libraries and standard library. Use the repaired WebAssembly build for the baseline. The ordinary warmed run below includes peers. The confirmation uses the same warm runner on CPU 3, alternating process order and sharing the baseline input images across arms as described above.

```sh
taskset -c 0-3 python3 scripts/bench-wall.py --track warmed --neura "$BASE/neura" \
  --ref ef73d430e --warmups 8 --runs 7 --out-dir "$OUT/peers"
taskset -c 0-3 python3 scripts/bench-wall.py --track warmed --neura "$BASE/neura" \
  --ref ef73d430e --candidate build/neura --candidate-ref HEAD \
  --warmups 5 --runs 7 --no-java --no-dotnet --out-dir "$OUT/paired"
taskset -c 0-3 python3 tests/benchmarks/scheduler/measure.py \
  --neura build/neura --runs 3 --json "$OUT/scaling.json"
taskset -c 0-3 python3 tests/apps/web/bench-web.py --neura build/neura \
  --browser chromium --preact "$PREACT/dist/preact.mjs" \
  --only rows --only list --only preact --out "$OUT/web.json"
```

For a sustainable result use the dedicated-host procedure in `tests/bench-service/README.md` and the workload and isolation rules in §14 of `docs/design/NVMMulticoreScheduler.md`. Keep the original guardrails on the four-CPU VM. In particular, neither closed-loop saturation nor an open-loop slot with a late generator qualifies.

For reproducible latency comparisons, use the same Chromium and Preact versions on both sides. The keyed baseline and candidate host code must match their respective Wasm builds. Run `tests/apps/web/bench-load.py` separately on each built counter bundle. Keep browser, service, compiler and CPU-heavy tests out of one another's timed intervals.
