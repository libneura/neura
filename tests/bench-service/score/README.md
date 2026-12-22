# Neura against Java over W1-W10

`plan.json` fixes the weights, latency targets, run parameters and sizing
sweeps. It was committed before any comparison was measured; editing it
voids the results collected under it (each result records its hash).

- `loadgen/`: the Go load generator. One process per window, closed or open
  loop, latency from the scheduled arrival, every response checked against
  its own oracle. `-mode control` calibrates it, `-mode origins` serves the
  W3 downstreams, `-mode idle` is the W5 epoch.
  See "The generator" below.
- `score.py`: `prepare`, `run`, `report`.

```sh
python3 score.py prepare --out OUT --neura build/neura --jars DIR_WITH_TOMCAT_JARS
python3 score.py run --out OUT --neura build/neura --host build/neura-server-host \
    --pg-host path/to/postgres-enabled/neura-server-host --lock 'quiet.sh'
python3 score.py report --out OUT
```

`--host` selects the server host under test. `run --survey` takes one
repetition with short candidate sizing, to show which workloads run and
where the gap is largest; its report is labelled "survey, 1 repetition,
not a score" and no result of it is the score. Use a separate `--out`
for a survey and for each tree measured.

`run` holds the lock for one sizing candidate at a time, and for the runs
of all engines of one repetition together, so that every ratio comes from
one hold of one machine (a few minutes each; a scheduler may stop a hold
at 10). Run the same command again to resume: recorded sizing is kept, a
repetition is skipped only if one hold has all its engines, and a ratio is
never taken across holds or CPUs.

Every result records hashes of the host binaries, images, Java classes and
jars, the JDK version, the generator, the runner, the plan and the CPU
model. `run` and `report` refuse a set that mixes them. Java's sizing does
not depend on the Neura part, so it can be done before a merge
(`run --sizing-only --engines java`).

A workload counts only if neither side failed a gate in any repetition
(commit audit, recovery, wrong answers, a crash, no passing rate). The
report prints a North Star score only when all ten workloads count.

A measured window counts only if the generator sent it on time (dispatch
p99 at most 10% of the workload's p99 limit); a late one is repeated at
most twice. At the end of each trial the same generator drives a server
that does nothing at 1.5 times the highest rate used, which must answer
with a p99 within a quarter of the limit. Otherwise the workload has no
ratio. These are failures of the generator, not of a service.

### The generator

`-engine` selects how it drives the connections; the output names it
(`engine`, `engine_mode`), and both sides of a comparison must use the same.
There is one loop, or for `net` one scheduler slot, per CPU that the process
may use (`gen_threads`):

- `poll`: one loop per CPU owns its connections and never sleeps.
- `wait`: the same loop, but it sleeps in `epoll_pwait2` until the next slot
  is due or an answer arrives, which leaves the CPU to a dependency.
- `net`: a goroutine per connection (paced readers, streams, W9 and W10).

Every slot is counted: answered, wrong, refused, timed out, or expired before
it could be sent. The run fails if planned and counted slots differ. Latency
runs from the scheduled time. What is not the service's doing is shown apart:

- `dispatch_p50/p99/max_ms`: from the moment the slot was due and its
  connection free to the send.
- `conn_wait_p99/max_ms`: how long due slots waited for a busy connection.
- `read_delay_p99/max_ms`: upper bound of how late an answer was read.
- `gen_loop_max_ms`: longest turn of the loop, that is, its longest absence.
- `steal_ms`, `gen_gc_runs`, `gen_gc_pause_ms`.
- `snapshots_ms`: begin and end of the two readings of the CPU counters, from
  the start of the window. They take milliseconds, so they lie outside it;
  `snapshot_in_window` is true if one did not. The CPU figures are scaled to
  the window.

`-mode control` is a W1 server that does nothing and sleeps between requests. It can be told to be
slow (`-control-delay`, `-control-delay-every`, `-control-pause`,
`-control-pause-every`), so that the generator's figures can be checked
against known delays; on SIGTERM it prints how many requests it served.

One-shot has one round, the other engines three (more while the interval
of the in-process score is wider than +/-7%). The interval uses Student's t
with Welch-Satterthwaite degrees of freedom on the log ratios. Machine
noise biases a ratio upwards, in Neura's favour: about 0.3% on a quiet
machine, 2-3% at the noise of the surveys, 4-5% at 20-50% noise.

Known difference: the Java services send a 35-byte Date header and Neura's
do not. W1's request validation is the same on both sides
(`../test_w1_equal.py`).

`confirm --workloads w1 --engines java,neura-inproc` holds each engine at
its sustained rate for 15 minutes (design 14.7). It is separate because of
machine time and does not fit a lock that stops a hold at 10 minutes. A
public claim needs it; an internal score does not.

W2 and W7 need PostgreSQL 16 binaries in `/usr/lib/postgresql/16/bin`; the
runner creates its own cluster under `OUT/pg` with default durability.

`neura-inproc` is the experimental opt-in in-process mode: requests share a
process, so it is not comparable in isolation to the default one-shot mode.
The deviations from design section 14 are listed in `plan.json`; a result
from this runner is not a release qualification.
