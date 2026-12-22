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
