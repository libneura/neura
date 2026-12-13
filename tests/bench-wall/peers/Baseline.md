# Fixed-work baseline · 2026-12-13

Neura did not reach parity with the fastest measured managed configuration on any of these eight workloads. The largest warmed gap was binary trees: 1,591 ms in Neura versus 81 ms in Java. For text splitting, the gap remained large after warmup: 124 ms versus 9 ms in Go. These are useful profiling targets, **not a headline NPI** or evidence of how a web service will perform.

All 296 independent processes completed. Output matched byte for byte across languages, tracks and repetitions; no case was excluded for failure or memory use. Rust covered five computation and text workloads by design. The [protocol](README.md) fixes the inputs, checks and timing boundaries.

Times are median **milliseconds**. The three ratios divide the reference time by Neura time, using unrounded measurements. Below 1 means Neura was slower. **Peer** uses the shortest median among the measured Go, C# and Java configurations, not the strongest possible implementation. Rust is separate.

## Cold process, five launches per entry

Each launch includes loading the prebuilt program, runtime initialization, any JIT work, execution, printing and exit. File-system caches were not cleared.

| Workload | Neura | Go | C# | Java | Rust | Peer ratio | Go ratio | Rust ratio |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| collatz | 80.908 | 19.122 | 50.063 | 100.271 | 11.920 | 0.2363 | 0.2363 | 0.1473 |
| mandelbrot | 164.390 | 1.617 | 28.507 | 73.575 | 1.307 | 0.0098 | 0.0098 | 0.0079 |
| string-building | 144.750 | 15.575 | 54.711 | 143.813 | 15.387 | 0.1076 | 0.1076 | 0.1063 |
| text-split | 281.730 | 12.634 | 52.325 | 231.198 | 7.206 | 0.0448 | 0.0448 | 0.0256 |
| parse-results | 207.403 | 8.219 | 88.530 | 268.606 | 4.578 | 0.0396 | 0.0396 | 0.0221 |
| hash-map | 226.004 | 21.882 | 80.952 | 230.494 | n/a | 0.0968 | 0.0968 | n/a |
| object-churn | 256.438 | 15.363 | 47.153 | 176.266 | n/a | 0.0599 | 0.0599 | n/a |
| binary-trees | 1806.004 | 408.549 | 297.937 | 169.664 | n/a | 0.0939 | 0.2262 | n/a |

## Warm execution, three fork medians of three samples each

Each process warmed up twice for Neura, Go and Rust or ten times for the JITs. This reduces startup effects but does not prove steady state. For example, the Neura Mandelbrot fixture took 164 ms cold but less than 1 ms warm. Subtracting those times would not isolate a particular startup cost.

| Workload | Neura | Go | C# | Java | Rust | Peer ratio | Go ratio | Rust ratio |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| collatz | 29.044 | 16.129 | 16.442 | 18.887 | 9.956 | 0.5553 | 0.5553 | 0.3428 |
| mandelbrot | 0.895 | 0.571 | 0.429 | 0.388 | 0.395 | 0.4327 | 0.6374 | 0.4406 |
| string-building | 104.483 | 10.745 | 15.173 | 13.156 | 14.734 | 0.1028 | 0.1028 | 0.1410 |
| text-split | 124.047 | 9.243 | 14.386 | 11.184 | 6.420 | 0.0745 | 0.0745 | 0.0518 |
| parse-results | 75.542 | 6.041 | 13.192 | 13.270 | 4.100 | 0.0800 | 0.0800 | 0.0543 |
| hash-map | 109.674 | 17.147 | 43.958 | 136.287 | n/a | 0.1563 | 0.1563 | n/a |
| object-churn | 105.913 | 13.284 | 16.821 | 18.107 | n/a | 0.1254 | 0.1254 | n/a |
| binary-trees | 1591.425 | 446.354 | 219.871 | 81.168 | n/a | 0.0510 | 0.2805 | n/a |

## Conditions and limits

- Debian 13, Linux 6.18.64 x86-64, AMD EPYC 9V74 cloud guest, 9.73 GiB RAM. All processes inherited the same logical CPU (7), one at a time. Hardware tenancy, CPU frequency and physical memory bandwidth were not controlled.
- Peak process RSS had a common **after-run** eligibility ceiling of 512 MiB, not an enforced memory partition. Observed maxima: Neura 71.5 MiB, Go 30.0, C# 111.1, Java 191.4, Rust 5.3 across its smaller subset. This is not a memory ranking. No external daemon was used. CPU and RSS cover whole processes, including warmups, not just timed iterations.
- Standalone Neura Release (GCC 14.2, -O3 -DNDEBUG), Go 1.27.5 (GOAMD64=v4), safe Rust 1.100.1 (opt-level 3, native CPU, fat LTO), .NET SDK 10.0.405 with CoreCLR 10.0.16 (Release, default cold tiering, non-tiered optimizing JIT warm), OpenJDK 21.0.13.1 (Serial GC, 384 MiB heap limit, -Xbatch warm). No offline PGO, alternate JIT tuning, C#/Java AOT, Node or Bun comparisons. The same semantics were checked on these inputs, not on arbitrary integer overflows or errors.
- With three warm forks, small differences are not reliable. Neura's warm hash-map fork medians spanned 97.3–132.2 ms and object churn 103.7–173.9 ms. No statistical significance or confidence bound is claimed. Binary trees ranged from 1,527 to 1,842 ms versus 77.6–105.4 ms in Java.

## Run identity

Runtime source: `3c11ef749ea5da05cdf9ea3725c22e705ea80571` (local equivalent `a39ba420152593217f96b3b131bb2b5493b41fee`). The Neura 0.3.1-dev compiler reported an unknown build commit; all eight rebuilt images matched the previously frozen inputs byte for byte. The runner and core hashes below identify the **measured** build, not a later candidate.

| Fixture | Image SHA-256 prefix | Exact stdout SHA-256 prefix |
| --- | --- | --- |
| collatz | dda06a29e94c35 | 81ad7e14004fe5 |
| mandelbrot | 722dd0a5e18ec3 | a96d5cdd5feb25 |
| string-building | 9ff74ff810f057 | c09f7bdc5fb899 |
| text-split | af0f5663d605d9 | ddd7887520ac11 |
| parse-results | ecd752ec8a0e20 | d6f4f367e79162 |
| hash-map | 765cfbbd71fa4f | 959ff947600ee3 |
| object-churn | 0e66f87f065fef | e277e151005f1d |
| binary-trees | 0834d2dd3da9d1 | 54f97110e4e3f1 |

```text
SHA-256
ab8155b48c282221febec884ea8d4b6b3cdce570bbe2e280d2d0de1bcda799fb  neura-run
e3f50b336f747660fe2f015c07ecf8dd444ba46ebfbe7311ccd2770efc28ed1a  libneura-core-0.3.1-dev.so
bffebff0aa5ccc71a99d9b9be76dc878e4111ae8ea945aa38e1739b0d7cef2d7  warm-neura
555037f8f1ff1c597c061d97e5c70a923ae0fc0fcf358ea99a79cff9e9090170  baseline.jsonl
```
