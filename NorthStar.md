# Neura Performance North Star

## 1. Mission

Neura should match and ultimately exceed the best optimized C#, Go, and Java implementations for representative general-purpose applications, and match or beat optimized safe Rust where the workload and guarantees are comparable. For full-stack development, Neura should rival the fastest eligible browser implementations and exceed the sustainable request throughput of the strongest comparable stack running on Bun, Node.js, or an adjacent runtime.

Keep memory safety, predictable resource use, portability, and the abstractions that make Neura productive. Full-stack tooling is an advantage, but it must not come at the expense of general computation, concurrency, data processing, desktop software, infrastructure, CLI tools, or constrained deployments.

Measure **correct application work completed with the same resources**. Allocation rates, instruction throughput, collection pauses, and raw HTTP throughput explain results; they cannot substitute for an application result.

## 2. Targets and milestones

The first measurable north-star target is **NPI-Managed ≥ 1.50** against the strongest eligible managed/runtime implementation on each required workload. A score of 1.50 means 50% more goodput or one-third less elapsed time for the same work. It does not mean a 50% reduction in elapsed time.

| Dimension | Target |
| --- | --- |
| Optimized Go | NPI-Go ≥ 1.50 on the comparable suite |
| Optimized safe Rust | NPI-Native ≥ 0.90 milestone; ≥ 1.00 for parity, then > 1.00 on a representative suite |
| C# and Java, JIT and AOT | 1.25–1.50× aggregate supporting target; compete with the strongest eligible configuration on each workload |
| Node.js and Bun (TypeScript/JavaScript) | 2–3× versus Node.js; 1.5–2× versus Bun JIT on matched suites; establish Bun AOT baseline independently |
| Native C | 0.85–1.00× on comparable computation as an unrestricted reference, not part of NPI-Managed |
| Full-stack server | Match, then exceed, the fastest eligible Bun or adjacent implementation in correct responses/s at equivalent latency, errors, security, and total resource limits; supporting target ≥ 1.50× optimized Go goodput |
| Browser frontend | Reach parity with the fastest eligible frontend on representative loading and interaction workflows, then exceed it where Neura can do so without worsening responsiveness, payload size, or compatibility |
| Minimal cold native launch | Single-digit milliseconds; target < 5 ms on specified reference hardware |

Milestones: reproducible baseline → **1.00** parity → **1.10** initial advantage → **1.25** intermediate → **1.50** north star → **2.00** stretch. These are engineering goals, not current Neura results or universal guarantees. The Rust milestone does not cap the ambition. An aggregate win cannot excuse a failure on a mandatory workload or guardrail.

A 100× subsystem speedup can matter, but measure its impact on the whole program. If it affects only 10% of elapsed time, Amdahl's law caps the overall gain at about 1.11×: `1 / (0.90 + 0.10/100)`.

## 3. Competitive configurations

| Ecosystem | Why compare | Eligible optimized configurations to evaluate |
| --- | --- | --- |
| C# | Broadest architectural peer: managed memory, general-purpose and full-stack development | Optimizing .NET JIT with dynamic PGO; .NET Native AOT |
| Java | GC, warm throughput, and long-lived services | Warm HotSpot C2 or Graal JIT; GraalVM Native Image and PGO where supported |
| Go | Native startup, concurrency, networking, and infrastructure | Optimized native builds, including Go PGO |
| TypeScript/JavaScript | Full-stack development and frontend ecosystem | Node.js/V8; Bun/JavaScriptCore; Bun AOT as a separate track; strong browser-native JS or Wasm where appropriate |
| Rust | Safe native computation and resource control | Optimized safe Rust with LTO, PGO, and CPU targeting where supported and reproducible |
| C/C++ | Native performance context | Optimized release with equivalent algorithms; record LTO, PGO, CPU flags, unsafe operations, and native libraries |
| Python | Scripting, automation, and accessibility context | Relevant optimized production interpreter or compiler |

**AOT, JIT, and PGO.** AOT moves code generation ahead of launch. JIT can exploit runtime type and branch behavior and may win after warmup. Measure cold startup, warming, and steady state separately; include deployment size and build/training cost in separate reports. Investigate Neura PGO for inlining, layout, specialization, devirtualization, and branch placement. PGO training and evaluation inputs must be disjoint, with the same policy for competitors.

**Compiled TypeScript.** Conventional TypeScript compilation emits JavaScript; the output runs on an engine such as V8 or JavaScriptCore. [Bun's standalone executable mode](https://bun.sh/docs/compiler/executables) bundles an application with Bun without inherently turning it into native machine code. [Bun AOT](https://bun.sh/docs/compiler/aot), invoked with `bun compile` or `bun build --compile --aot`, generates native code ahead of time and can use TypeScript type information. It still relies on the Bun/JavaScriptCore runtime, and some code can fall back to runtime execution. Treat it as a distinct configuration, with its exact version, coverage, and limits recorded. See [Bun's AOT architecture](https://bun.com/bun-aot-how).

## 4. Published references

These external measurements provide context. They were not run under Neura's benchmark rules, are not measurements of Neura, and do not establish performance ceilings.

### General computation

[benchLANG](https://github.com/GlebOlsen/benchLANG#results) reports these elapsed times for its November 15, 2026 run (two runs per language, CPU held at 3.5 GHz). Relative speed below is Go's published aggregate time divided by the competitor's, not an NPI.

| Runtime | Total (s) | Speed vs. Go | Primes | Fibonacci | Mandelbrot | Trees | k-nucleotide | Text | Dispatch |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| C | 4.35 | 1.41× | 0.75 | 0.66 | 0.55 | 0.50 | 0.66 | 0.69 | 0.55 |
| Rust | 4.73 | 1.30× | 0.75 | 1.22 | 0.55 | 0.55 | 0.71 | 0.39 | 0.56 |
| C++ | 5.93 | 1.04× | 0.75 | 0.66 | 0.55 | 0.56 | 2.48 | 0.33 | 0.61 |
| C# | 6.08 | 1.01× | 0.75 | 1.49 | 0.56 | 0.47 | 1.54 | 0.52 | 0.74 |
| Java | 6.12 | 1.00× | 0.75 | 1.57 | 0.57 | 0.14 | 1.55 | 0.63 | 0.91 |
| Go | 6.14 | 1.00× | 0.75 | 2.32 | 0.56 | 0.35 | 1.15 | 0.43 | 0.58 |
| JavaScript / Bun | 9.38 | 0.65× | 0.76 | 2.90 | 0.58 | 0.28 | 2.81 | 0.97 | 1.08 |
| JavaScript / Node.js | 12.67 | 0.48× | 0.76 | 4.44 | 0.57 | 0.65 | 3.58 | 1.03 | 1.65 |

Columns after relative speed are seconds. Rounded values may not sum to the published totals. C#, Java, and Go cluster in the aggregate while leading on different workloads. These JavaScript rows are not Bun AOT measurements. The source uses summed elapsed time; Neura uses a weighted geometric mean of matched ratios.

### Native C# and Java

Selected **elapsed** times from the [Computer Language Benchmarks Game AOT comparison](https://benchmarksgame-team.pages.debian.net/benchmarksgame/fastest/csharpaot-graalvmaot.html), accessed December 13, 2026:

| Workload | C# Native AOT | Java Native Image | Faster selected implementation |
| --- | ---: | ---: | --- |
| Fannkuch-redux | 2.16 s | 9.26 s | C# 4.29× |
| N-body | 3.13 s | 6.02 s | C# 1.92× |
| FASTA | 1.14 s | 1.11 s | Java 1.03× |
| Binary trees | 6.22 s | 3.90 s | Java 1.59× |

Implementations differ in algorithm, parallelism, CPU use, and memory representation. Several rows are flagged for potentially unsafe operations, hand-written vector code, or FFI, and the source marks binary trees as contentious. This is neither a controlled safe-code comparison nor a language ranking.

### Full-stack server

Selected [TechEmpower Round 23 Fortunes](https://www.techempower.com/benchmarks/?section=data-r23) results measure a PostgreSQL-backed HTML response with sorting, rendering, escaping, and HTTP handling. The round is dated February 24, 2025 in the published results; see the [release announcement](https://www.techempower.com/blog/2025/03/17/framework-benchmarks-round-23/) for hardware context.

| Ecosystem | Selected configuration | Requests/s |
| --- | --- | ---: |
| Rust | may-minihttp | 1,327,378 |
| Go | fasthttp-prefork | 959,399 |
| Go | go-pgx-prefork-quicktemplate | 715,433 |
| Java | Helidon 4 | 696,144 |
| C# | ASP.NET Core Native AOT | 691,655 |
| Java | Micronaut | 660,238 |
| TypeScript / Bun | Elysia PostgreSQL (`elysia-postgres`) | 284,990 |

These are selected best reported rates for individual configurations. They do not prove equivalent memory budgets, service guarantees, security, or tail latency. The verified Elysia row is a Bun reference, not a Bun AOT baseline or a ceiling for Bun. Benchmark the strongest eligible stacks on the current test; do not pick an easier framework merely because it has a published number.

### Browser frontend

Measure browser performance separately. Hold browser, device, network, input data, rendered content, and functionality constant. Compare against the fastest eligible approach for that workload, including static output where equivalent, optimized JavaScript, and Wasm where it fits. Include compressed and loaded bytes, time to usable content, hydration and startup cost, interaction latency, long tasks, layout stability, memory, client computation, and JavaScript interoperability. Test an ordinary laptop and constrained mobile hardware, with both cold and cached assets. A faster server or a smaller bundle cannot alone establish a faster frontend.

## 5. Neura Performance Index

Compute a ratio for each eligible, correctly completed workload:

```text
Fixed work:  score_i = reference_elapsed_time_i / neura_elapsed_time_i
Throughput:  score_i = neura_sustainable_goodput_i / reference_sustainable_goodput_i
Startup:     score_i = reference_startup_latency_i / neura_startup_latency_i
Aggregate:   NPI = exp(sum(weight_i * ln(score_i)))
```

Here **goodput** is successfully completed, correct work per second under predefined latency, error, CPU, and memory limits. A failed mandatory workload makes its category and headline index incomplete. Show the failure; do not drop the row or redistribute its weight. Scores must be positive and weights must sum to one. See [SPEC CPU 2017's geometric-mean convention](https://www.spec.org/cpu2017/Docs/overview.html) for precedent; Neura's weights and suite are independent.

- **NPI-Managed:** Headline comparison against the strongest eligible implementation for each workload across C#, Java, Go, Node.js, and Bun, including applicable JIT and AOT modes. Go is grouped here as a GC-managed, natively compiled peer. Freeze the comparator selection, versions, safety rules, and flags for each benchmark release. Keep the old baseline available when publishing a refresh.
- **NPI-Go:** Independent reference against optimized Go for required workloads with equivalent implementations.
- **NPI-Native:** Separate suite for optimized safe Rust on comparable native work. C/C++ and unrestricted Rust results can provide context; they do not change the safe Rust score.
- **Browser scorecard:** Separate from server throughput and native execution. Report coverage and missing equivalences; do not fold incompatible browser and native timings into one score.

### Proposed workload weights

| Category | Weight | Representative work |
| --- | ---: | --- |
| General computation | 30% | Sorting, searching, numerical and graph work, parsing, regex, compression, hashing, collections, strings, generics, recursion, dispatch |
| Memory-management-intensive applications | 20% | Object graphs and cycles, mixed lifetimes, bursts, resizing, large objects, fragmented heaps, cross-thread references, sustained reclamation |
| Backend and networking | 20% | HTTP routing and keep-alive, HTTP/2 and HTTP/3 where appropriate, JSON, queries and pooling, WebSockets, streams, files, TLS, backpressure, cancellation |
| Full-stack applications | 15% | Database-backed workflows, authenticated and authorized APIs, sessions, forms, middleware, templates, SSR, reactive state; browser published separately |
| Concurrency and parallelism | 10% | Tasks, scheduling, channels, synchronization, concurrent collections, work stealing, contention, CPU/I/O mixes |
| Startup and CLI | 5% | Minimal launch, module loading, daemon handshake, SDK runner, arguments, file tools, repeated process launch |
| **Total** | **100%** | Backend plus full-stack: **35%** |

Give each workload one primary category. Predeclare workload-level weights, constraints, input sizes and shapes, and which workloads are mandatory. Cover small, medium, and large cases and real applications. Keep isolated instruction, allocation, and GC microbenchmarks in a diagnostic suite.

## 6. Secondary guardrails

| Metric | Proposed target |
| --- | --- |
| GC pause p99 / p99.9 | < 100 µs / < 1 ms on predeclared representative workloads |
| Memory-management throughput loss | < 2% intermediate; < 1% long-term where a valid equivalent baseline exists |
| Highly parallel work on eight cores | ≥ 90% efficiency, or ≥ 7.2× speedup on an eligible fixed-work workload |
| Physical memory | Competitive with or below Go for comparable workloads; no unbounded growth from runtime leaks |
| Safety and correctness | Mandatory, including isolation, required validation and concurrency guarantees |
| Full-stack goodput and frontend responsiveness | Meet the predeclared latency, error, functionality, and resource budgets at the stated load |

Parallel efficiency is `(T1 / Tn) / n`, where T1 and Tn are elapsed times for identical work. Estimate memory-management throughput loss as `1 - (managed_goodput / equivalent_reference_goodput)` only when both executions reclaim memory under real, bounded conditions. Turning collection off and letting memory grow indefinitely is not a valid equivalent. Without a credible reference, publish measured pauses, stalls, and controlled changes to a single mechanism instead. Keep GC pauses distinct from request tail latency.

## 7. Runtime architecture

### Concurrent collection

Move marking, sweeping, reclamation, and resource preparation off the critical path where measurement justifies it. Evaluate incremental roots, concurrent or parallel phases, generational or region-oriented policies, background compaction, relocation when beneficial, and adaptive pacing. Maintain an exact, safe fallback when the collector is behind, resources run low, or a concurrent phase cannot establish coverage. Never reclaim a reachable object. Define mutator assistance, backpressure, and allocation-failure behavior before treating any collector as production-ready.

Verify roots in stacks and registers, reference overwrite and publication, concurrent mutation, aliases, cycles, cross-thread handoffs, cancellation, shutdown, saturation and failure. Where supported, verify weak references, pinning, large objects, and finalization. Use race, stress and architecture-specific memory-ordering tests. Keep pauses, barriers, bandwidth, contention, fragmentation, and allocation stalls visible in the evidence. A background collector still consumes the application's resource budget.

### Allocation and predictable resource use

Use escape and lifetime analysis, scalar replacement, and safe stack or region placement to remove heap allocations where lifetimes permit. A reserved chunk of stack memory cannot give an escaping value a safe lifetime. For objects that need the heap, evaluate local bump-pointer paths, size-class pools, bounded reserves, arena lifetimes, and off-path refill and page preparation. Measure misses, wasted reserves, page faults, cache effects, and refill stalls. Retain deterministic cleanup for scarce external resources such as sockets and file descriptors rather than relying on GC timing.

### Application, daemon, and SDK runner

| Component | Responsibility to evaluate |
| --- | --- |
| Application runtime | Local allocation, typed barriers, safe publication, task execution, critical synchronization |
| In-process background workers | Tracing and reclamation, memory preparation, and housekeeping that can access the heap safely |
| Daemon | Coordination, resource policy, reusable infrastructure, telemetry, or preparation that demonstrably benefits from process separation |
| SDK runner | Launch and lifecycle coordination without charging unnecessary overhead to steady-state execution |

Avoid synchronous daemon round trips for ordinary allocations. Cross-process collection requires an explicit safe shared-memory and synchronization design; it is not the default assumption. Benchmark native standalone, SDK runner, and daemon-assisted execution separately. Charge cold-daemon startup in cold scenarios; report idle and incremental costs for warm daemon reuse across concurrency levels. Test daemon restart, failure, cleanup, contention, and isolation. These are design responsibilities, not claims about all existing Neura paths.

### Full resource accounting

Count all application threads and processes, the daemon and workers, the SDK launcher and helpers, collector metadata, speculative allocation, IPC, synchronization, and any required service overhead. Separate reserved virtual address space, committed bytes, resident bytes, and proportional physical memory. Do not double-count shared pages. Use cgroups or equivalent process accounting where feasible. Report total CPU-seconds (not foreground only), memory footprint, and energy where measurable. Use the same database, workload, and accounting boundary for each stack.

## 8. Compiler and library priorities

Profile before optimizing and measure the whole application afterward.

1. Remove avoidable allocations with escape and lifetime analysis, scalar replacement, safe stack promotion, and efficient value layouts. Reduce boxing and improve locality.
2. Improve generated code with inlining, devirtualization, generic specialization, interprocedural and whole-program optimization, and proven redundant-check elimination. Pursue vectorization, loop transforms, CPU-specific instructions with portable fallbacks, LTO, and PGO.
3. Reduce scheduler and synchronization overhead through cheap common paths, batching, contention reduction, and correct work distribution.
4. Improve strings, collections, parsing, serialization, database access, and network I/O. Measure startup separately and tune module loading and lazy initialization where safe.

Preserve required bounds checks, overflow semantics, task guarantees, observable behavior, and failure handling unless a sound proof justifies removing the operation. Keep tuning flags and training input reproducible.

## 9. Benchmark integrity and reporting

- Use the same hardware and configuration: architecture, CPU/frequency policy, cores, RAM, OS, affinity, runtime versions and flags, CPU and memory caps, relevant browser and network profiles. Report results by platform before cross-platform aggregation.
- Separate matched algorithms and semantics from best-idiomatic ecosystem comparisons. Run a safety-equivalent primary track and a separate unrestricted track for native libraries or unsafe tricks. Do not merge them into the headline.
- Keep validation, escaping, authentication, precision, durability and failure behavior equivalent. Check outputs or traces before timing. Disallow hardcoded outputs, hidden work, unfair library substitutions, profile leakage, and work eliminated solely by the benchmark setup.
- Fix cold/warm procedures and dependency settings. Use long enough steady-state tests to expose queueing, throttling, sustained allocation, memory growth, and failures. Measure correct goodput under an explicit p95/p99 latency and error threshold; report saturation separately.
- Interleave or randomize independent repetitions, report dispersion and uncertainty, and retain raw samples. Publish the Neura and reference revisions, commands, datasets, sample count, hardware, and resource boundary. Keep superseded baseline versions available.
- Publish workload and category results, NPI-Go, NPI-Managed and NPI-Native, browser measures, startup, goodput, p50/p95/p99/p99.9 and maximum observed latency, peak memory, total CPU cost, and relevant diagnostics. Disclose unsupported workloads, timeouts, failures, and any exclusions. Label targets, estimates, and external references separately from measured Neura results.

## 10. Roadmap and acceptance gates

| Phase | Work and exit criteria |
| --- | --- |
| **1. Establish evidence** | Build a reproducible, correctness-checked suite. Capture cold and warm baselines for standalone, SDK and daemon where supported. Profile generated code, allocation, GC, scheduler, locking, IPC and external dependencies. |
| **2. Improve the critical path** | Eliminate avoidable allocation, contention, round trips and hot-path overhead. Land compiler and runtime changes with representative wins and no safety regressions. Demonstrate competitive parity. |
| **3. Validate concurrency and preparation** | Prove root and mutation coverage, fallback at heap limits, and correctness under pressure and shutdown. Compare concurrent phases and predictive refill with standalone passes; bound CPU and memory, report pauses and throughput. |
| **4. Raise application performance** | Expand PGO, specialization, vectorization and layouts; improve networking, database, serialization, SSR and frontend behavior. Pursue 1.10, 1.25, and 1.50 while preserving the guardrails. |
| **5. Prevent regressions** | Run correctness and diagnostic tests in CI. Run dedicated repeated performance jobs on stable hardware, calibrate regression thresholds, freeze versions, and retain historical results. Require reproducible evidence for claims. |

A subsystem result earns its place by making representative applications faster or more responsive under the same budget. Neura's defining performance achievement should be useful application work at native-class speed, including in a full-stack application, without sacrificing the guarantees that let developers rely on it.
