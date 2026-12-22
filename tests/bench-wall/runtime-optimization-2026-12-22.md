# Runtime measurements, 22 December 2026

The baseline is `9046835` on `experiment/concurrent-gc`. This log covers the trial-guard fix (`8ba422f1` to `c38c69b9`), the two in-process fixes (`7c2cd48a`, `dc313c8b`) and the in-process server's runner pool and event loops.

Numbers taken before 03:58 UTC come from a 4-CPU Xeon at 2.10 GHz, all later ones from a 4-CPU Xeon at 2.80 GHz. They are never compared with each other. Both are virtual machines. Services run on CPUs 0-1, the load generator on CPUs 2-3. From about 11:43 UTC `kernel.sched_autogroup_enabled` was 0; before that the generator's `nice -10` had no effect across sessions, so the latency percentiles of earlier runs are provisional. Unless a table says otherwise, a comparison has a second copy of the baseline as control.

## Correction to the cost of the trial-guard fix

The message of `8ba422f1` says that 16 of the 17 programs keep the same tier-3 IR. The dump behind that sentence prints IR only for generic programs; for OSR loops and entry variants it shows counters. In fact nbody keeps one more guard in an OSR loop, and sort keeps guards in front of its loops. User instructions by callgrind against the baseline: sort (250,000) +0.10%, nbody (250,000) -0.006%, object-churn (1,000) +0.05%, one run each. parse-results, sha256, fannkuch and mandelbrot were not counted.

## In-process mode with event loops

In-process mode is opt-in and experimental, and it is not equal to process isolation. One-shot workers stay the default. All rows are W1 with 64 connections and `--in-process-executors 2`; the median of the rounds.

| Workers | Rounds | Build | Requests/s | CPU per request (ms) | p99 (ms) |
|---:|---:|---|---:|---:|---:|
| 64 | 4 | baseline | 15,092 | 0.132 | 14.7 |
| 64 | 3 | baseline, second copy | 14,502 | 0.137 | 15.6 |
| 64 | 4 | merged, 2 loops | 35,362 | 0.056 | 4.3 |
| | 4 | Java (Tomcat 11, virtual threads) | 44,060 | 0.041 | 3.7 |
| 8 | 3 | baseline | 15,092 | 0.128 | 9.2 |
| 8 | 3 | baseline, second copy | 14,371 | 0.133 | 8.9 |
| 8 | 3 | merged, 2 loops | 26,494 | 0.072 | 4.2 |

With 64 workers that is 2.34 and 2.44 times the two baseline copies, and 0.80 times Java, where the baseline is at 0.34. With 8 workers it is 1.76 and 1.84 times. The order alternated from round to round. An independent repeat of the same comparison (6 rounds, all builds alternating, median of the rounds' ratios and their range) gives a smaller and less certain gain:

| Workers | 2 loops / baseline | A thread per connection / baseline | Baseline / baseline |
|---:|---:|---:|---:|
| 64 | 2.02 (1.46-3.56) | 1.32 (0.84-1.99) | 0.94 (0.65-1.40) |
| 8 | 1.63 (1.44-2.37) | 1.18 (0.90-1.38) | 0.94 (0.73-1.33) |

Two loops won all 12 rounds. Without the option the difference is within the noise.

In the first table's runs the merged build had no failed request; the baseline had 1 to 393 per valid run with 64 workers, and one run of its second copy had 2.2% and does not count.

10,000 idle connections, one run each, the merged build against the baseline. No connection failed in any run.

| Build | Memory (PSS, MiB) | Time to open (s) |
|---|---:|---:|
| baseline | 2,971 | 6.0 |
| merged, a thread per connection | 530 | 2.8 |
| merged, 1 loop | 102 | 2.6 |
| merged, 2 loops | 103 | 2.6 |

What did not improve:

- With 8 workers and 64 connections the final version serves 0.79 times (0.65-0.93, 8 rounds) the rate of an earlier version of the same work (`46c2206`, measured with another version of the runtime library). It makes more `epoll_wait`, `eventfd` and `futex` calls per response. The cause of the rest is open.
- With every connection busy with heavy requests, two loops are neutral (rate 0.975, 95% interval 0.83-1.14) and one loop is slower (0.544, 0.48-0.62), since it uses one CPU.
- The baseline sometimes fails 1% or more of the requests in a run. The cause is unknown.
- Java still uses less CPU per request (0.041 ms against 0.056 ms here).

The runs above used the event loops on `c38c69b9`, before the two in-process fixes were below them. The final tree, with the fixes, was measured against Java once more: W1, 64 workers, 64 connections, 2 loops, 3 alternating rounds of 4 to 5 s, no failed request on either side.

| Round | Requests/s | Java | Ratio | User CPU per request (us) | Java | System CPU per request (us) | Java |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 36,025 | 45,177 | 0.80 | 37.2 | 17.1 | 17.2 | 21.0 |
| 2 | 28,325 | 42,369 | 0.67 | 48.9 | 18.1 | 20.7 | 24.3 |
| 3 | 35,710 | 50,758 | 0.70 | 37.9 | 15.7 | 18.0 | 19.6 |

So Java is still ahead by 1.25 to 1.5 times. The system calls cost no more than Java's; the difference is user time, more than twice Java's.

## Two faults of in-process mode, fixed

Both are older than the event loops and affect only `--isolation=in-process`.

- A request could meet a static array of an earlier request on its connection. On the unfixed host 47 of 96 requests for two static arrays in turn failed; with `7c2cd48a` none did.
- The host could end when a client closed its connection. Each case was started 3 times; the connection sent the request named, then one more, and closed.

| First request | Unfixed host ended | With `dc313c8b` |
|---|---:|---:|
| plain | 0 of 3 | 0 of 3 |
| cut off at its deadline | 3 of 3 | 0 of 3 |
| runs a collection | 3 of 3 | 0 of 3 |
| enters a region | 3 of 3 | 0 of 3 |
| uses `destroy` | 3 of 3 | 0 of 3 |

So answered, valid requests were enough. In-process runs of the unfixed host whose connections close may have been cut short by this, the W2 and W7 survey below among them; it was not repeated. The added check costs about 60 instructions per heap, 0.09% for heaps of 600 objects (callgrind); its time was not measured.

## W1's latency limit cannot be judged on this machine

A C server that does almost nothing has a p99 of 1.6, 0.75, 2.1 and 5.2 ms at 5,000, 20,000, 40,000 and 60,000 requests/s (median of nine 2 s windows each). It rises and falls with the hypervisor's steal time (rank correlation 0.86, 0.84, 0.48, 0.64). W1 allows 2 ms, so none of the p99 values above says whether the service meets it. That needs dedicated CPUs. The limit stays as it is.

## Against Java

Survey of the baseline in in-process mode with 64 workers, one hold each, peak throughput:

| Workload | Neura | Java | Neura / Java |
|---|---:|---:|---:|
| W2 | 3,131 | 9,971 | 0.31 |
| W7 | 1,700 | 2,094 | 0.81 |

Java answered 21% of W7's requests badly at its peak, Neura 2%.
