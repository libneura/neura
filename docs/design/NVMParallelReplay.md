# NVM observable operations and replay

The reference path below is implemented. The parallel contract is an M1
design, **not** a supported trace format, scheduler mode or production claim.

## Reference compatibility (M0)

The [NVM](../runtime/NVM.md#traces-of-images-with-tasks),
[text codec](../../src/nvm/trace_file.cpp) and
[replayer](../../src/nvm/trace.cpp) define the legacy path. Keep that path
independent of parallel event order. Do not translate task ticks into v5
operation numbers.

| Writer selection | Information preserved on replay |
| --- | --- |
| 1: no task settings or callbacks | Ordered imports, interface versions, value arguments, recorded completions and terminal status or trap. |
| 2: callbacks without task settings | Additionally invoke the recorded callback in the execution, answer its nested requests recursively and compare its return. Never load the native library. |
| 3: task image without an executed request-start | Restore quantum and task, queued-message and pending-request limits. Check request task, decision tick and overlap; replay deliveries and clock events in order. |
| 4: a request-start executed | Additionally match the started flag and restore an explicit held-answer cell bound when present. Starting does not park the issuer. Taking the answer is an image operation, not another delivery. |

These are writer choices, not new reader restrictions. Preserve reader
compatibility, including task-image dispatch by transfer metadata and refusal
of task settings on non-task images. A request-start marker is invalid before
v4. Supply the original heap limit separately: absent an explicit held-answer
bound it also bounds held answers. A trace is not a full image or run manifest.

Reference scheduling numbers tasks in creation order from root 0. A tick
counts scheduling decisions, not elapsed time or individual polls. FIFO
dispatch, quantum polls, service modes and the recorded event order determine
the next task. Replay matches calls in request order even if they completed
out of order. A delivery references a pending request by zero-based request
index. Its cancellation bit means cancellation reached the operation before
delivery, not that cancellation won. Preserve the service/version-specific
rules for cancellation answers and earlier stream cancellations. An
abandoned operation has no delivered result. Reject missed ticks, impossible
deliveries, ineffective clock advances, waits with no progress event,
unconsumed records, invalid answers and changed outcomes. Reproduction does
not authenticate the original history: two legal delivery positions need not
be distinguishable by subsequent requests.

### Independent archive regression

Run from the repository root on Linux:

```sh
python3 tests/concurrency/replay/legacy.py --neura build/neura
python3 tests/concurrency/replay/legacy.py --neura build/neura --runner build/neura-run
```

The [test](../../tests/concurrency/replay/legacy.py) builds the four source
programs afresh. It never records a replacement oracle. It replays under
`--deny-all` with closed input and no native library staged, checking stdout,
stderr and exit status. The CLI still presents recorded console output.
Task cases intentionally pass conflicting quantum and task limits. Each case
also requires divergence after changing a request argument, callback return,
tick or started marker respectively.

- v1 and v4 reuse the console read-lines and started TCP standard library archives.
- v2 was recorded from the dynamic-foreign upcalls program on x86-64 Linux
  with the test mathops library passed as `./libmathops.so`. Native addresses
  were replaced consistently with synthetic values in integers and packed
  little-endian arguments, preserving offsets. This tests that particular
  recorded ABI, not arbitrary cross-ABI replay.
- v3 was recorded from the channel-order concurrency program with default
  settings. Both new archives were captured using the RC2 runtime at
  `6ea5282a4`; they are format regression cases, not captures from historical
  releases. These tests supplement rather than replace the live I/O,
  cancellation, schedule and malformed-input suites.
