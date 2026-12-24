# Neura against Java over W1-W10

`plan.json` fixes the weights, latency targets, run parameters and sizing
sweeps. It was committed before any comparison was measured; editing it
voids the results collected under it (each result records its hash).

- `loadgen/`: the Go load generator. One process per window, closed or open
  loop, latency from the scheduled arrival, every response checked against
  its own oracle. `-mode control` calibrates it, `-mode origins` serves the
  W3 downstreams, `-mode idle` is the W5 epoch.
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

Every service is warmed before it is measured: 5 s closed-loop windows
until the mean of the last six is at most 5% above the six before (60 to
180 s; a workload may be given more for both engines). The curve is kept
in the result. A hold has Java and one Neura engine and may take 1200 s.

A measured window counts only if the generator sent it on time (dispatch
p99 at most 10% of the workload's p99 limit) and other processes used at
most 0.25 CPU during it; otherwise it is repeated at most twice. At the end
of each trial the same generator drives a server that does nothing, at one
rate per workload fixed from sizing and the same for every engine, which
must answer with a p99 within a quarter of the limit. Otherwise the
workload has no ratio. None of these is a failure of a service. A hold in
which that happened is repeated whole, at most twice, whatever its numbers
were; the report marks and counts such holds.

Known limit of the outside-CPU figure: under the hold's own load it reads
low, by at least 0.04 CPU, amount not measured (quiet idle reads 0.03-0.11,
while the windows of loaded holds read 0, where the value is clamped).

Each W5 trial runs the same idle epoch against a server that does nothing,
right before and right after the service's. If either takes more than 8 s to
open or fails a connection, the trial is invalid: the generator decided the
time. If both pass and the service takes more than 8 s and more than 4 times
the slower control, the trial failed and counts against that side.

W5 has no prewarm, only a light load: it holds 10,000 idle connections and
scores the total memory of the service's process tree (Java's over
Neura's), each side sized on W5 itself for the smallest total.

W9 has its own warmup (3 s) and window (6 s), longer than a paced stream.
In-process is also sized with 1 and 2 event loops where the host has
`--in-process-executors`.

One-shot has one round, the other engines three (more while the interval
of the in-process score is wider than +/-7%). The interval uses Student's t
with Welch-Satterthwaite degrees of freedom on the log ratios. Machine
noise biases a ratio in favour of whichever engine sustains the larger
share of its own peak (+1.7% to -1.5% at the noise of the surveys, up to
+-4% at 20-50% noise), so 1.50x is claimed only if the lower end of the
interval, less 4%, is above it.

Known difference: the Java services send a 35-byte Date header and Neura's
do not. W1's request validation is the same on both sides
(`../test_w1_equal.py`).

Before sizing, `run --warmup-only` records every candidate's warm-up curve
in `OUT/warmup.jsonl`; set the prewarm maxima from it, commit the plan, and
size in a new directory. A candidate that loses every sizing attempt to a
cold start stops the run.

A latency workload counts only with a passing control, a trivial server in
the same hold, judged for each Neura engine by its own holds. Without one, or when the generator loses its sizing, it is
"not measurable on this machine" for both sides (W6 follows W1). That stays for the whole
`--out`: to try again, use a new one. The score
is then printed as incomplete, naming those workloads and weights, nothing is
claimed, and the result over the measurable ones is printed separately, not
as the target of design section 14. A window in which the generator read its
CPU counters is invalid. W1's closed-loop throughput and CPU per request are
printed as information.

1.50x is claimed only if it also holds with every ratio capped at 3. A side
that sustains under 10% of its own closed-loop peak blocks the claim until
`OUT/explanations.json` (`{"w3/java": "why"}`) explains it. The report
prints the score without each workload in turn.

The queue runs a hold at nice -10 with everything it starts, for Java and
Neura alike; each row records the service's and the database's nice value.

`run` and `confirm` refuse to start while `kernel.sched_autogroup_enabled`
is 1, because nice then has no effect across sessions; each row records it.

Each row records the generator's engine, engine mode and thread count. The trivial-server
check uses the same, and two sides driven differently are not compared.

`confirm --workloads w1 --engines java,neura-inproc` holds each engine at
its sustained rate for 15 minutes (design 14.7). It is separate because of
machine time and does not fit a lock that stops a hold at 20 minutes. A
public claim needs it; an internal score does not.

W2 and W7 need PostgreSQL 16 binaries in `/usr/lib/postgresql/16/bin`; the
runner creates its own cluster under `OUT/pg` with default durability.

`neura-inproc` is the experimental opt-in in-process mode: requests share a
process, so it is not comparable in isolation to the default one-shot mode.
The deviations from design section 14 are listed in `plan.json`; a result
from this runner is not a release qualification.
