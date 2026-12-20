# Runtime optimization measurements

The [20 December follow-up](runtime-optimization-2026-12-20.md) compares the next runtime changes with `9b87e419f`, including all 17 programs and the W1 diagnostics.

These are exploratory Linux x86-64 results for changes based on `77ad29166`.
The machine was a shared Ryzen 7 9800X3D with eight physical cores. Other
tests ran on separate CPUs during the single-core measurements. Frequency,
last-level cache and memory bandwidth were shared. None of the results
qualifies a release or establishes 1.50× throughput leadership.

## Measuring Tier 3

On Linux x86-64, set `NEURA_TIER3_PERF=map` to publish executable addresses
and sizes to `/tmp/perf-PID.map`. Set it to `dump` to also write
`jit-PID.dump` in the current directory. Run in a private writable directory
on an executable filesystem. Both files are created exclusively with mode
0600 and can contain program information. An existing file is left alone.
The loader publishes the final code for ordinary, lazy and OSR compilations,
with a separate symbol for the trampoline. The symbol identifies function,
program, variant and entry, without requiring source metadata.

On a host with access to performance counters, use the monotonic clock and
inject the dump before annotating. For example, from the repository root
with a Release build in `build-gc`, run

```sh
build-gc/neura build tests/bench-wall/neura/binary-trees.nra -o build-gc/trees.nvr
NEURA_TIER3_PERF=dump perf record -k 1 -e cycles:u -- \
  build-gc/neura-run --max-steps 1000000000 build-gc/trees.nvr -- 16
perf inject -j -i perf.data -o perf.jit.data
perf annotate -i perf.jit.data
NEURA_TIER3_COUNTS=1 build-gc/neura-run --stats --max-steps 1000000000 build-gc/trees.nvr -- 12
```

The counters report attempts at selected native operations, including
reference stores, and recorded exits and allocation outcomes. Counts measure
frequency. Use separate uninstrumented executions for timing. Keep the
environment fixed for the life of a shared tier cache. The native profile
test checks the dump header, load records, symbols, map, ordinary output
and logical statistics. The host denied hardware event sampling, so the
end-to-end perf annotation path remains unverified.

With counters enabled, all 17 standard-size workloads matched ordinary
stdout and `--stats`. The binary trees workload attempted 52,314,638
lookups, 14,984,566 allocations and 44,866,308 reference writes. Of the
allocations, 14,980,122 took the fast path. Text splitting issued 53,342
helper and 374,671 fast operations. These counts cover native code only.

## Native workloads

The warmed long-size comparison used CPU 6, two warmups and three measured
runs per workload, with the default arithmetic and no perf counters.
Each ratio is the geometric mean across all 17 workloads of peer median
elapsed time divided by Neura median elapsed time. The first candidate measured
0.5115× OpenJDK 21.0.13.1, 0.4972× OpenJDK 25.0.5.1 and 0.4376× .NET
SDK 10.0.404. Serial GC yielded 0.5150× and 0.4922× for the two JDKs.

```sh
taskset -c 6 python3 scripts/bench-wall.py --neura build-gc/neura \
  --track warmed --long --no-perf --warmups 2 --runs 3 \
  --jdk java25="$JDK25" --jdk java21="$JDK21" --dotnet "$DOTNET_ROOT/dotnet" \
  --out-dir build/managed-long
```

A second sweep on CPU 7 included the small-object reservation described below.
It used the same toolchains, sizes and sample counts. The other cores were
busy with builds and checks. Across the 17 workloads, the ratios were
**0.5080× Java 21, 0.4967× Java 25 and 0.4278× .NET 10**. The two Serial GC
ratios were 0.5044× and 0.4964×. Binary trees at depth 19 took 2.852 s
against 0.304 s for Java 25. The later parallel startup, append and
service changes do not run on these warmed single-instance paths.

The second sweep's per-workload results follow. Each ratio uses the
default runtime configuration for that peer. A ratio above one means
Neura ran faster. A separate pass after the final kernel updates
matched all 17 outputs, step counts and peak heap cell counts against
this sweep.

| Workload | Size | Neura seconds | vs Java 21 | vs Java 25 | vs .NET 10 |
| --- | ---: | ---: | ---: | ---: | ---: |
| binary-trees | 19 | 2.852 | 0.111× | 0.107× | 0.331× |
| closures | 200,000 | 2.041 | 0.354× | 0.418× | 0.385× |
| collatz | 8,000,000 | 1.609 | 0.951× | 0.892× | 0.825× |
| dispatch | 150,000 | 0.796 | 1.722× | 1.533× | 0.614× |
| fannkuch | 11 | 2.294 | 0.773× | 0.807× | 0.797× |
| hash-map | 2,400,000 | 0.777 | 1.736× | 1.200× | 0.118× |
| mandelbrot | 6,000 | 2.116 | 0.685× | 0.657× | 0.679× |
| matrix-multiply | 1,100 | 1.141 | 0.685× | 0.686× | 0.644× |
| nbody | 35,000,000 | 3.125 | 0.481× | 0.483× | 0.468× |
| object-churn | 100,000 | 2.946 | 0.299× | 0.245× | 0.254× |
| parse-results | 70,000 | 2.541 | 0.284× | 0.334× | 0.342× |
| sha256 | 300,000,000 | 3.126 | 0.291× | 0.292× | 0.304× |
| sieve | 140,000,000 | 0.441 | 0.738× | 0.709× | 0.646× |
| sort | 15,000,000 | 1.946 | 0.671× | 0.676× | 0.635× |
| spectral-norm | 4,500 | 1.243 | 0.515× | 0.508× | 0.515× |
| string-building | 25,000,000 | 1.852 | 0.334× | 0.369× | 0.273× |
| text-split | 2,000,000 | 3.724 | 0.245× | 0.248× | 0.284× |

A separate CPU 7 comparison used the same images with the warm runner built
against each SDK's own headers and library. Each row ran two baseline forks
then one baseline and one candidate fork, alternating the last pair's order
by workload. The full-size standard run used two warmups and five samples
per fork. Long used one warmup and three samples. The later changes to
multiworker channel transfers were made after building these runners.

| Sizes | Baseline / baseline | Baseline / candidate |
| --- | ---: | ---: |
| Full | 1.0021× | 1.0351× |
| Long | 1.0134× | 1.0312× |

All pairs matched stdout, logical steps and peak heap cells. The long-size
ratios ranged from 0.956× on sort to 1.157× on string building. Individual
baseline pairs varied by up to 13.4%, so these results give little evidence
for small differences on individual workloads.

For a separate kernel-only diagnostic, GCC at `-O3` compiled each version of
the C kernels. Five alternating samples on CPU 6 used a 1 MiB input starting
one byte into a buffer with every ninth byte a comma and all other bytes
`x`. The median CPU time for 96 SHA-256 calls fell from 238.834 to 39.124 ms.
For 192 calls counting comma offsets without writing them, it fell from
64.166 to 6.876 ms. The digests and counts matched. The wall suite's
`sha256.nra` implements its own rounds and does not call this digest kernel.

A second kernel-only test compared SSE2 ASCII scanning in UTF-8 validation
and AVX2 hashing to their scalar versions. Each of five paired samples on
CPU 7 made 128 calls with lengths from 1 MiB minus 10 through 1 MiB.
Input began at offset one and cycled through the printable ASCII bytes.
GCC at `-O3` measured median CPU times of 25.66 and 3.22 ms for validation,
76.83 and 16.03 ms for hashing. The checksums matched. The byte hash uses
the vector path at 4,096 bytes or more after checking CPU and OS support.
The additional kernel changes came after the managed-runtime timing run.
These isolated kernel speedups do not predict program speedups.

The reference scheduler's runtime identity comparison matched all 482 files
across 159 cases. Automatic placement differed on 24 fan-out files, including
a trace. A second run of the unchanged baseline also differed on 24 fan-out
files. This leaves byte-for-byte automatic scheduling identity unresolved.
The frozen held-out suite failed on retired `import:` syntax and an extension
source digest differed. A separate single-fork diagnostic used the ten fixture
paths at `77ad29166` and their current digests. All ten completed the startup,
source, prebuilt and warm comparisons. The repository manifests are unchanged.

### Garbage collection

Known sequence owners now use the old-entry log. Unknown owners retain the
coarse sequence barrier and a full log falls back to a scan. The concurrent
collector's write tracking is independent. The native handle lookup caches
the stable mapping and retains the checked paged fallback.

On Linux the first interpreter handle page no longer requires a 2 GiB
virtual mapping. The runtime populates the flat table from the existing
page on demand before native execution or growth, retaining holes.
Nonconcurrent Tier 3 code caches the page and a conservative upper handle
for objects with up to three fields. The bound allows four cells per
object and ends at the first of the handle, page and collection limits.
Larger allocations, appends and helpers that can change the heap discard
it. Chunk and free-list checks and zero initialization remain in place.

A separate alternating comparison of this reservation used four forks
per arm with two warmups and four samples per fork on CPU 6. It matched
output and statistics. Ratios of median times before and after were
1.025× on binary trees (16), 0.976× on object churn (10,000), 1.004× on
parse results (7,200), 0.987× on text split (125,000) and 0.986× on
string building (2,300,000). This does not establish an aggregate gain.
An argument-passing experiment was withdrawn after neutral results.

One early full-size run with `--tier-stats` on CPU 4 reported these p99 upper
bounds in microseconds. The original histogram used powers of two, so 127 does not
establish a p99 below 100. These measurements include different collection
frequencies and heap peaks.

| Workload | Default | NEURA_EXPERIMENT_GENERATIONS=1 |
| --- | ---: | ---: |
| binary-trees 16 | 2783 | 127 |
| hash-map | 51 | 31 |
| object-churn | 31 | 33 |
| parse-results | 23 | 26 |
| string-building | 274 | 7 |
| text-split | 15 | 15 |

On binary trees, the peak rose from 2,870,372 to 7,472,890 cells. A separate
size-15 run checked 1,176 generational collections against full traces with
`NEURA_GC_VERIFY_MINOR=1`. The default policy stays in place. A moving
nursery still needs a way to update or invalidate every live heap pointer
across an allocation, including pointers in generated code.

The updated histogram counts each microsecond through 127, rounding
durations up. Higher buckets remain logarithmic. In a follow-up on CPU 7,
five runs per arm compared the default settings to
`NEURA_EXPERIMENT_GENERATIONS=1 NEURA_GC_WINDOW=24576`. Every pair matched
stdout and steps. Values below are the range of p99 upper bounds across
the five runs, in microseconds.

| Workload | Default | Experimental |
| --- | ---: | ---: |
| binary-trees 16 | 2934–3382 | 80–123 |
| string-building 2500000 | 1658–3243 | 3 |
| object-churn 1000 | 32–52 | 28–106 |
| hash-map 150000 | 42–58 | 6–13 |
| text-split 100000 | 9–12 | 7–9 |
| parse-results 3500 | 23–30 | 19–26 |

For binary trees the median wall time went from 317.64 to 412.76 ms
and peak cells from 2,870,372 to 7,535,411. Even the experimental policy
exceeded the 100 µs p99 target on this loaded host.

### Request execution

In-process requests now use an atomic cancellation flag and budgeted
deadline checks. The reference path caps region runs at the next check
and rechecks before host effects. The parallel coordinator retains its
deadline. Process isolation remains the default. An expired request followed
by a fresh request is covered with both schedulers.

A two-second W1 loopback probe used 64 connections, 64 in-process slots,
a 100 ms deadline and a two-second warmup at 1,000/s. Service CPUs were 0–1
and generator CPUs 2–3. All 2,000 and 8,000 measured requests per arm had
correct responses. At 1,000/s and 4,000/s respectively, candidate p99 was
3.172 and 0.351 ms, baseline 0.482 and 0.376 ms, and Tomcat 11.0.30 with
JDK 25 virtual threads 1.153 and 1.769 ms. Candidate dispatch p99 at
1,000/s was 1.038 ms, above the 0.2 ms gate. There was no isolated,
calibrated load generator or sustainable W1–W10 comparison.

A follow-up used the same W1 settings, with a fresh host per arm.
Skipping unused service registrations on covered application images kept
each request's provider state private. The p99 latencies at 1,000/s and
4,000/s were 0.417 and 0.321 ms before that change, 0.311 and 0.266 ms
after it and 0.938 and 1.165 ms for Tomcat. All measured requests were
correct. Generator dispatch p99 stayed below 0.067 ms in these arms.
The offered rates are fixed, so these are latency observations only.

Linux now prefers persistent epoll when supported. A bounded DNS pool
overlaps name resolution for network-enabled in-process task images.
Version 1 of the resolver keeps its task cancellation policy. The parallel
trace records the overlap choice. The server tests send successive
requests with sibling lookups and replay the recordings without a host.

Local correctness probes for W3, W4, W5, W8, W9 and W10 ran with both
reference and parallel scheduling. W4 exposed duplicate JSON bytes under
parallel scheduling even on the original build. The scheduler now
commits the one current element of an append run and leaves loop control
to the circuit. A quadruple append has already written three bytes at
the backedge. Append and removal also advance the list version exactly
once. A compiled fixture checks exact bytes, version, steps, heap and
stack peaks, limits and replay with and without optimization. It also
exposed a static object constant being charged to the heap. The parallel
runtime now charges it to its static region and reports initialization
limits as replayable traps before dispatch.

### Browser

The Wasm runtime now enumerates constant and global reference roots and
decodes a report directly from linear memory before copying retained
payloads. The built-in UI handler can decode operation bytes directly
from a compact commit report. Manual advances, custom handlers and traces retain the
ordinary value wire. Standalone adapter installations must include
`ui-wire.mjs` alongside `nvm.js`. The keyed diff already uses a longest
increasing subsequence.

The times below cover 200 clicks and 50 reversals of 1,000 rows with
compact commit reports. All times are in milliseconds. Chromium reported zero tasks over 50 ms and detected the 80 ms
positive control. Firefox lacked long-task reporting.

| Browser | Implementation | Click median / p95 | Reverse median / p95 |
| --- | --- | ---: | ---: |
| Chromium 156 | Neura | 0.6 / 0.8 | 7.4 / 16.9 |
| Chromium 156 | Preact 10.27.2 | 0.0 / 0.1 | 4.2 / 5.2 |
| Firefox 153 ESR | Neura | 1 / 2 | 12 / 18 |
| Firefox 153 ESR | Preact 10.27.2 | 0 / 0 | 8 / 9 |

Zero times are below timer resolution. Separate oracle tests saw explicit
idle proofs over 30 ms. Reducing the work allowance to 32,768 rejected one
native hint. At 131,072 all hints lifted but the long proof remained. Both
changes were withdrawn. With resumable refined overflow analysis the
maximum measured idle attempts were 8.141 ms in Node, 11.600 ms in Chromium
and 6.000 ms in Firefox. All 39 attempted native hints lifted in each
runtime. Structural regeneration and some analysis still run without a
yield. The 5 ms goal and Preact comparison remain open.
The UI corpus also checks a replacement commit handler.

`scripts/check-web-size.py` measured 1,480,729 bytes for the Wasm module
(361,590 Brotli) and 44,179 for the adapter (10,542 Brotli). The adapter
figure excludes the separate UI wire module.

### Scheduler

Run `python3 tests/benchmarks/scheduler/measure.py --neura build-gc/neura --runs 5`
once per build. The harness pins one logical CPU per physical core, checks
output and logical steps, and replays the final recording of each setting.
These are medians of fresh CLI executions divided by 100,000 one-way
rendezvous transfers with explicit parallel scheduling. Auto placement
selected the reference scheduler on this workload.

| Workers | Baseline ns | Candidate ns |
| ---: | ---: | ---: |
| 1 | 230.01 | 232.28 |
| 2 | 690.84 | 275.62 |
| 4 | 682.57 | 268.15 |
| 8 | 682.39 | 288.49 |

Independent compute reached 103.3% eight-core efficiency relative to the
one-worker parallel run. Batching can reduce per-task overhead at higher
worker counts. The largest median recording throughput loss across the
four workloads at one and eight workers was 8.17% on one-worker round
trips. Recording serializes commits and changes scheduling, so some
recorded channel runs were faster than the corresponding live runs.

A second sweep with `--all-workers --runs 7` measured recording and
replayed the final trace at each pool size. One-way handoff medians for
one through eight workers were 232.7, 281.4, 269.4, 269.3, 272.2, 271.7,
270.2 and 283.2 ns. Eight-core compute efficiency was 100.5% and the
largest median recording loss was 8.67%.

A repeat on the corrected scheduler with the same seven-run protocol
measured 231.8, 275.0, 273.0, 275.2, 279.4, 274.9, 275.1 and 286.1 ns.
Compute efficiency was 98.9% at eight workers. The largest median
recording loss was 7.65% on the one-worker round trip. All outputs,
steps and last-trace replays matched. This run preceded the final
standalone hash and UTF-8 kernel changes.

Workers reuse guarded channel continuations, charge the continuation
and next block together after checking guards, and keep at most eight
unbuffered channel pins per worker. A failed reservation falls back to
single steps. Explicit free invalidates pins and collection drops them.
Waiters, select and cancellation still use the channel lock.

## Verification coverage

* The initial 54-test Release selection and the subsequent 208-test
  runtime, concurrency, kernel and server selection passed on repeat.
  The combined selection after the kernel work passed 238 of 239.
  The host governance check failed under load. After the executor
  joined, the process census still saw two tasks instead of one, with
  zero event descriptors as expected. The test now checks thread-local
  destruction, descriptor and resource repayment immediately and allows
  up to 50 ms for the Linux task directory to catch up. The governance
  check and four related tests then passed 24 consecutive runs each under
  contention. The final 47-test selection passed, covering the scoped
  lookup fixture, parallel scheduler, kernels, nine standard library
  consumers and their installation fixture.
* An earlier concurrent marking test missed a timing-dependent
  observation under load. It passed in isolation and on repeat.
* The tier-boundary check matched 136,816 cases. Quick program fuzzing
  covered three seeds, 28 modes and 3,061 runs with zero differences.
  Small binary trees, hash map, object churn, text split and sieve runs
  matched output, steps and peak heap under separate `NEURA_TIER3_VERIFY=1`,
  `NEURA_TIER_CHECK=2` and generational verification runs.
* UBSan found an unaligned reference to a packed epoll token. The lookup
  now takes an aligned copy. ASan with UBSan and TSan each passed 39 heap
  checks, ten selected CTest entries including waits, DNS, concurrent heap,
  JIT and scheduler, and the server resolver, deadline and isolation tests.
  Server tests used a Release compiler and sanitized hosts. All 11 kernel
  tests including the fuzz drivers passed separately in Release and both
  sanitizer builds. The kernel archive passed the symbol audit.
  Optional list-capacity annotations were disabled. A supplemental full
  Debug TSan heap suite was stopped after ten minutes. Full sanitizer
  coverage of the heap execution matrix remains open.
* Node, Chromium and Firefox each matched 50 native oracle cases, including
  a collection between saving a global and reading it and a string constant.
  The UI corpus also round-tripped 26 batches in each runtime.
  The complete repository test suite was not run.

## Remaining work

* Obtain hardware samples and repeat on isolated cores with controlled
  memory and an independently calibrated load generator. This machine
  denied perf sampling and lacked a delegated cgroup setup and a local
  PostgreSQL server for W2 and W7. The local probes establish neither
  sustainable W1–W10 capacity nor the aggregate comparison.
* Evaluate relocation-safe nursery allocation, exact cards for large
  sequences and interprocedural handle elimination. Keep pointer lifetime,
  logical heap accounting, traps and deoptimization in the comparison.
* Qualify VM reuse, initialized-state cloning, multiplexed workers,
  asynchronous database operations, DNS under sustained load and persistent
  service execution before changing isolation or provider defaults.
* Compiler escape analysis, a native register calling convention, broader
  inlining and loop specialization, proof caching and additional native
  targets remain open. Inlining in task images must preserve observable
  calls, stack limits and scheduling polls.
* Lock-free channel commits, per-worker allocation and collection, and
  asynchronous recording remain open.
* The browser still runs the interpreter. Direct Wasm generation, a
  shared command ring, bounded proofs and beating Preact remain open.
