# The NVR image fuzzer

`neura_image_fuzz` (`image_fuzz.cpp`) mutates NVR images and checks what the loader and the runtime do with them. It is phase 2, item 4 of the memory-safety case ([docs/design/MemorySafety031.md](../../docs/design/MemorySafety031.md)).

## What it checks

For each input it:

1. Loads the image with the production loader. A `LoadError` is a correct rejection. Any other exception is a finding.
2. Runs it at tier 0 under small limits: 4,000 steps, 64 frames, 2^16 heap cells, 2^16 handles and 32 tasks.
   - Every host import is bound to a stub. An import whose success type is void succeeds, so programs run past their console output; every other import fails with error 1. No capability is reachable.
3. Runs it again at tier 2, with every block lifted and every program formed at once, and tier 3 on its IR interpreter. Half the inputs use two parallel workers. With `--native` (Linux x86-64 only), tier 3 runs as machine code and the region JIT is on. The dispatch-only CI workflow `image-fuzz.yml` uses this mode.

**What counts as a finding:**

- a crash, including an AddressSanitizer or UndefinedBehaviorSanitizer report in a sanitized build;
- a hang past 30 seconds;
- an exception from the runtime (an internal error);
- a difference between the two runs in the outcome, the exit status, the trap kind or the step count, and for an image with tasks also in the trap's text, the peak heap cells or the peak task count.

An image with tasks runs under a quantum from 1 to 1,024 polls and a heap limit from 300 to 2^16 cells, both chosen by the iteration number and the same for the two runs, so that a turn ends and a frame's cells stop fitting at many places.

Half the inputs of a campaign run with `NEURA_TIER3_VERIFY=1`. A violation of a Tier 3 verifier rule then aborts the run, which is also a finding.

## Mutations

**Structural.** The fuzzer decodes the image, edits one to four fields, and encodes it again. The fields it edits:

- function result types, further result words, parameter counts and frames;
- a call's result slot and arguments;
- an exit's immediate, target, resume block, state or scheduler operation, arguments, kind and error slot;
- a type's kind or reference;
- a layout's parent or fields;
- a constant's payload or type;
- a block's graph or selector;
- the `TRNS` marks;
- the declared version.

**Byte-level, in place.** Most of these keep the size, so the header and the directory still describe the image:

- bit flips;
- bytes;
- 32-bit values likely to break an index;
- splices from another seed.

The rest insert, erase or truncate.

**Focus.** `--focus` aims a campaign at one area:

| Focus | What it does |
| --- | --- |
| `results` | Overwrites the result type and result-word fields of the first function record in the `FUNC` section, which the writer never encodes out of range |
| `append-run` | Swaps an operand of an existing `append-run` exit for another value of its type, or changes its kind; otherwise plants one with typed operands. Since the loader checks that a run is its loop's (NVR.md, "Managed list runs"), most of these are rejected there, so this focus now mostly tests that check; `clamps` covers the runtime's batches |
| `kernels` | Swaps an operand of an existing kernel exit, or plants a kernel exit and a `KERN` entry naming a real kernel with random types |
| `hooks` | Plants the class hook forms of images of NVR 1.8 and 1.9 with typed operands: `hook-enter` and `hook-leave`, field and global reads with a fallback, writes of a whole field, global or element, and casts that check a nil's policy word |

## Running it

Seeds are `.nvr` files. `make-seeds.py` builds them:

- the trap cases of `tests/backend/runtime-checks`, assembled;
- a few programs, including `seeds/append-runs.nra`, whose standard-library helpers the converter turns into `append-run` exits, and `seeds/tasks.nra`, whose tasks loop, call and recurse;
- `tests/backend/released/hooks030.nvr`, and one image per class hook form cut from it, which keeps the first exit of that form and turns the other hook exits into continues;
- a copy of `corpus/`.

A sanitized build (`-fsanitize=address,undefined`, as in Tier 2's sanitizer shards) in `build-asan/` makes each memory error a crash that the campaign records:

```sh
python3 tests/fuzz/make-seeds.py --neura build/neura --out build-asan/fuzz-seeds
build-asan/neura_image_fuzz run --seeds build-asan/fuzz-seeds \
    --out build-asan/campaign --seed 1 --hours 1 --focus results
```

A campaign writes these to its `--out` directory:

- each finding, as `findings/<kind>-<seed>-<iteration>.nvr` with its `.log`;
- `rejections.txt`, the distinct loader rejections it reached, with their numbers taken out;
- `interesting/`, the first input of each distinct run outcome mutated from a seed of at most 8 KiB, the candidates for the corpus.

Each input runs in a child process. Everything is a function of `--seed` and the iteration number. Only the campaign's total hours are printed, never the product's speed.

## Managed list runs

`neura_image_fuzz clamps [--seed N] [--iterations N] [--keep DIR] <seeds>...` checks the clamps of a batched managed list run (docs/runtime/NVM.md, "Managed list runs"): a batch must stop where the element-wise loop stops, whatever limit ends the run. It mutates the seeds with the `append-run` focus, in this process, and runs the seeds and each mutant that loads at tier 1 twice: once as it is, and once with a block observer, under which every `append-run` takes the element-wise path. It compares the two runs under the fuzzer's limits, then under `--max-steps` and `--max-heap-cells` at up to 200 values from 1 to the run's total plus 2. The outcome, the trap detail, the steps and the peak heap cells must be equal.

- **Strict comparisons.** A seed must match, and so must a mutant that keeps its seed's loops around the `append-run` exits: the functions that hold them, and every graph, constant and type, as in the seed.
- **Changed loops.** The loader rejects an exit whose index, end or kind is not its loop's (NVR.md, "Managed list runs"). It does not check the graphs' arithmetic, though, so a mutant that changes the head's test or the latch's increment can still describe a batch the loop does not make. `--keep DIR` writes each such mutant to `DIR`. Before the loader checked loops, such mutants differed (gap 33 of the safety case). For a mutant that changed a loop the command checks only that the runtime raised no internal error and that the observer took the element-wise path. It reports how many comparisons differed.
- **Failures.** It fails on a finding, when fewer mutants than seeds batched a run, or when no step or heap limit trap followed a batch.

`image-fuzz-append-runs` (`append-runs.cmake`) builds `seeds/append-runs.nra` and `seeds/append-run-clamps.nra` and runs 150 mutants. Removing the step clamp or the heap clamp from `append_run` (`src/nvm/machine.cpp`) makes it fail. The storage clamp (`Heap::max_elements`) cannot bind before the heap limit on a 64-bit host and is not reached.

## The corpus

`corpus/` holds minimized images, at most 2 MiB in all, that the CTest entry `image-fuzz-corpus` replays: `neura_image_fuzz replay tests/fuzz/corpus`. Each image is loaded, then run at tier 0 and twice at tier 2. The entry fails if an image no longer loads, on an internal error, or on a difference. Its sanitizer coverage comes from the Tier 2 sanitizer shards.

`corpus/MANIFEST.md` lists, for each file, where it came from, what it pins, and its expected outcome.

## The kernel fuzz driver

`neura_kernel_fuzz` (`kernel_fuzz.cpp`) is gap 20 of the memory-safety case: it calls every kernel of the generated table (`src/kernels/kernel_table.inc`) with random and boundary arguments. It lays arguments out as `Machine::run_kernel` does, from the kernel's binding and the table's buffer formulas, and gives each argument an allocation of exactly its length (a zero length gets a zero-byte allocation), so a sanitized build reports any access past a length, a capacity or a state size. Each call runs twice, the second time with other bytes in the outputs and scratch, and the two must agree on status, result, output bytes, writable views and state.

```sh
build-asan/neura_kernel_fuzz run --seed 1 --iterations 20000          # every kernel
build-asan/neura_kernel_fuzz run --seed 7 --iterations 5000 --kernel neura.text.split
```

`neura_kernel_fuzz exponents` (CTest `kernel-fuzz-exponents`) sweeps every biased exponent of a double (0 to 2047), eleven mantissas for each and both signs, through the 22 float64 kernels and each of the two arguments of the two-argument ones: the whole domain of the exponent-derived array indices of fdlibm's argument reduction, 2,748,416 calls. CTest runs `kernel-fuzz` (seed 1, 200 iterations per kernel) in every build; the sanitizer jobs make it a memory check. A seed names a whole run and no clock is read. States are the family's `init` result or random bytes, since an image may pass any bytes. The driver does not find a kernel that is wrong only for a longer input than about 300 elements or for a state no sequence of calls reaches.

## The server decoder fuzzer

`neura_server_decoder_fuzz` (`server_decoder_fuzz.cpp`) mutates the bytes that the server's decoders take from outside: the worker channel's frames, the bodies of its Hello, Assign and Head messages, and HTTP/1 requests. A seed is a valid encoding from the project's own encoders (`encode_header`, `encode_hello`, `encode_assign`, `encode_head`), or a written request for HTTP/1, which has no request encoder. Each input has one to four mutations: bit flips, byte edits, inserted, erased and duplicated ranges, a one-, two- or four-byte length field overwritten by a boundary value, a digit run of an HTTP/1 length or chunk size replaced, truncation, and a splice from another seed. Half the HTTP/1 inputs keep their head and mutate only what follows it, which drives the fixed-length and chunked paths. The worker frames and the HTTP/1 requests are fed in random-sized pieces.

A decoder must return. An error is a correct answer; a crash, an access out of bounds in a sanitized build, a loop without progress (the CTest timeout) and a broken invariant are findings. The invariants checked on what a decoder accepts:

- every length and slice lies within the input, and a decoder consumes no more than it was given;
- a frame header re-encodes to the bytes it was decoded from, and a decoded Hello, Assign or Head re-encodes to its input;
- a decoded head has a token method, an origin-form or `*` target, at most 100 fields, lowercase token names, values without CR, LF or NUL, one `host` and one merged `content-length`, within the head and body limits;
- splitting a request into other pieces gives the same event, status, head and body.

```sh
build/neura_server_decoder_fuzz run worker-wire --seed 1 --iterations 50000
build/neura_server_decoder_fuzz run worker-messages --seed 1 --iterations 100000
build/neura_server_decoder_fuzz run http1 --seed 1 --iterations 50000 --first 1234   # repeat from iteration 1234
```

Every input is a function of `--seed` and its iteration number. A failure prints the seed, the iteration, the limits where they vary, and the input in hex. CTest runs `server-decoder-fuzz-worker-wire`, `server-decoder-fuzz-worker-messages` and `server-decoder-fuzz-http1` with seed 1 in every build that has the server; the sanitizer jobs make them a memory check, and a longer campaign takes more iterations and other seeds in `build-asan/`. The fuzzer does not open a socket, so it does not cover the channel's reads and writes or the connection's handling of what the decoders return.

## The worker call fuzzer

`neura_worker_call_fuzz` (`worker_call_fuzz.cpp`, CTest `server-worker-call-fuzz`) answers mutated sequences of the calls a request worker makes, with the host's own code: `worker::answer_call` for configuration lookups and metrics, and `SqlHost::answer` on a real session for SQL (an SQLite pool in a temporary directory, in builds with SQL; without SQL every SQL call is refused). The worker is the less trusted side of the channel. The seeds are recorded sequences built with the worker's encoders: a pool lookup, a connection, a table, a transaction, inserts and queries with every value kind, a cursor read in pages, configuration keys including the host's `sql.` keys, counters and gauges. Each input mutates one sequence one to four times: a call's bytes as above (with large counts and lengths such as 999,999,999 among the boundary values), or calls duplicated, dropped, swapped or taken from another sequence. Findings are a crash, an answer the worker could not decode, that names another call or would not fit in a channel frame, a lookup of a `sql.` key, a metric table over 1,024 names or a counter below zero, a sequence running more than 5 s past its 250 ms session deadline, and more than 64 MiB held at once beyond what was held before the sequence, counted for C++ allocations and for SQLite's (the fuzzer turns SQLite's memory counts on). Every run from iteration 0 first answers the recorded sequences unmutated.

`--large-values` also runs, after them, queries that build a value of 999,999,999 bytes inside the host (`randomblob`, `zeroblob`, `hex`) and a sort of as many rows of 900,000 bytes. The server pool's bound on one value, 1,000,000 bytes, refuses the first with `TooLarge`; the sort is held in memory under the host's bound on SQLite's memory ([memory bounds](../../docs/runtime/Sql.md#memory-bounds)) and fails with `TooLarge` there, or at the session's deadline. The fuzz host sets that bound to 32 MiB with `sql.memory_bytes`, below the 64 MiB finding threshold, so a sort the bound allows is never a finding. CTest runs them.

```sh
build/neura_worker_call_fuzz run --seed 1 --iterations 20000
build/neura_worker_call_fuzz run --seed 1 --iterations 20000 --large-values
```

## The HTTP mutation tests

The six files in `tests/stdlib/net-fuzz/` (HTTP/1, HTTP/2, WebSocket, server-sent events, gRPC and multipart; CTest `stdlib-net-fuzz` and `stdlib-net-fuzz-<family>`) run the standard library's parsers on mutations of recorded inputs (`support/mutator.nra`). Each file lists its campaigns: a seed input, a check that runs a parser on one input, and the generator seed of the random edits. A campaign's inputs are every truncation of the seed, two bit flips of every `stride`th byte, and `rounds` inputs of one to four random edits. A check must return on every input; a trap fails the test.

The CTest entry first runs the file's tests with `neura test` under the file's `--max-steps`, which bounds each test, so one campaign of thousands of inputs. A bound of that size cannot see one input whose work is far out of proportion to its length. So `budget.py` then builds the file as a program and runs every input again on its own, with fresh state, through `neura run --each`, under a step limit of its own:

    budget(input) = startup + steps_per_byte * class(length)

`startup` is the steps of a run that checks nothing (the member `noop`), measured once per file. `steps_per_byte` is the campaign's own, the last argument of its `Campaign`. `class(length)` is the smallest power of two that is at least the input's length in bytes plus 64. The inputs of one class run in one `--each` run, so the budget of an input is at least `startup + steps_per_byte * (length + 64)` and less than twice that. An input over its budget, or one whose check traps, is a finding: the script prints the file, the campaign, its generator seed, the input's index among the campaign's inputs (in the order above), its length, the budget and the trap, then the input in hex, and the entry fails.

Each campaign's `steps_per_byte` is about three times the smallest value under which all its inputs pass, which `budget.py --calibrate` finds; after a parser change makes a campaign slower in proportion, calibrate again rather than raise the per-test limit.

```sh
python3 tests/stdlib/net-fuzz/budget.py --neura build/neura --file tests/stdlib/net-fuzz/http1-tests.nra --work /tmp/fuzz-http1
python3 tests/stdlib/net-fuzz/budget.py --neura build/neura --file tests/stdlib/net-fuzz/http1-tests.nra --work /tmp/fuzz-http1 --calibrate
build/neura run /tmp/fuzz-http1/http1-tests.nvr -- response-heads <hex>   # one input again
```

The per-input runs are separate runs of one image rather than tests: `neura test --max-steps` bounds a whole test, and running the inputs in parallel workers would need the parsers' values to cross between tasks, which they cannot. `--each` starts each run from the image's initial state in the same process, so the per-input pass takes a few seconds per file.
