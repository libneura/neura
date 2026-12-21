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

`run` holds the lock for one service instance at a time (under 4 minutes).
W2 and W7 need PostgreSQL 16 binaries in `/usr/lib/postgresql/16/bin`; the
runner creates its own cluster under `OUT/pg` with default durability.

`neura-inproc` is the experimental opt-in in-process mode: requests share a
process, so it is not comparable in isolation to the default one-shot mode.
The deviations from design section 14 are listed in `plan.json`; a result
from this runner is not a release qualification.
