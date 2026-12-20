# Native and service measurements, 20 December 2026

The baseline is `9b87e419f` on `experiment/concurrent-gc`. The candidate is `d8b2d068a`. The source programs, workload sizes and timing harness are unchanged. All 17 outputs matched. Each Neura build used its own standard library.

## Results on this host

For each workload, elapsed time before divided by elapsed time after gives the throughput change at fixed work and CPU count. Each workload has equal weight in the geometric mean. The final column instead divides sums of medians, giving longer workloads more weight.

| Workload set | Elapsed | CPU time | Elapsed excluding Collatz | Ratio of sums |
|---|---:|---:|---:|---:|
| Standard cold | 1.076× | 1.082× | 1.035× | 1.134× |
| Standard warmed | 1.263× | 1.264× | 1.076× | 1.418× |
| Long warmed | 1.243× | 1.269× | 1.046× | 1.090× |

Peer ratios divide peer time by Neura time. A ratio of 1.50× would mean finishing the same work in two thirds of the peer time. These single-core ratios are program diagnostics. The service target has separate load, latency and resource requirements.

| Long warmed peer | Before | After |
|---|---:|---:|
| OpenJDK 25.0.5.1 | 0.485× | 0.603× |
| OpenJDK 25 with Serial GC | 0.484× | 0.602× |
| .NET SDK 10.0.404 | 0.417× | 0.518× |

## Per-workload medians

Times in seconds are for long warmed inputs. The last two columns show standard-input speedups. Values below one indicate a slower median.

| Workload | Long size | Before | After | Speedup | Java 25 | .NET 10 | Warm | Cold |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| binary-trees | 19 | 3.1706 | 2.0129 | 1.575× | 0.3091 | 0.8305 | 1.710× | 1.658× |
| closures | 200,000 | 2.1768 | 2.1376 | 1.018× | 0.7475 | 0.7892 | 1.003× | 1.021× |
| collatz | 8,000,000 | 1.7330 | 0.0885 | 19.578× | 1.4697 | 1.4563 | 16.264× | 1.994× |
| dispatch | 150,000 | 0.8809 | 0.7728 | 1.140× | 1.1774 | 0.5401 | 1.112× | 1.009× |
| fannkuch | 11 | 2.4821 | 2.7283 | 0.910× | 1.6503 | 1.8588 | 0.994× | 1.008× |
| hash-map | 2,400,000 | 0.9257 | 0.9096 | 1.018× | 0.9470 | 0.0942 | 1.088× | 1.110× |
| mandelbrot | 6,000 | 2.3159 | 2.2935 | 1.010× | 1.4875 | 1.5231 | 0.981× | 1.006× |
| matrix-multiply | 1,100 | 1.2960 | 1.2175 | 1.064× | 0.7874 | 0.7573 | 1.000× | 1.021× |
| nbody | 35,000,000 | 3.2669 | 3.2138 | 1.017× | 1.5205 | 1.4887 | 1.028× | 0.990× |
| object-churn | 100,000 | 3.1676 | 3.2117 | 0.986× | 0.9297 | 0.7838 | 1.006× | 0.972× |
| parse-results | 70,000 | 2.5918 | 3.4395 | 0.754× | 1.1205 | 0.9460 | 0.990× | 0.936× |
| sha256 | 300,000,000 | 3.1641 | 2.8612 | 1.106× | 0.9513 | 0.9617 | 1.107× | 1.027× |
| sieve | 140,000,000 | 0.5446 | 0.5751 | 0.947× | 0.4410 | 0.4060 | 1.001× | 0.970× |
| sort | 15,000,000 | 2.0808 | 1.7184 | 1.211× | 1.4638 | 1.2789 | 1.141× | 0.984× |
| spectral-norm | 4,500 | 1.2859 | 1.2901 | 0.997× | 0.6411 | 0.6489 | 1.002× | 1.001× |
| string-building | 25,000,000 | 1.8854 | 1.6805 | 1.122× | 0.7200 | 0.5334 | 1.164× | 1.007× |
| text-split | 2,000,000 | 3.7864 | 3.5771 | 1.059× | 0.8783 | 1.1048 | 1.062× | 0.992× |

### Checks on slower medians

Every long workload with an elapsed or CPU time ratio below 0.98 was rerun at its original size on CPU 6. The original rows above remain in the aggregate. Four pairs alternated order, with one warmup and two samples per process. Ratios use medians of process medians.

| Workload | Original elapsed | Repeat elapsed | Repeat CPU |
|---|---:|---:|---:|
| fannkuch | 0.910× | 0.991× | 1.000× |
| parse-results | 0.754× | 0.986× | 0.997× |
| sieve | 0.947× | 0.992× | 0.992× |

The large initial losses did not reproduce. The first parse-results comparison used 2.525 vs 2.546 seconds of CPU for 2.592 vs 3.440 seconds of elapsed time. The repeat still shows a small loss. Standard warmed Mandelbrot also measured 1.9% slower. These observations cannot rule out small regressions.

## Method and limits

Linux x86-64, Ryzen 7 9800X3D, GCC 14 Release, idiomatic arithmetic, GPU off, no performance counters. Other cores ran tests. The machine shared frequency, memory bandwidth and cache. Short elapsed samples in particular include scheduling noise. The measurements describe this host.

The final Neura pair ran on CPU 6. Long inputs used two warmups and three samples per process. The peer pass used CPU 7 with JMH and BenchmarkDotNet, the same inputs, warmups and sample counts, and a Neura control. The final register-copy change was measured in the CPU 6 pair. The two passes used byte-identical images for each Neura arm, with matching step counts and heap peaks. The same peer timings supply both columns, so the absolute peer comparison is approximate. The CPU 7 pass, before the last copy grouping change, independently measured 0.495× to 0.640× vs Java 25 and 0.425× to 0.550× vs .NET 10.

Standard cold timings are the medians of seven launches. For standard warmed results, eight processes per arm ran the official warm runner on the same images, with order alternating, three warmups and seven samples per process. The table uses the median of process medians. A separate single-process warmed sweep gave 1.246×. Recompilation changed the logical charges for hash-map, string-building and text-split. Fixed-image comparisons check step and heap invariants separately.

The following commands reproduce the individual passes with separate baseline and candidate trees. Point each Neura variable at its executable. Use a JDK 25 installation, .NET 10 SDK and the harness dependencies documented in the [benchmark guide](../../docs/Benchmarks.md). Use fresh output directories for repeated runs.

```sh
python3 scripts/bench-wall.py --neura "$BASE" --candidate "$CANDIDATE" \
  --no-perf --no-java --no-dotnet --track cold --runs 7 --out-dir build/cold
python3 scripts/bench-wall.py --neura "$BASE" --candidate "$CANDIDATE" \
  --no-perf --no-java --no-dotnet --track warmed --warmups 3 --runs 7 --out-dir build/warm
python3 scripts/bench-wall.py --neura "$BASE" --candidate "$CANDIDATE" \
  --no-perf --track warmed --long --warmups 2 --runs 3 \
  --jdk java25="$JDK25" --dotnet "$DOTNET_ROOT/dotnet" --out-dir build/long
```

## Where the time went

These are separate experiments. Their ratios overlap and cannot be multiplied.

- **Task execution.** The earlier 11.66× two-core result compared this branch with an older ancestor. The parallel scheduler was already in the baseline here. The remaining gap was in reference-scheduled task images. Default tier selection requested function programs even when the scheduler could only run them through the interpreter. Keeping native single-frame regions available reduced the time for 64 arithmetic tasks on one CPU from 2.89 s to 0.71 s over three alternating runs. At four CPUs both versions took about 0.16 s. A repeat on the final build measured 4.07× on one CPU and 1.07× on two. The output and 384,002,735 logical steps matched. Explicit scheduler, tier and GC selections still apply.
- **Code outside a step budget.** A single function with a step limit used to exclude an entire image from function programs. The runtime now selects a single-frame region while a budget is active. It returns to the dispatcher before entering a budgeted function. With an unchanged 400,000-iteration string-building image containing a budgeted function, five alternating launches measured 739 to 43 ms. Retrying proofs of hot unhinted blocks and refreshing program entries reduced a legacy image from 1,203 to 68 ms. These are targeted reproductions. Current ordinary string-building images were already much faster.
- **CPU fleets.** With ten members, a window of three and a shared cache, the median across 11 paired runs of the counts fixture fell from 14.92 to 1.27 ms of warm CPU time. Cold CPU time fell from 21.78 to 8.57 ms. Starting compilation immediately slowed allocation-heavy cases. Waiting for 512 rounds of stable heap charge removed that penalty on object churn and hash-map. This affects the Fleet API. The ordinary CPU-only serial CLI path does not use it.
- **Compiler.** Six alternating process pairs on mixed string hashes gave 1.40× warm speedup. At 64 bytes it was 1.62× and at 4,096 bytes 3.86×. A one-byte-only input cost 4.39 vs 4.28 ms for two million hashes, a loss of about 0.06 ns per call. Cold time improved from 9.15 to 7.81 ms. An isolated 150,000-call float equality test fell from 84.37 ms to 0.20 ms with the same graph results and logical steps. The optional proof turns the checked graph into integer bit operations. The very large ratio applies only to that former fallback.
- **Native loops and frames.** The compiler finds loop headers across call resumes in Tier 3. Doing this in Tier 2 changed warmup and broke two inlining tests. Reusing scratch loads reduced the NBody inner edge from 51 moves to 34 while keeping all 24 frame stores. Only eligible self calls use native frame links by default. Read-only speculative recursion can discard scratch frames and repeat the original call on failure. Recurrence reuse applies to a closed integer loop with a checked trip counter, uniform step cost and a path back to its preheader. It uses no program name or workload constants. The 2, 8 and 16 MiB tables took about 239, 85 and 74 ms respectively on long Collatz. The chosen 8 MiB maximum is per qualifying native activation chain, demand paged and released on return. It increases possible host memory use without changing the logical heap charge.
- **Libraries.** Dense growth keeps the original entry lists. Reindexing uses cached hashes. Explicit trim and tombstone removal still compact. The standard hash-map input dropped from 51,436,806 to 44,096,528 steps and from 2,157,295 to 1,588,217 peak cells. Integer appends copy the decimal text directly to the builder's byte list. The temporary decimal string remains because the direct formatting trials lost on cold runs or grew the image. The fast UTF-8 path checks both allocations before publishing the first handle, including when both need the same allocator class.
- **WebAssembly.** List runs stop at slice, storage, step and collection boundaries. Node checked 60 cases against native execution, including individual-step slices and a limit in an append loop. Busy idle callbacks still leave proofs queued so the page can serve input. Timing under Node does not measure UI latency.

## Decisions from the comparison

A shared resume-code trial increased hash-map machine code from 235,590 to 245,812 bytes without a warm benefit. Object churn stayed at 707,947 bytes in that trial. In the final combination, a separate native profile on an unchanged object-churn image at size 1,000 recorded 707,843 bytes of generated code against 916,363 before. Wider inlining also cost cold time. Neither change shipped. The release verifier still rejects invalid inlined programs. In a sampled run there were two such checks on object churn totaling about 2 ms and none on NBody or Mandelbrot. The frame pass already specializes each entry before pruning. Dropping reference slots, initialization state or suspended frames would break collection or recovery. Constant flag encodings are smaller while recovery still writes the same values.

Scalar field and element writes no longer invalidate reference graph snapshots. Reference writes retain the required barriers. Native object allocation can continue between incremental capture slices. Treating all scalar objects as leaves suppressed a required background trace and slowed the binary-tree control by about 5%. Enlarging the soft window eightfold raised text-split peak cells from 34,720 to 264,112 and increased collector CPU time. Both experiments were discarded.

The runtime retains stable handles, nonmoving allocation, the shared heap lock and the reference frame fallback. A moving nursery, raw pointers across calls, a new general calling convention or concurrent access to unpinned storage would need new lifetime and recovery mechanisms. This work does not establish their safety or speed. The scheduler now caches buffered channels weakly and retries scalar work after a state-dependent bailout. Workers still get fresh request state and bindings. The default process isolation remains unchanged.

## Execution checks

Both versions of the runtime ran fixed images at matching inputs and limits. All 278 comparisons agreed, including 151 expected failures. Eight traces matched byte for byte and replayed across versions in both directions. Another 216 comparisons against Tier 0 covered direct and dispatched calls around step limits. The checked-in fast-path test includes a varying-dependency loop and mutating recursion where the shortcuts must stay disabled. The allocation test checks text and result allocation in the same size class, free-list and bump-pointer combinations, and failure without partial consumption.

The independently linked candidate used for the final timing pass had identical executable code and an identical static NVM archive to the CMake rebuild. The temporary library search path differed. Relinking the benchmark archive with the ordinary search path reproduced the shared library byte for byte.

The full Release suite ran alongside the measurements. It passed 716 of 719 tests. All three failures passed separately. The project-build test copied a dynamic runner away from its shared library. It passed with the build's `lib/neura` on `LD_LIBRARY_PATH`. The service and GC cases are detailed below. The suite began before the last changes to fleet admission, UTF-8 preflight, recurrence capacity, recursion fallback, binding allocations and register moves. It was not repeated in full after those changes.

The final rebuild passed 22 focused tests covering the backend, register allocation, heap, host, concurrency, tiers, step clamps and native fallback paths. With frame hooks enabled, the new test is present exactly once in both the configured tests and the Linux inventory. Comparing the local configuration against the CI inventory produced the same 195 differences before and after. This local configuration differs from the CI runner.

The multi-core service parity check saw variable fan-out results. Two automatic-scheduler captures on the baseline differed in 15 files. The candidate's direct and service captures differed in 26. Under the reference scheduler, all 482 files across 159 cases matched in both comparisons. The service parity test also passed pinned to one CPU. Byte-identical automatic schedules remain unverified.

A concurrent marking diagnostic can miss the list observation after a collection when the helper is still busy. Over 100 runs per arm on the same Tier 0 image, this happened five times before and twice after. All 200 executions agreed on the result, 5,139 steps and 303 peak heap cells. The collector reported zero mark mismatches. The complete diagnostic passed three consecutive isolated runs.

## Service target

The [scheduler objective](../../docs/design/NVMMulticoreScheduler.md) is 1.50× the sustainable throughput of an optimized Java virtual-thread service at comparable resources and latency. Its weighted geometric mean requires predeclared weights and valid workload ratios. Mandatory failures cannot be dropped from the aggregate. The [service protocol](../bench-service/README.md) requires controlled runs, a calibrated generator and valid workload evidence. Neither a fixed offered rate nor single-thread program timings establish that score.

In a separate server-only diagnostic using two service CPUs, two generator CPUs and 64 connections, all 168,000 measured responses passed the W1 checks. At 4,000 offered requests/s, the median of three run-level p99 latencies fell from 3.825 to 1.143 ms with one-shot workers and from 1.921 to 0.922 ms with reusable workers. At 2,000/s the one-shot p99 rose from 0.787 to 1.200 ms in the first series, then fell from 1.284 to 1.115 ms in a reverse-order check. Reusable readiness rose from 8.89 to 14.94 ms as the zygote proved hints before accepting work.

Several generator dispatch p99 values exceeded 0.2 ms. Those short, two- or three-second samples on a shared machine cannot replace 120 seconds of warmup and 900 seconds of measurement per slot on a dedicated host. No qualifying W1–W10 aggregate is available.

### One-core W1 diagnostic with Tomcat

A second check used the combined build, the original service image, CPUs 6 and 7 for service and generator respectively, and 64 HTTP/1.1 connections. Tomcat 11.0.30 used OpenJDK 25.0.5.1 with a 512 MiB heap, G1 and one virtual-thread carrier. Neura used the reference scheduler and eight zygote workers, either one request each or up to 100,000 requests each. The three passes rotated launch order. Each fresh server warmed for eight seconds at 2,000 requests/s. The driver then offered 2,000 and 4,000 requests/s for three seconds each with a 100 ms deadline.

Counts sum the three measured windows. The columns for p99 show the median of the three run-level percentiles in milliseconds, including dispatch delay. Missed deadlines and expired work count against the result.

| Service | Successes at 2,000/s | p99 | Successes at 4,000/s | p99 | Dispatch p99 at 4,000/s |
|---|---:|---:|---:|---:|---:|
| Neura one-shot before | 18,000/18,000 | 2.928 | 3,690/36,000 | 127.657 | 111.658 |
| Neura one-shot after | 18,000/18,000 | 2.392 | 8,767/36,000 | 121.712 | 105.713 |
| Neura reusable before | 18,000/18,000 | 3.242 | 20,457/36,000 | 191.975 | 175.975 |
| Neura reusable after | 18,000/18,000 | 1.498 | 36,000/36,000 | 2.379 | 1.056 |
| Java virtual threads | 18,000/18,000 | 2.277 | 36,000/36,000 | 0.850 | 0.346 |

The reusable candidate completed the offered load, but its 4,000/s p99 exceeded the 2 ms objective. The default one-shot configuration overloaded. All five configurations missed the 0.2 ms generator dispatch gate. These observations cannot establish a maximum sustainable rate, parity or a Java throughput ratio. The [worker isolation contract](../../docs/runtime/ServerHost.md) explains why reuse remains a separate choice.
