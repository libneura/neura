# Fixed-work runtime comparisons

Use this Linux diagnostic to answer two questions: how much time does the same program take through a fresh runner and after warmup, and did changing the runtime speed up the same compiled input? It is **not** NPI-Go, NPI-Managed or NPI-Native. There is no aggregation. These short, single-CPU workloads do not cover services, UI, concurrency, tail latency, daemon costs or sustained memory pressure.

## Reproduce

Use Python 3.11+, Bash, C and C++20 compilers, Go 1.21+, Rust with edition 2024, .NET 10 SDK and a JDK with the compiler module (tested on 21). Put the tools on PATH and set DOTNET_ROOT if using a local .NET SDK. Build a Release Neura SDK and runtime first. RUNTIME must contain neura-run and a single lib/neura/libneura-core-*.so. Use the checkout matching the runtime headers, not just the same product version.

From the repository root, with COMPILER pointing to the neura executable, RUNTIME to its runtime build, REV to the runtime source revision and CPU to an available logical CPU:

```sh
B=tests/bench-wall/peers
OUT=$(mktemp -d)
bash "$B/build.sh" "$OUT" "$COMPILER" "$RUNTIME"
python3 "$B/compare.py" "$OUT" "$RUNTIME" "$OUT/smoke.jsonl" --revision "$REV" --cpu "$CPU" --smoke
python3 "$B/compare.py" "$OUT" "$RUNTIME" "$OUT/baseline.jsonl" --revision "$REV" --cpu "$CPU"
```

Go defaults to GOAMD64=v1; set GOAMD64=v4 before building on a compatible x86-64 host to reproduce the v4 configuration. Rust uses the build CPU, opt-level 3, fat LTO, one codegen unit and forbids unsafe code in these fixtures. Go uses native optimizing compilation without cgo. Neither uses PGO. The ordinary Java and C# implementations are reused without modifying their algorithms. This is neither a search over tuning flags nor a comparison against Native AOT.

For an interleaved **runtime-only** comparison, leave the first runtime directory untouched. Keep the images and peers. Build only the warm adapter from the new runtime's matching checkout. Set NEW_RUNTIME and NEW_REV to the new build and revision; keep OUT, RUNTIME and REV absolute or independent of checkout.

```sh
cp "$OUT/warm-neura" "$OUT/warm-previous"
bash "$B/build-warm.sh" "$OUT" "$NEW_RUNTIME"
python3 "$B/compare.py" "$OUT" "$NEW_RUNTIME" "$OUT/paired.jsonl" \
    --revision "$NEW_REV" --cpu "$CPU" --previous "$RUNTIME" "$OUT/warm-previous" "$REV"
```

The previous and candidate binaries run consecutively in alternating order. Report compiler and standard library changes separately using regenerated images. Do not attribute those changes to the runtime.

## Protocol

The eight full sizes below are fixed before timing. Smoke mode instead uses size 11, one fork, one warmup and one sample, and emits no scores.

| Workload | Size | Observable result |
| --- | ---: | --- |
| Collatz | 100,000 | Start, longest chain, total chain lengths |
| Mandelbrot | 80 | Interior count and row-order bitmap checksum |
| String building | 400,000 | Byte length and checksum over every byte |
| Text split | 15,000 | Match count, joined bytes and checksum |
| Parse results | 500 | Counts by outcome, value and error-offset checksum |
| Hash map | 200,000 | Size, lookup sum and insertion-order checksum after edits |
| Object churn | 1,000 | Survivor count and checksum across generations |
| Binary trees | 16 | Stretch, intermediate and retained tree counts |

Rust covers the first five; Go, C#, Java and Neura cover all eight. Go stores insertion order alongside its unordered map. The text workloads process ASCII. The fixtures exercise idiomatic production APIs and numeric operations on bounded inputs, not equivalent representations or overflow handling on arbitrary data.

- **Cold:** five independent launches. The clock spans fork through exit, including loading, initialization, compilation at run time and printing. These are cold processes, not cold disk caches. Neura runs a prebuilt image through neura-run; .NET uses its Release apphost with default tiering; Java launches the fixture's main. Compilation of artifacts is not timed.
- **Warm:** three independent processes, three samples per process. Discard two initial invocations for Go, Rust and Neura; allow ten for the JITs. Neura reuses the loaded image, bindings and TierCache through warm-neura.cpp. The other processes reuse compiled code and invoke the workload anew. Timed work includes building the result string; writing to the terminal is excluded. Neura also parses its size inside the workload; peers parse it once. HotSpot uses Serial GC and a 384 MiB heap ceiling on both tracks, with synchronous compilation (-Xbatch) on warm runs. Warm .NET disables tiering to request optimizing JIT compilation from the start. Fixed warmups do not prove steady state.
- **Resources:** all threads inherit a single logical CPU. GOMAXPROCS=1; Neura GPU off, ordinary tier policy, 10¹² steps and 2²⁶ heap cells. No remote service, daemon or SDK launcher is used. Each process has a 60-second alarm. Observed peak RSS above 512 MiB disqualifies that comparison; this is not a hard memory partition. Linux wait4 records CPU time and peak RSS for the **whole** child process, including warmup, not just a single iteration. A small launcher avoids charging Python's inherited high-water mark to the child.
- **Validity:** every implementation must produce identical stdout bytes. Warm wrappers additionally check every repetition against their first result. The harness retains failed forks and withholds the entire case/track summary on a failure. A truncated report, nonzero exit, missing case or output mismatch is not a complete pass.
- **Reading JSONL:** the first record describes the machine, toolchain and artifact hashes. The remaining 16 records include expected output, fork-level SHA-256, wall samples, process CPU, peak RSS and summaries. Elapsed time is the median of fork medians. A ratio is reference time divided by Neura time; below 1 means Neura was slower. Paired speedups additionally preserve the old/new ratio of each corresponding fork. The observed fork range is not a confidence interval. Use more repetitions on controlled hardware before making performance claims.

## Extended comparison

Pass `--extended` to `compare.py` for all 17 Neura, Java and C# fixtures. Use the same flag for the smoke run. Go and Rust retain their original coverage. A missing implementation contributes no timing. The nine additional workloads use their declared full sizes.

| Workload | Size | Workload | Size |
| --- | ---: | --- | ---: |
| Closures | 400 | Dispatch | 600 |
| Fannkuch | 9 | Matrix multiply | 90 |
| N-body | 2,500 | SHA-256 | 500,000 |
| Sieve | 3,000,000 | Sort | 250,000 |
| Spectral norm | 64 | | |

The extended run uses five fresh processes per implementation on each track. Each warm process runs 12 untimed iterations followed by seven samples. Some Neura workloads still compile during the first few repetitions, so use the same longer warmup across all implementations and examine the individual samples. Keep the default eight-workload results separate. The extended report has 34 case records plus the header, including failures. The smoke inputs stay at 11 except for factorial-time Fannkuch, which uses 5.
