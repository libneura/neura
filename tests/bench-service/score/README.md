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
W2 and W7 need PostgreSQL 16 binaries in `/usr/lib/postgresql/16/bin`; the
runner creates its own cluster under `OUT/pg` with default durability.

`neura-inproc` is the experimental opt-in in-process mode: requests share a
process, so it is not comparable in isolation to the default one-shot mode.
The deviations from design section 14 are listed in `plan.json`; a result
from this runner is not a release qualification.
