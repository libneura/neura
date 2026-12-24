# Concurrent GC / north star speed: status of 24 December 2026

## Start here

- **Newest state:** branch `local/next-gc`, commit `1053036e3`. It holds everything that is reviewed and merged so far. `experiment/concurrent-gc` (`18b4c737d`) is an ancestor, so it can be fast-forwarded. That has **not** been done.
- `main` (`68cbc6cc0`), tags and releases are untouched. All fixes go to `experiment/concurrent-gc` only.
- The notes, scripts and raw measurements are not in this public repository. They are in the private archive `neura-notes-20261224.tar.xz` that was handed over in the session. Unpack it into `/home/user/handoff/neura-handoff`.
- **Goal:** 1.50x Java on the weighted geometric mean of W1-W10 (`docs/design/NVMMulticoreScheduler.md`, section 14), and faster general programs (`tests/bench-wall`).

```bash
git fetch origin && git worktree add /home/user/handoff/wt/gcmerge -b local/next-gc origin/local/next-gc
```

## Never merge

- `local/pause-review-jit-planted-bugs` and `local/pause-review-jit2-planted-bugs`: they hold bugs planted on purpose, to test the tests.
- `local/pause-review-sql-withdrawn` (`84889fdf8`) and `a1a2fa73`: withdrawn.

## Where the speed stands

In-process mode with two event loops, against Java on the same machine (4 CPUs, 16 GB). Requests per second, Neura divided by Java. This is a survey, not a score.

| Workload | Weight | Before | Now (one round) |
|---|---|---|---|
| W1 | .15 | 1.42 | 1.70 |
| W2 | .18 | 0.52 | 0.83 |
| W3 | .15 | 0.74 against the faster Java variant | 1.19 against the other variant; about 0.78 against the faster one is an estimate |
| W4 | .10 | 0.68 | 0.90 |
| W7 | .12 | 0.65 | 0.71 |
| W8 | .12 | 0.65 | 0.64 |
| W9 | .04 | 0.97 | not repeated |
| W10 | .04 | 0.32 | not repeated |
| W5, W6 | .05 each | not measured | not measured |

Weighted over the eight measured workloads: about 0.72 before, **about 0.85 now** (W3 estimated, W9 and W10 old). The goal is 1.50.

The default mode, one forked worker process per request, reaches 0.02 to 0.20 of Java. The figures above are for the experimental in-process mode only.

General programs, measured before the last merge: 0.88x of Java over 17 programs (0.84x if Java takes its better collector for each). Weakest: binary-trees 0.28, text-split 0.38, string-building 0.44, object-churn 0.42 to 0.46.

Last merge (`local/next-gc` against `5d5604852`, 6 paired rounds, no wrong answers): W2 1.496x [1.428, 1.567] with 0.476x the CPU; W7 1.062x [1.048, 1.075] with 0.648x the CPU and p99 0.426x; W1 unchanged.

## What was checked on `local/next-gc`

At `1b75ca34c`:

- The whole test suite in 8 parts; every failure is listed below.
- SQL host tests with PostgreSQL 16.16 and 18.7: pass.
- `server-host` and `server-host-h2c` as an ordinary user: pass.
- Steps and peak heap cells of all 17 general programs: identical to the version before.

At `1053036e3` (a faster test-only checker and a documentation fix): 18 backend tests in strict mode and 13 tier tests pass. The whole suite was not repeated.

All three changes had a separate reviewer, and each verdict is "merge": reuse after regions, cheaper PostgreSQL traffic, waiting for PostgreSQL without a thread.

## Failing tests

| Test | Cause |
|---|---|
| `server-host`, `server-host-h2c` | fail as root only |
| `equality-swap-command` | fails as root only |
| `stdlib-net-socket-ebpf` | expects a refusal; probably root as well, not confirmed |
| `records-equivalence` | **open.** Passes without the limit but takes too long (timed out again at 900 s with the faster checker, beside other jobs). `main` took 505 s beside the same other jobs, this branch 1,174 s. The strict checker (`NEURA_TIER3_VERIFY=1`) costs about 1.5x of `main`, because more code is compiled per function entry. Do not raise the limit; make `src/nvm/tier3_verify.cpp` or the number of checks cheaper |
| `diagnostics-fix-scale` | **open.** Runs past its 900 s limit; it did so in earlier runs on this branch as well. Not compared with `main` yet |
| `backend-concurrent-gc` | a serial comparison run passed its 30 s limit while other jobs ran; alone the test passes 3 of 3 (27 s) |
| `server-dynamic-scoped-app` | failed once under load on a 2 s wait, then passed 40 of 40 |

## What is left

**Before the merged version can go to `experiment/concurrent-gc`**

1. Get `records-equivalence` under its 900 s limit, and find out why `diagnostics-fix-scale` exceeds its own.
2. Repeat `sieve`: it measured 0.915x in 4 pairs. If that is real, find the cause (`work/merge3/fu/sieve.sh`).
3. Sanitizer runs (address, undefined, thread) of the merged tree. The parts were checked one by one, the combination was not.
4. One more whole suite run on the final commit.
5. The owner's go-ahead for the push to `experiment/concurrent-gc`.

**To reach the goal**

1. Finish the Java comparison (`work/survey3/all.sh`): W3 against the faster Java variant, W5, W6, W9, W10, and all second rounds.
2. W8 (0.64) and W10 (0.32) gained nothing or are far behind: profile these first. Then W7 (0.71), W4 and W2.
3. General programs that make many objects or texts: cheaper allocation and collection, native text code.
4. Ideas not started: cheaper entry into tier 3 code, native resume after host requests, less time and memory in malloc's arenas (a waiting request costs 455 to 490 KiB against 280 to 307), fewer `epoll_ctl` calls in W7 (6.5 per request), native tasks under the default collector.
5. Merge the scoring harness (`swarm/harness`) and the load generator (`swarm/loadgen`). An official score needs a machine with dedicated CPUs and a frozen plan.

**Known limits, documented or accepted**

- Many requests with thousands of short SQL statements share the CPU of their event loop: 24 requests with 8,000 statements each took about 5 s on one loop, against 1.3 s before.
- Not checked: macOS, Windows, arm64, PostgreSQL 17.
- Decision for the owner: two more savings on W2 (prepared statements in place of `DISCARD ALL`; `COMMIT` and `DISCARD ALL` in one message) would weaken the isolation between requests. Advice: do not take them.

## Rules that stay in force

- One forked worker per request stays the default. In-process mode is experimental and opt-in, and is never described as equal to process isolation.
- Limits, confinement, secret filtering, deadlines and fresh state per request are not weakened. `auth.*`, `sessions.*`, `sql.*` and secret variables never reach a worker.
- Steps and peak heap cells must be identical for the same image. Traps, the order of effects and record/replay do not change.
- No test is skipped, disabled or loosened.
- Each lane has its own worktree and a separate reviewer who repeats the numbers. Then merge, test and measure the merged tree.
- Benchmarks run alone (`tools/quiet.sh`), builds and tests through `tools/shared.sh`. Numbers of different machines are not comparable: rerun Neura and Java first on a new one.

## Branches

| Branch | What it is |
|---|---|
| `local/next-gc` | newest merged version |
| `local/next-tasks`, `swarm/sqlwire`, `swarm/fibers` | the three parts of the last merge |
| `local/gc-a2`, `local/next-fixes`, `swarm/sql-next`, `swarm/fetch-direct` | earlier lanes, contained in `local/next-gc` |
| `swarm/harness`, `swarm/loadgen` | scoring harness and load generator, **not** merged yet |
| `swarm/jit-final`, `swarm/plan-ready`, `swarm/plan-next`, `swarm/sql-series`, `swarm/task-native`, `local/oneshot`, `local/plan-fixes`, `local/next`, `*-wip` | states on older bases, kept as history. Compare with `local/next-gc` before use |
