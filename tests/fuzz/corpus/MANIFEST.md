# The image fuzzer's corpus

Each file is an image that a campaign of `neura_image_fuzz` mutated from a seed of at most 8 KiB, one image per distinct run outcome (README.md). None was a finding: each one loads, and its outcome is the same at tier 0 and at tier 2 with one or two workers. `image-fuzz-corpus` replays them and fails if that stops being true. The images that a campaign wrote as NVR 1.10, 1.11 or 1.17, versions no release wrote ([NVR](../../../docs/runtime/NVR.md#released-versions)), were disassembled and assembled again: 02, 04, 12, 13, 21, 27, 33 and 37 as NVR 1.18, and the class hook images 10 and 11 as 1.9, the newest version with class hooks. Each gives the same outcome at tiers 0, 1 and 2 as before.

| File | Campaign (focus) | Input | Expected outcome at every tier |
| --- | --- | --- | --- |
| `00-completed-with-n.nvr` | append-run | `ran-12-3666` | completed with 0 |
| `01-trapped-heap-limit-exceeded-allocation-of-n-cells-task-n.nvr` | append-run | `ran-12-11951` | trapped heap limit exceeded (allocation of 65537 cells (task 0)) |
| `02-trapped-heap-limit-exceeded-allocation-of-n-cells.nvr` | append-run | `ran-12-25679` | trapped heap limit exceeded (allocation of 49153 cells) |
| `03-trapped-heap-limit-exceeded-collection-length-exceeds-storag.nvr` | append-run | `ran-12-2154` | trapped heap limit exceeded (collection length exceeds storage limits (task 0)) |
| `04-trapped-heap-limit-exceeded-collection-length-exceeds-storag.nvr` | append-run | `ran-12-164` | trapped heap limit exceeded (collection length exceeds storage limits) |
| `05-trapped-index-out-of-bounds-index-n-for-length-n-task-n.nvr` | append-run | `ran-12-1877` | trapped index out of bounds (index 3 for length 1 (task 0)) |
| `06-trapped-index-out-of-bounds-index-n-for-length-n.nvr` | append-run | `ran-12-1522` | trapped index out of bounds (index 3 for length 1) |
| `07-trapped-invalid-class-hook-operation-a-frame-returns-with-a-.nvr` | hooks | `ran-14-651` | trapped invalid class hook operation (a frame returns with a class hook event open (task 0)) |
| `08-trapped-invalid-class-hook-operation-a-scheduler-operation-w.nvr` | hooks | `ran-14-583` | trapped invalid class hook operation (a scheduler operation with a class hook event open (task 0)) |
| `09-trapped-invalid-class-hook-operation-no-event-of-this-frame-.nvr` | hooks | `ran-14-59` | trapped invalid class hook operation (no event of this frame is open (item 0 of a parallel map)) |
| `10-trapped-invalid-class-hook-operation-no-event-of-this-frame-.nvr` | hooks | `ran-14-77` | trapped invalid class hook operation (no event of this frame is open (task 0)) |
| `11-trapped-invalid-class-hook-operation-no-event-of-this-frame-.nvr` | hooks | `ran-14-137` | trapped invalid class hook operation (no event of this frame is open) |
| `12-trapped-invalid-reference-handle-retained-cell-storage-is-re.nvr` | append-run | `ran-12-2520` | trapped invalid reference handle (pointer-owned storage is released by collection (task 0)) |
| `13-trapped-invalid-reference-handle-retained-cell-storage-is-re.nvr` | append-run | `ran-12-306` | trapped invalid reference handle (pointer-owned storage is released by collection) |
| `14-trapped-invalid-region-operation-token-n-is-not-a-live-regio.nvr` | none | `ran-15-14838` | trapped invalid region operation (token 1 is not a live region of this task (task 0)) |
| `15-trapped-invalid-region-operation-token-n-is-not-a-live-regio.nvr` | none | `ran-15-29315` | trapped invalid region operation (token 4611686018427387904 is not a live region of this task) |
| `16-trapped-invalid-task-operation-a-channel-capacity-is-not-neg.nvr` | kernels | `ran-13-9709` | trapped invalid task operation (a channel capacity is not negative (task 0)) |
| `17-trapped-invalid-task-operation-a-parallel-item-issued-a-host.nvr` | append-run | `ran-12-188` | trapped invalid task operation (a parallel item issued a host request (item 0 of a parallel map)) |
| `18-trapped-invalid-task-operation-a-parallel-item-s-limits-are-.nvr` | none | `ran-15-10336` | trapped invalid task operation (a parallel item's limits are positive (task 0)) |
| `19-trapped-invalid-task-operation-a-parallel-item-s-result-does.nvr` | append-run | `ran-12-2528` | trapped invalid task operation (a parallel item's result does not match its slot (task 0)) |
| `20-trapped-invalid-task-operation-a-value-that-enters-or-leaves.nvr` | append-run | `ran-12-1096` | trapped invalid task operation (a value that enters or leaves a parallel item is not transferable (item 0 of a parallel map)) |
| `21-trapped-invalid-task-operation-cannot-retain-a-scheduler-obj.nvr` | append-run | `ran-12-236` | trapped invalid task operation (cannot retain a scheduler object's storage (task 0)) |
| `22-trapped-invalid-task-operation-no-received-value-of-the-slot.nvr` | append-run | `ran-12-96` | trapped invalid task operation (no received value of the slot's type to take (task 0)) |
| `23-trapped-invalid-task-operation-the-guarded-value-does-not-ma.nvr` | append-run | `ran-12-879` | trapped invalid task operation (the guarded value does not match its slot (task 0)) |
| `24-trapped-invalid-task-operation-the-object-cannot-be-opened-a.nvr` | none | `ran-15-9329` | trapped invalid task operation (the object cannot be opened as a channel (task 0)) |
| `25-trapped-invalid-task-operation-the-object-cannot-be-opened-a.nvr` | none | `ran-15-41937` | trapped invalid task operation (the object cannot be opened as a guard (task 0)) |
| `26-trapped-invalid-task-operation-the-object-is-not-an-open-cha.nvr` | append-run | `ran-12-1451` | trapped invalid task operation (the object is not an open channel (task 0)) |
| `27-trapped-invalid-task-operation-the-object-is-not-an-open-gua.nvr` | none | `ran-15-32292` | trapped invalid task operation (the object is not an open guard (task 0)) |
| `28-trapped-invalid-task-operation-the-value-does-not-have-the-c.nvr` | append-run | `ran-12-518` | trapped invalid task operation (the value does not have the channel's element type (task 0)) |
| `29-trapped-program-trap-hi-task-n.nvr` | none | `ran-15-35549` | trapped program trap (hi (task 0)) |
| `30-trapped-program-trap-x-item-n-of-a-parallel-map.nvr` | none | `ran-15-9915` | trapped program trap (x (item 0 of a parallel map)) |
| `31-trapped-read-of-an-uninitialized-frame-slot-slot-n-item-n-of.nvr` | none | `ran-15-44464` | trapped read of an uninitialized frame slot (slot 1 (item 0 of a parallel map)) |
| `32-trapped-read-of-an-uninitialized-frame-slot-slot-n-task-n.nvr` | append-run | `ran-12-33751` | trapped read of an uninitialized frame slot (slot 1 (task 0)) |
| `33-trapped-read-of-an-uninitialized-frame-slot-slot-n.nvr` | append-run | `ran-12-8732` | trapped read of an uninitialized frame slot (slot 2) |
| `34-trapped-step-limit-exceeded-n-steps-item-n-of-a-parallel-map.nvr` | append-run | `ran-12-17284` | trapped step limit exceeded (100000 steps (item 0 of a parallel map)) |
| `35-trapped-step-limit-exceeded-n-steps-task-n.nvr` | append-run | `ran-12-20468` | trapped step limit exceeded (4000 steps (task 0)) |
| `36-trapped-step-limit-exceeded-n-steps.nvr` | none | `ran-15-15970` | trapped step limit exceeded (4000 steps) |
| `37-completed-record-descriptors.nvr` | none | `tests/backend/record-descriptors.nvra` | completed; an image of NVR 1.18 (it needs 1.17) whose RECD section describes a slot run, fields, an optional field, an optional field whose record words are listed out of order and a record with such a component |
