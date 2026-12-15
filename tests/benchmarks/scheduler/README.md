# Parallel scheduler measurements

These Linux checks exercise ordinary `scope` and `spawn`. They measure the scheduler targets in [section 14.10](../../../docs/design/NVMMulticoreScheduler.md#1410-performance-milestones) on a fixed set of compiled programs. They do not measure sustainable server throughput, Java competitiveness or long-running memory behavior.

## Reproduction

Use a Release build with the standard library available and a quiet machine. Provide the previous build's dispatcher and its matching tools and library to include the before column.

```sh
python3 tests/benchmarks/scheduler/measure.py --neura build/neura \
    --before /path/to/previous/build/neura --runs 7 --json /tmp/scheduler.json
```

The harness uses one logical CPU per physical core and pins each child with `taskset`. It rotates the measurement order. Each fresh CLI execution includes loading, runtime compilation, execution, output, worker shutdown and, when requested, writing the trace. Compilation of the Neura source and the subsequent replay checks are outside the timed interval. Every configuration runs the same artifact. The harness checks output and logical steps on every run and replays the final recording for each setting on one worker. The parent needs Linux sysfs and `taskset`.

## Measurements with the default quantum

On 2026-12-14, Linux x86-64, Ryzen 7 9800X3D, eight physical cores, SMT disabled, GCC 14.2 Release, 1,024-block parallel quantum, 1,000,000,000-step ceiling. No separate CPU quota or memory cap was applied. Values are medians in milliseconds across seven launches. The before column uses the one-worker parallel scheduler at `091c98668`. Reference and parallel columns use the revised build. Auto had all eight cores available.

| Workload | Before | Reference | Parallel 1 | Parallel 2 | Parallel 4 | Parallel 8 | Auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100,000 one-way rendezvous | 116.58 | 62.47 | 55.80 | 104.20 | 145.47 | 172.31 | 61.99 |
| 100,000 round trips | 206.22 | 115.12 | 93.62 | 185.72 | 259.96 | 303.90 | 114.80 |
| 200,000-message channel pipeline | 471.51 | 202.42 | 180.52 | 167.14 | 185.63 | 260.17 | 204.52 |
| 64 independent arithmetic chains | — | 2,878.17 | 584.83 | 297.72 | 151.24 | 85.20 | 84.54 |

- One worker delivered 112%, 123%, 112% and 492% of reference throughput respectively. The arithmetic comparison includes the difference between the two engines' execution tiers. It does not isolate scheduling cost.
- The rendezvous timings include the sender and receiver loops, channel wrappers, scheduling and resumption. Elapsed time divided by 100,000 gives 558 ns per one-way handoff and 936 ns per complete round trip on one worker, improvements of 2.09× and 2.20× against the same workload on the previous build. The historical 3.3 µs pipeline estimate measures a different operation. The 300 ns one-way objective remains open.
- Only the arithmetic chains have sufficient independent work to assess eight-core scaling. Each task runs two million iterations, then sends one checksum. The final sum is 31,831,321. Speedups at two, four and eight workers were 1.96×, 3.87× and 6.86×. Eight-core efficiency was 85.8%, above the initial 80% target and below the 90% objective.
- Auto selected parallel for arithmetic and reference for the channel programs. The pipeline has one producer, four handlers and a single collector. Eight workers increased synchronization costs. The two-party rendezvous also slowed down with extra workers. Auto is conservative and can miss improvements such as the two-worker pipeline result.

## Recording

These times include Trace v5 encoding, integrity checksums and file writes. Throughput loss is `1 - ordinary elapsed / recorded elapsed`, with equal worker counts, affinity and limits in each pair.

| Workload | Recorded 1 (ms) | Loss 1 | Recorded 8 (ms) | Loss 8 |
| --- | ---: | ---: | ---: | ---: |
| One-way | 67.79 | 17.7% | 71.23 | −141.9% |
| Round trip | 111.66 | 16.2% | 118.43 | −156.6% |
| Pipeline | 207.68 | 13.1% | 262.24 | 0.8% |
| Compute | 609.25 | 4.0% | 91.56 | 6.9% |

The negative losses on eight-worker rendezvous runs reflect a change in scheduling. Recording orders commits, so the current worker can resume a waiting channel peer directly, avoiding repeated cross-core transfers. These results do not measure the encoder in isolation. The initial 20% loss budget held for the measured pairs. The 10% objective did not hold across all pairs.
