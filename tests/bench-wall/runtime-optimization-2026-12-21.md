# Runtime measurements, 21 December 2026

The baseline is `7a8d9eb` on `experiment/concurrent-gc`. The candidate is `a32be04`. Source programs, sizes and the warm harness's timing are unchanged. One harness change: `warm-neura.cpp` now builds its tier cache with `record_statistics = false`, as the server host does (`05118e8`). It never read those statistics.

All runs are on one 4-CPU Xeon at 2.30 GHz, pinned to CPU 3. The warm harness does 2 full warm-up invocations and takes the median of 3 samples. Every comparison checked that output, steps and peak heap cells were identical.

## Long warmed track against Java

The Java medians are the stored OpenJDK run of 21 December 02:32 UTC on this host. Only Neura was rerun, so the two columns were not measured side by side. A ratio is Java time divided by Neura time; above one means Neura is faster.

| Workload | Size | Neura before (s) | Neura after (s) | Java (s) | java/neura before | after |
|---|---:|---:|---:|---:|---:|---:|
| binary-trees | 19 | 5.5804 | 3.8394 | 0.9162 | 0.164 | 0.239 |
| closures | 200,000 | 2.4922 | 2.3980 | 2.0106 | 0.807 | 0.838 |
| collatz | 8,000,000 | 0.1483 | 0.1491 | 3.5778 | 24.120 | 23.995 |
| dispatch | 150,000 | 1.0767 | 1.0683 | 2.4290 | 2.256 | 2.274 |
| fannkuch | 11 | 3.3832 | 3.3359 | 2.4423 | 0.722 | 0.732 |
| hash-map | 2,400,000 | 1.2836 | 0.9518 | 0.8328 | 0.649 | 0.875 |
| mandelbrot | 6,000 | 2.9753 | 3.0020 | 2.2327 | 0.750 | 0.744 |
| matrix-multiply | 1,100 | 2.7127 | 2.8600 | 2.2266 | 0.821 | 0.779 |
| nbody | 35,000,000 | 3.3496 | 3.1041 | 2.0502 | 0.612 | 0.660 |
| object-churn | 100,000 | 4.4062 | 4.1200 | 1.8721 | 0.425 | 0.454 |
| parse-results | 70,000 | 4.0800 | 3.2346 | 1.4206 | 0.348 | 0.439 |
| sha256 | 300,000,000 | 3.5868 | 2.6309 | 1.6121 | 0.449 | 0.613 |
| sieve | 140,000,000 | 2.3183 | 1.7812 | 2.2439 | 0.968 | 1.260 |
| sort | 15,000,000 | 2.6798 | 2.6710 | 2.0563 | 0.767 | 0.770 |
| spectral-norm | 4,500 | 2.3739 | 2.4013 | 2.8361 | 1.195 | 1.181 |
| string-building | 25,000,000 | 3.3799 | 2.8359 | 1.1122 | 0.329 | 0.392 |
| text-split | 2,000,000 | 4.5749 | 3.7131 | 1.4908 | 0.326 | 0.401 |
| **Geomean** | | | | | **0.753** | **0.847** |

This is the single-core program proxy, not the service target in `docs/design/NVMMulticoreScheduler.md` §14.10–14.12. Neither reaches 1.50. Nine workloads are still below 0.8 against Java. The largest gaps are binary-trees, text-split, string-building, parse-results and object-churn: allocation, collection and text.

## Paired A/B per commit

Each row compares a commit with its parent: 3 alternating pairs, median of medians, previous commit's time divided by the commit's time.

| Commit | Change | Results |
|---|---|---|
| `bd4a6d6` | Swept free lists kept in address order, prefetch ahead of allocation | binary-trees 1.137, hash-map 1.046, string-building 1.027 |
| `5485643` | Inline text slices in Tier 3 | parse-results 1.173, text-split 1.067, string-building 1.034 |
| `355ba94` | Module constants folded; range-proven masks and conversions dropped | sha256 1.164; others neutral |
| `05118e8` | Statistics-only native counters only when statistics are recorded | closures 1.054, binary-trees 1.046, string-building 1.044, hash-map 1.039 (5 pairs), text-split 1.020 |
| `56382e8` | Huge pages past the first 2 MiB of the flat handle table | binary-trees 1.077 (minor faults 949K to 152K), parse-results 1.033, object-churn 1.020 |
| `0ed9f39` | Large list buffers grown with realloc (mremap), not copied | string-building 1.144, parse-results 1.036 |
| `343e424` | First list capacity: 64 bytes for byte lists, 8 elements for W8 lists | text-split 1.113, hash-map 1.045, closures 1.028 |
| `a32be04` | Inline empty-list allocation; small allowance fixed for one cell | text-split 1.032 |

Differences of 2% or less on a single workload are within this host's run-to-run spread. hash-map moved between 0.947 and 1.039 across repeats of the same pair.

## Rejected trials

- Keeping up to twice the swept handle pages in the page cache (`max_free_pages`): reusing them last-in first-out made binary-trees 0.967×, and first-in first-out was neutral (1.005×). Not kept.
- Building the worker's Host and Bindings once in the zygote for one-shot workers: CPU per request fell about 3%, but closed-loop requests per second fell about 10%. Copy-on-write faults moved into the request: 89 against 54 faults, 472 against 339 µs in the run phase. Not kept.

- Prefetching 4,096 bytes ahead of native allocation instead of 1,024: binary-trees 1.061, hash-map 0.927, text-split 0.972 (6 pairs). 2,048 was within noise. Not kept.
- `GLIBC_TUNABLES=glibc.malloc.hugetlb=1` for the server host and zygote: B-S2 2,146 and 2,465 req/s against 2,122 and 2,385, inside this host's spread of 2,040–2,340 req/s for one configuration. Not pursued.

## Service profile (B-S2, one-shot workers)

A whole-system cpu-clock profile during B-S2 (16 connections, 4 workers) splits the CPU as follows: worker kernel time 27% (page faults 15%, exit 10%), zygote clone 6%, host socket syscalls 9%, the handler's native code 9%, the load generator 9%. About 45% of the worker's fault samples are in malloc: arena pages copied from the zygote or zero-filled. The runtime commits above leave B-S2 unchanged: paired runs gave 2,121, 2,234 and 2,441 req/s against 2,102, 2,381 and 2,359.

## Service path (W1)

W1 is `GET /info` on `tests/server/fixtures/test-server.nra`, measured with `w1ab.sh`: alternating base and candidate runs, closed loop, 64 connections, 5 s each after a 3 s warmup, service on CPUs 0-2, generator on CPU 3. Ratios are base over candidate for CPU and candidate over base for requests per second.

| Change | Engine and flags | Pairs | req/s (base → cand) | CPU ms/request (base → cand) |
|---|---|---|---|---|
| Per-request mallocs removed on the in-process path: Tier 3 deoptimization chain on the stack, no per-block deoptimization map when the cache records no statistics, host requests served without a copy, argument vector reserved, background work found once at `bind()` (81 → 47 malloc calls per request) | `neura-inproc`, `--isolation=in-process`, `WORKERS=64` | 24 (three runs of 8) | 87,809 → 92,888 (1.058×) | 0.033 → 0.031 (1.065×) |
| Cheaper native entry checks: the dispatcher entry to a function program checks only the slots narrower than 64 lanes (`Region::narrow_slots`, made once at `form_program`) instead of every frame slot, and entry 0's "no local initialized" check reads the flags eight at a time | `neura-inproc`, `--isolation=in-process`, `WORKERS=64` | 56 (8, 8, 16, 24) | 82,871 → 83,059 (1.002×) over all 56; 86,646 → 88,544 (1.022×) in the last 24 | 0.0335 → 0.0325 (1.031×) in the last 24 |
| Keep-alive read waits (poll) before its recv after a complete response, instead of a recv that finds EAGAIN; sockets from `ListenerSet` skip the four `fcntl` calls that set flags `accept4` already set | `neura-inproc`, `--isolation=in-process`, `WORKERS=64` | 8, then 8 | 77,139 → 76,825 (0.996×); 89,128 → 88,178 (0.989×) | 0.0375 → 0.0375 (1.000×); 0.03237 → 0.03249 (0.996×) |
| Same change | `neura-oneshot`, default `WORKERS=3`, and `WORKERS=8` | 4 + 8 + 8, and 4 + 4 + 6 | 2,187 → 2,136 (0.976×), 1,831 → 1,793 (0.979×), 1,885 → 1,889 (1.002×); `WORKERS=8`: 2,361 → 2,259 (0.957×), 2,440 → 2,296 (0.941×), 2,137 → 2,145 (1.004×) | 1.112 → 1.138 (0.978×), 1.337 → 1.363 (0.981×), 1.300 → 1.296 (1.003×); `WORKERS=8`: 1.124 → 1.187 (0.947×), 1.084 → 1.155 (0.938×), 1.239 → 1.229 (1.008×) |
| Cheaper Tier 3 frame recovery: each final frame state lists the slots whose word or flag it writes (`FrameState::writes`, made by `list_state_writes` when `place_canons` finishes the IR), and materialization and write-back visit only those. The 8 deoptimizations of a W1 request (6 host requests, the outlined AppendRun arm of an inlined `Strings.append_bytes`, the return of `main`) walked 650 slots to write 85 | `neura-inproc`, `--isolation=in-process`, `WORKERS=64` | 8, then 8 | 94,897 → 97,860 (1.031×); 95,372 → 98,394 (1.032×) | 0.0305 → 0.0290 (1.052×); 0.0300 → 0.0290 (1.034×) |

The candidate was faster in 20 of the 24 pairs; the geometric mean of the per-pair ratios is 1.052× in requests per second and 1.057× in CPU per request (`w1.sh` reports CPU to 0.001 ms). The drift on this host is larger than the effect: the medians of each run of 8 pairs gave 0.991×, 1.069× and 1.085× in requests per second (1.000×, 1.065× and 1.079× in CPU per request), two earlier runs of 4 pairs gave 1.015× and 1.016× (1.017× and 1.033×), and two earlier runs of 8 gave 1.130× and 1.082× against a slower baseline. Baseline medians ranged from 80k to 96k req/s across these sessions, so read the gain as a few percent of CPU per request, not the larger ratios. The firm result is the malloc count, from a uprobe on glibc `malloc` over 4 s at 8 connections. The warm-runner check on sha256, text-split, hash-map, object-churn, dispatch and closures (3 pairs, then 5 pairs for the three lowest) stayed within ±3%, with identical output, steps and peak heap cells.

For the entry checks, the end-to-end W1 effect is within this host's noise: the four runs gave medians of 0.958×, 0.968×, 1.028× and 1.022× in requests per second (0.946×, 0.971×, 1.029× and 1.031× in CPU per request), and the geometric mean of all 56 per-pair ratios is 1.013× (standard error 0.010), with the candidate faster in 31 pairs. The firm result is the profile: in two paired cpu-clock profiles at 64 connections, `run_native_program` fell from 9.67% and 9.70% of the service CPUs' samples to 6.94% and 7.28%, about 0.7 µs of 35 µs per request, with every other symbol within ±0.3 points. The warm-runner check (dispatch, closures, sha256, object-churn, hash-map, text-split, 3 pairs; closures and object-churn again with 5 and 5) had identical output, steps and peak heap cells; closures went from 0.848× to 1.068× between runs, and object-churn read 0.97× to 0.98× in three runs, although `run_native_program` is 0.07% of its profile and a profiled run of each library had the candidate faster, so that reading is layout, not the entry check.

For the keep-alive wait, the firm result is the syscall count: tracepoint counts (`perf stat -a -C 0-2`, 2 s at 64 connections, in-process) went from 1.97 `recvfrom` (0.97 of them EAGAIN), 0.97 `poll` and 1.00 `sendto` per request to 1.00, 1.00 and 1.00, with no EAGAIN; that is 3.94 → 3.00 host socket syscalls per request. A new connection served through `ListenerSet` makes no `fcntl` calls instead of four. W1 keeps its connections open, so that part does not show in W1. End to end the change is within noise. In-process at three service CPUs, the medians were 0.996× and 0.989× in requests per second (1.000× and 0.996× in CPU per request). On the 2+2 layout (`SERVICE_CPUS=0-1 GEN_CPU=2-3`), 8 closed-loop pairs gave 0.940× (0.934×), with single runs spread from 36 to 50 µs per request. An open loop at 25,000 req/s gave 1.005× in CPU per request. For one-shot, the binary run from the build tree read 0.94× to 0.98× in four sets. The identical binary, copied beside the baseline with its library, read 1.002× and 1.004× in the next two sets, and an open loop at 1,500 req/s with `WORKERS=8` read 0.989× in CPU per request. One fewer syscall is under 0.1% of a one-shot request's 1.1 to 1.4 ms, so the spread between those sets is this host's drift, not the change.

For frame recovery, the candidate was faster in 7 and 6 of the 8 pairs. In paired cpu-clock profiles at 64 connections, `tier3_materialize` fell from 5.21% to 2.35% of the service CPUs' samples, about 0.9 µs of 30 µs per request; idle (`pv_native_safe_halt`) rose from 1.29% to 2.54%, and every other user-space symbol among the top 60 moved less than 0.2 points. The six host-request deoptimizations and the return of `main` must leave native code. The AppendRun arm could avoid it only with a redesign of how inlined code runs helpers. The warm-runner check (sha256, text-split, hash-map, object-churn, dispatch, closures, 3 pairs) had identical output, steps and peak heap cells, with ratios from 0.988× to 1.045×.

## Known failures not caused by these commits

- `backend-concurrent-object-mark` fails with `after_cut=0`, identically with the baseline library.
- `server-host` fails its confinement checks ("the host's environment is readable", "dumpable True with sql"), identically with the baseline host binary. This container runs as root, and root can read every process's `/proc/<pid>/environ`.

Not run: a sanitizer build of `0ed9f39`. That commit moves unpooled blocks from operator new to malloc in that configuration too.
