# Parallel scheduler measurements

These Linux checks exercise ordinary `scope` and `spawn`. They measure the scheduler targets in [section 14.10](../../../docs/design/NVMMulticoreScheduler.md#1410-performance-milestones) on a fixed set of compiled programs. They do not measure sustainable server throughput, Java competitiveness or long-running memory behavior.

## Reproduction

Use a Release build with the standard library available and a quiet machine. Provide the previous build's dispatcher and its matching tools and library to include the before column.

```sh
python3 tests/benchmarks/scheduler/measure.py --neura build/neura \
    --before /path/to/previous/build/neura --runs 11 --json /tmp/scheduler.json
```

Add `--all-workers` to measure live execution, recording and replay at every
worker count from one through eight, capped by the available physical cores.
Replay always uses one worker to check the recorded decisions independently
of the original pool size.

The harness uses one logical CPU per physical core and pins each child with `taskset`. It rotates the measurement order. Each fresh CLI execution includes loading, runtime compilation, execution, output, worker shutdown and, when requested, writing the trace. Compilation of the Neura source and the subsequent replay checks are outside the timed interval. Every configuration runs the same artifact. The harness checks output and logical steps on every run and replays the final recording for each setting on one worker. The parent needs Linux sysfs and `taskset`. On a VM with a four-CPU quota and five visible vCPUs, prefix the command with `taskset -c 0-3` to constrain the sweep to 1, 2 and 4 workers. Recording runs at one worker and the largest tested worker count. Efficiency is the one-worker parallel median divided by the product of the worker count and its parallel median. Only independent work measures scaling. Virtual CPU results do not establish physical-core scaling.

## Measurements with the default quantum

On 2026-12-14, Linux x86-64, Ryzen 7 9800X3D, eight physical cores, SMT disabled, GCC 14.2 Release, 1,024-block parallel quantum, 1,000,000,000-step ceiling. No separate CPU quota or memory cap was applied. Values are medians in milliseconds across 22 launches per configuration. The command above ran twice with the same binaries. The table pools the raw samples from both runs. Before uses the one-worker parallel scheduler at `13576774e`. Reference and parallel columns use the revised build. Auto had all eight cores available.

| Workload | Before | Reference | Parallel 1 | Parallel 2 | Parallel 4 | Parallel 8 | Auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 100,000 one-way rendezvous | 55.99 | 61.97 | 22.89 | 106.17 | 144.98 | 172.29 | 61.57 |
| 100,000 round trips | 93.30 | 111.55 | 39.37 | 188.33 | 262.94 | 301.97 | 112.45 |
| 200,000-message channel pipeline | 180.53 | 205.08 | 78.50 | 165.57 | 183.23 | 258.52 | 206.65 |
| 64 independent arithmetic chains | — | 2,894.79 | 586.94 | 269.65 | 136.82 | 76.65 | 75.93 |

- With one worker the parallel scheduler delivered 2.71×, 2.83×, 2.61×, 4.93× reference throughput respectively. The arithmetic comparison includes differences between execution tiers.
- Dividing the one-worker rendezvous times by 100,000 gives 229 ns per one-way handoff and 394 ns per complete round trip. The measurements include the sender and receiver loops, channel wrappers, scheduling and resumption. The one-way result was 2.45× faster than the previous build. The scheduler forwards values through transient frames between transfers and checks the observed branch choices before committing.
- Only the arithmetic chains have sufficient independent work to assess eight-core scaling. Each task runs two million iterations and sends one checksum. The final sum is 31,831,321. Speedups at two, four and eight workers were 2.18×, 4.29× and 7.66×. Eight-core efficiency was 95.7%. Workers spread siblings across stealable queues and batch consecutive pure turns. One worker rotates through ready peers at each quantum. Batching reduces dispatch costs, so speedup can exceed the core count.
- Auto selected parallel for arithmetic and reference for the channel programs. To use the fast uncontended path explicitly, pass `--scheduler=parallel --scheduler-workers 1`. Adding workers to the two-party exchanges or the pipeline increased synchronization costs.

## Recording

These times include Trace v5 encoding, integrity checksums and file writes. Throughput loss is `1 - ordinary elapsed / recorded elapsed`, with equal worker counts, affinity and limits in each pair.

| Workload | Recorded 1 (ms) | Loss 1 | Recorded 8 (ms) | Loss 8 |
| --- | ---: | ---: | ---: | ---: |
| One-way | 24.78 | 7.6% | 27.57 | -524.8% |
| Round-trip | 43.13 | 8.7% | 48.37 | -524.3% |
| Pipeline | 85.27 | 7.9% | 131.71 | -96.3% |
| Compute | 602.73 | 2.6% | 83.27 | 8.0% |

The largest median throughput loss was 8.71%, equivalent to a 9.54% elapsed-time increase. Recording serializes commits, so eight-worker channel runs can use direct peer wakes and the same guarded paths as a single worker. This explains the negative losses. They include the change in scheduling. The recorder compresses repeated event patterns and continues to charge every logical event against the byte limit.

These are workload and machine measurements. Scheduling noise, competing CPU load, the execution tier and different program shapes can change the results.

## Repeatability

| Series | One-way (ns) | Eight-core efficiency | Largest recording loss | Largest elapsed-time increase |
| --- | ---: | ---: | ---: | ---: |
| 1 | 232 | 94.8% | 9.63% | 10.66% |
| 2 | 228 | 102.1% | 8.65% | 9.47% |
