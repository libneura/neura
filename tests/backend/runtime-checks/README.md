# Hand-built images the loader or the runtime refuses

Each `.nvra` file here is an NVR image in assembler text. Each one does something that only a hand-built image can do: an operation the compiler never emits, or an operand whose type only the runtime knows. It pins one check of the memory-safety case ([docs/design/MemorySafety031.md](../../../docs/design/MemorySafety031.md), gaps 10, 13, 14, 17, 27, 29 and 33). The `request-*` and `load-request-*` files and `load-select-arm-kind-5`, `-255` and `load-select-request-arm-not-uint64` pin the checks of started host requests ([NVR 1.14](../../../docs/runtime/NVR.md#started-host-requests-114)). Each `load-request-*` and `load-select-*` file of those is [`concurrency-io/started/request-operations.nvra`](../concurrency-io/started/request-operations.nvra), which loads and runs, with one field changed.

The first line says what must happen:

- `; expect: STATUS DETAIL`: the image loads, and its run traps with exit status `STATUS` and a trap detail that contains `DETAIL`. This must hold at tier 0, at tier 2 with a tier cache, with one and with two parallel workers, and on a repeated run.
- `; expect-load: FRAGMENT`: the loader rejects the image as invalid, with a message that contains `FRAGMENT`.

The comment lines after it give the case and the check it pins. The CTest entry `backend-vm` runs the files through `hand_built_images_are_refused_where_the_loader_or_the_runtime_checks_them` in `tests/backend/vm_tests.cpp`. The files are also seeds for the phase 2 image fuzzer.
