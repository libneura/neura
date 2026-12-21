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

## Known failures not caused by these commits

- `backend-concurrent-object-mark` fails with `after_cut=0`, identically with the baseline library.
- `server-host` fails its confinement checks ("the host's environment is readable", "dumpable True with sql"), identically with the baseline host binary. This container runs as root, and root can read every process's `/proc/<pid>/environ`.

Not run: a sanitizer build of `0ed9f39`. That commit moves unpooled blocks from operator new to malloc in that configuration too.
