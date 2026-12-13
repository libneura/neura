# Linux release evidence: per-commit gate

The audit joins hashes and supported acceptance gates for **one exact
Neura source commit**. A checked link is not proof the claimed evidence
was collected and is not production qualification. The checker does not
start any service, benchmark, database or load generator.

Run it on a preserved read-only evidence directory:

```sh
python3 tests/bench-service/release_evidence.py \
  --index path/to/bundle/index.json \
  --expected-commit FULL_LOWERCASE_GIT_SHA \
  --output new-release-evidence-audit.json
```

A missing or ineligible check yields exit 1, while still writing the
artifact, receipt and material entries that blocked review. An invalid
invocation or output path yields exit 2. An otherwise successful run
only means `evidence_links_complete`; `production_qualified` remains
false and the headline is always withheld. A CI status, short wire
smoke, external calculator output or old speedup is never evidence
for a different build or release commit.

## Bundle format

The index has `schema: "nvm-linux-release-evidence-v1"`,
`commit` (exact 40 lowercase characters), `platform: "linux"`,
`artifacts` and `receipts`. Files stay inside the bundle and each
descriptor carries its relative path, exact byte count and SHA-256:

```json
{"path":"executables/neura-run","bytes":123456,"sha256":"<64 lowercase hex>"}
```

Do not copy the placeholders into an evidence submission. Generate
hashes from the actual frozen files as archived, not printed runtime
version strings. Mandatory artifact keys are:

| Key | Artifact |
| --- | --- |
| `neura` | Exact deployed Neura build bundle used by W1–W10 |
| `compiler` | Actual compiler executable in the approved Linux build |
| `nvm` | Actual runtime executable, or immutable runtime binary artifact |
| `sdk` | Actual Linux SDK package used by the tested SDK runner |
| `host` | Actual Linux service host executable |
| `java` | Actual deployed pinned Java reference service bundle |
| `jdk` | Actual pinned Java distribution used by the reference |

The `receipts` map names descriptor files `build`, `deterministic`,
`reference` and `w1` through `w10`. Each descriptor resolves to a JSON
envelope with `kind`, `commit`, `artifacts` (the exact top-level seven
digest strings, plus other workload digests if wanted) and `files`
(the required evidence descriptors below). Workload launch manifests
must also pin these same seven names; do not substitute an unrelated
SDK or JVM while keeping the same source revision. Retain compile
commands, build environment, target executable identity, test commands
and raw signed or access-controlled original logs for human review.

## Required material and minimum scope

- **Build:** `report`, `build-log`, `sdk-log`, `nvm-log`, `host-log`.
  In the report, pin `commit`, the `artifacts` hashes, `platform: "linux"`,
  `toolchain`, `clean_source: true`, `build_exit: 0`, and
  `entry_smokes` exit codes for `nvm`, `sdk`, `host`. The logs must
  independently show the actual artifacts and user-facing exercises.
- **Deterministic:** `report` plus raw log attachments
  `reference-conformance`, `cross-tier-differential`,
  `schedule-exploration`, `asan`, `ubsan`, `tsan`, `lsan`,
  `legacy-replay`, and `parallel-replay`. The report must carry the
  same commit/artifacts; a `suites` object with positive `passed`, no
  `failed` or `skipped`, and `exit: 0` per listed lane; and
  `trace_versions: [1,2,3,4]`. Its `parallel_replay` record must show
  at least 1,000 `unique_recordings`, that many `one_worker_matches`
  and `original_worker_matches`, and zero `divergences` or
  `real_external_effects`. Unsupported sanitizer or tier coverage
  remains a release blocker here, not a passing test.
- **Reference:** `report` plus one raw check artifact per `w1`–`w10`.
  The report pins commit/artifacts and has a `workloads` map. Each
  item declares `mode: "reference"`, positive `checks`, and zero
  `failed` or `skipped`. The underlying coverage must exercise the
  real declared reference route and oracle. For example W2/W7 need
  actual disposable PostgreSQL evidence, not just compiled classes.
- **W1–W4, W7–W9:** the existing `manifest` and `samples`. The
  index checks the exact profile, offers, repetition order and
  candidate SHA in `settings.neura_revision`, then runs the matrix
  reducer. A ratio in a supplied report cannot fill a missing
  input. Matrix outcomes and resource policies must be eligible.
- **W5:** `bindings` and full idle JSON observations named
  `neura-1`, `neura-2`, `neura-3`, `java-1`, `java-2`, `java-3`.
  The binding receipt pins `commit`, `artifacts` and an
  `observations` map from each name to its SHA-256. Preserve
  independently observed deployment and launch identity. Require
  100,000 original sockets in open, idle, and final-probe phases
  in every trial, with complete retained raw slots, resource domains
  and descriptor/footprint evidence. Smaller diagnostics cannot
  replace the full workload.
- **W6:** the W6 `plan` and, for each `neura` and `java`, files
  `<engine>-started`, `<engine>-completed`, `<engine>-arrivals`,
  `<engine>-controls`. Keep the journal's canonical filenames
  together. The plan must derive from the same verified W1 raw
  manifest/observations in this bundle, not a copied rate. The
  checker reruns journal normalization and the unchanged recovery
  gates for each engine.
- **W10:** `<engine>-plan`, `<engine>-run`, `<engine>-started`,
  `<engine>-completed`, `<engine>-arrivals`, `<engine>-gauges`,
  `<engine>-lifecycle`, for both engines. The start and completion
  receipts must bind the original raw driver journal to the same
  sustained epoch and exact plan. Diagnostic, partial and overlapping
  comparison runs cannot satisfy this check. Each
  plan pins the seven mandatory artifacts and `settings.neura_revision`.
  The checker reruns the exact 24-hour auditor and matches hardware,
  generator, service and dependency domains. The present HTTP mix
  is not evidence for long-lived Neura application state or NPI.

Each closed-loop or controlled profile has a different evidence
contract. Do not use an isolated prepared-App compatibility result
for full W1/W3, substitute an unpaired result, fill an unobservable
queue counter with zero, ignore compiler-generated-code coverage,
or average away a missing workload. Even when the normalized gates
are all present, require independent logs, release safety and support
review, including the intended production lifecycle and full
semantic coverage.

## Qualification still missing here

Prepared-v1 minimal startup checks, local scheduler diagnostics and
the small W1–W10 synthetic loopback checks are not sustained Linux
evidence. This workspace lacks a verified dedicated cgroup v2 boundary
for resource-matched throughput. A disposable PostgreSQL W2 correctness
smoke is available, but exact-release W2/W7 database qualification,
W5 at 100,000 sockets, fully controlled W6/W9, the matched 24-hour W10
soak, and the exact-release replay/sanitizer corpus need their own
real receipts. This tool intentionally reports rather than
approximates those missing inputs.

### Prepared App lifecycle link

The `prepared-lifecycle` receipt has hash-checked `report` and `image`
files. Capture it with the [bounded observer](prepared/README.md).
The inner report must name the exact expected commit and pin the
same release host executable and observed fixture image. It must
show cold startup and a first correctly validated response, bounded
strict probe counts, observed child generations and rollover, clean
signal-driven shutdown, idle-connection and listener withdrawal,
and actual reaping/session retirement. Reported checks are
reevaluated offline; a scratch or commitless observation remains
diagnostic. No runtime metrics endpoint, in-flight drain guarantee,
telemetry exporter or production readiness is inferred.
