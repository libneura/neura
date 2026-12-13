# Paired same-image runtime sprint · 2026-12-13

Measured baseline `3c11ef749ea5da05cdf9ea3725c22e705ea80571` and candidate
`a958f6d0b979970d8fc967c56eeca0a65a8eb46c` in the same session. Both Neura
runtimes processed the **same compiled images** from the
[baseline run](Baseline.md). This isolates the runtime change on those images;
it does not measure the updated compiler or standard library.

The run recorded 360 processes and 16/16 eligible workload/track rows.
For each workload, all processes produced byte-identical stdout across runtimes,
forks and timing tracks.
Five cases also include safe Rust.
The fastest measured Go, C# or Java configuration still led every case;
warmed candidate ratios ranged from 0.053 (binary trees) to 0.538 (Collatz).
**These are per-workload diagnostics, not NPI**, and no aggregate was computed.

The clearest cold gains were Collatz (1.576× paired, 1.146–1.921) and
Mandelbrot (1.515×, 1.347–1.648). Help was not uniform after warmup:
object churn was 1.258× (1.087–1.536), binary trees 1.093× (1.081–1.209),
but Collatz was effectively unchanged and the text-split median went from
123.347 to 123.939 ms. Its paired range of 0.966–1.060 crosses parity,
so this does not establish a regression or a gain.

Each Neura wall-time column is the median of fork medians. The paired speedup
column is the median of old/new ratios across adjacent process pairs; range is
the minimum to maximum observed pair, not a confidence interval.
Peer and Go ratios divide that reference median by the candidate Neura median.
For any ratio, above 1 favors the candidate. The measured peer ratio picks the
shortest of Go, C# and Java; that is not a claim about their fastest possible
configurations.

## Cold process

| Workload | Baseline ms | Candidate ms | Paired speedup (range) | Fastest measured peer ms | Peer ratio | Go ratio | Rust ratio |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| collatz | 85.978 | 57.790 | 1.576× (1.146–1.921) | 18.738 go | 0.3243 | 0.3243 | 0.2053 |
| mandelbrot | 169.165 | 117.384 | 1.515× (1.347–1.648) | 1.650 go | 0.0141 | 0.0141 | 0.0109 |
| string-building | 145.239 | 132.250 | 1.078× (0.893–1.108) | 15.464 go | 0.1169 | 0.1169 | 0.1218 |
| text-split | 278.520 | 260.853 | 1.077× (0.928–1.088) | 12.383 go | 0.0475 | 0.0475 | 0.0291 |
| parse-results | 189.491 | 168.321 | 1.109× (1.071–1.508) | 8.217 go | 0.0488 | 0.0488 | 0.0269 |
| hash-map | 232.950 | 208.807 | 1.043× (0.817–1.256) | 22.684 go | 0.1086 | 0.1086 | n/a |
| object-churn | 254.114 | 226.038 | 1.097× (1.028–1.234) | 13.878 go | 0.0614 | 0.0614 | n/a |
| binary-trees | 1633.089 | 1507.137 | 1.083× (1.017–1.178) | 164.171 java | 0.1089 | 0.2567 | n/a |

## Warmed

| Workload | Baseline ms | Candidate ms | Paired speedup (range) | Fastest measured peer ms | Peer ratio | Go ratio | Rust ratio |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| collatz | 29.897 | 29.899 | 1.000× (0.970–1.058) | 16.087 go | 0.5380 | 0.5380 | 0.3464 |
| mandelbrot | 0.893 | 0.863 | 1.048× (0.921–1.088) | 0.407 java | 0.4722 | 0.5630 | 0.4523 |
| string-building | 101.107 | 100.477 | 1.006× (1.004–1.118) | 10.694 go | 0.1064 | 0.1064 | 0.1407 |
| text-split | 123.347 | 123.939 | 1.007× (0.966–1.060) | 8.845 go | 0.0714 | 0.0714 | 0.0529 |
| parse-results | 75.609 | 74.277 | 1.018× (0.921–1.057) | 6.540 go | 0.0880 | 0.0880 | 0.0534 |
| hash-map | 100.709 | 96.970 | 1.039× (1.033–1.122) | 16.533 go | 0.1705 | 0.1705 | n/a |
| object-churn | 122.753 | 97.610 | 1.258× (1.087–1.536) | 13.228 go | 0.1355 | 0.1355 | n/a |
| binary-trees | 1526.964 | 1382.070 | 1.093× (1.081–1.209) | 73.665 java | 0.0533 | 0.2961 | n/a |

## Limits

- Same host, Linux kernel, core 7, fixture hashes, peer binaries, step and cell
  limits, and sampling rules as the baseline. CPU affinity is enforced;
  512 MiB peak RSS is an observed eligibility gate, not a hard cap.
  Shared-host frequency and resource contention were not controlled.
- Five cold launches per implementation; three warm forks, three samples
  each. Warmup policy and optimization flags are in [the protocol](README.md).
  Cold means a fresh process, not a cleared filesystem cache. No daemon,
  SDK driver, trace mode or alternate GC mode was measured.
- Small changes, especially where individual pairs straddle 1, are inconclusive
  without additional measurements. Even consistent directional results
  only describe these fixtures and this build. No conclusion about Bun,
  full-stack throughput, steady-state GC, or production latency follows.

- Peak observed RSS for previous: 71.5 MiB.
- Peak observed RSS for neura: 71.6 MiB.
- Peak observed RSS for go: 27.2 MiB.
- Peak observed RSS for rust: 5.3 MiB.
- Peak observed RSS for csharp: 111.2 MiB.
- Peak observed RSS for java: 191.4 MiB.

## Identity

Baseline timings in this report are from the interleaved rerun, not reused
from the earlier baseline-only session. The neura-run executable itself had
the same SHA-256 in both snapshots; the loaded shared runtime core differed.
The two warm adapters were compiled against their respective source headers.

- Candidate local commit: `6ea5282a4fa2dcff9fb386e0b760447700ccec31`.
- Candidate tree: `b3d906a315b241b148e32841a1350bb567f5d708`.
- Candidate runner SHA-256: `ab8155b48c282221febec884ea8d4b6b3cdce570bbe2e280d2d0de1bcda799fb`.
- Candidate runtime core SHA-256: `78a912bb8ec2e3fe8ef3c54594b392252df4cc5f72ec16d967338b044bba064c`.
- Candidate warm adapter SHA-256: `6b69a93fe88c918f225fad3bf720b6f554fc0010fce34869e42761115a72b063`.
- Raw paired JSONL SHA-256: `cffb759a008265eeac25fdd3e9f6359c0632478d1f60e50a6d560e77d43a1f0a` (per-fork wall samples, process CPU,
  peak RSS, output and artifact hashes).

## Independent warmed check

A second single-core run compared only the two Neura runtimes, with the
same images, builds and warm adapters. There were two warmups and three
samples per fresh process, with balanced randomized order within pairs.
All 64 processes matched the original expected output and stayed within
the same observed RSS ceiling. The table reports the median of paired
speed ratios and a 95% bootstrap interval (5,000 paired resamples).

| Workload | Pairs | Baseline median ms | Candidate median ms | Paired speedup (95% interval) |
| --- | ---: | ---: | ---: | ---: |
| object-churn | 12 | 105.124 | 101.020 | 1.045× (1.004–1.095) |
| parse-results | 12 | 76.755 | 76.618 | 0.999× (0.965–1.031) |
| binary-trees | 8 | 1576.594 | 1449.546 | 1.085× (1.026–1.286) |

The larger object-churn gain in the peer pilot did not reproduce at that
magnitude. This check supports a smaller churn gain and a tree gain, with
no measurable warmed parser change. It does not remeasure peer ratios,
and the small samples and shared-host limits still apply.

Raw warmed repeat JSONL SHA-256: `3c8c7f08677cd833d6dfb344b8575a56d6b5ec6e281efaefbf95ba32cffe532c`.
