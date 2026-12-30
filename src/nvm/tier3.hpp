#pragma once

#include "jit/jit.hpp"
#include "kernels/kernel_table.hpp"
#include "kernels/neura_hash.h"
#include "lift/lowered_block.hpp"
#include "nvr/image.hpp"
#include "task_receipt.hpp"
#include "tier2.hpp"

#include <algorithm>
#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace neura::nvm { class CompileObserver; }
namespace neura::jit::native { struct Code; }

namespace neura::nvm::tier3 {

// Tier 3 of the executor (docs/runtime/NVM.md, "Execution tiers"): a native
// program is one function program (tier2::Region with `program` set) turned
// into SSA form, with the frame written lazily. A frame slot's value lives in
// an SSA value; the frame itself is written only where something can observe
// it: before a helper, before a call, at every ending, and when the code
// deoptimizes. The IR interpreter (tier3_interp.cpp) runs this IR with the
// semantics native code has: it is the reference for every later pass and
// for the code generator.
//
// - Frame states. Every operation that can deoptimize, and every helper and
//   call, names a FrameState: for the physical frame and each inlined frame,
//   the value of every slot and initialized flag, and the block tier 1 runs
//   next. A check's state is the state at the entry of its image block (tier
//   1 re-runs the block, so the check's failure is the reference's trap); a
//   helper's and a call's is the state after the block's commit.
// - Counters. `C` counts the blocks completed since the dispatcher entered
//   the native activation chain; `K` the steps inline kernels (Sqrt)
//   charged. C is an SSA value; K is one in a function with inline kernels
//   (Function::inline_kernels) and otherwise stays what the context holds.
//   Both are flushed to the run's steps where reference code can read them.
// - Budget. `Budget(P)` deoptimizes when C + K + P exceeds the steps left
//   before the step limit, or C + P the caller's allowance; P is the longest
//   run of completed blocks and kernel charges to the next Budget or ending.
//   The context's room is for C with the context's K taken off: a Budget
//   compares C + P (no inline kernels) or C + (K - context.K) + P with it.
// - Passes (tier3_passes.cpp, run on the built IR by `optimize`): constant
//   folding, copy propagation, value numbering, range analysis, check
//   elimination, loop-invariant code motion with guarded loop entries, dead
//   code removal, and the lengths of the Budgets. Each keeps every
//   observable of the IR interpreter's run: the exits taken, the frames at
//   every ending, the steps, and the traps. What they make that the builder
//   does not (every form is the IR interpreter's, and tier3_interp.cpp
//   defines it):
//   - A Lift of Add or Subtract whose check was proven away is AddWrapping or
//     SubtractWrapping. A Lift of Multiply, Negate, Divide, Remainder,
//     ShiftLeft, ShiftRight, Index or ConvertInteger whose check was proven
//     away has no Checked flag and no state; it computes the result of
//     lift::evaluate, and the proof is that evaluate reports no failure for
//     its operands. A division of that kind runs only where the proof holds
//     (the passes never move it), so a code generator may use the hardware
//     division.
//   - A Const may have a float type: a folded float operation.
//   - A value a Mask of which was dropped may be wider than the Mask's type
//     (its interval fits the narrower width).
//   - A preheader (Block::preheader) holds phis, hoisted pure ops, hoisted
//     Checked Lifts, Guards, and a Jump to the loop head. A hoisted Checked
//     Lift and a Guard name a state that is the head's entry state with the
//     head's phis replaced by their preheader operands: the failing check
//     deoptimizes to the loop head with the step count of the preheader.
//   - A Guard's operand is a comparison Lift (i1) in the preheader.

inline constexpr std::uint32_t none = nvr::absent;

// `bits` with a NaN of the binary32 (`width` 32: the low 32 bits) or binary64
// format replaced by that format's canonical quiet NaN (Canon).
inline std::uint64_t canonical_nan(std::uint64_t bits, unsigned width) {
    if (width == 32) {
        const auto low = bits & 0xFFFFFFFFULL;
        return (low & 0x7F800000ULL) == 0x7F800000ULL && (low & 0x007FFFFFULL) != 0 ? 0x7FC00000ULL : bits;
    }
    return (bits & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL && (bits & 0x000FFFFFFFFFFFFFULL) != 0
               ? 0x7FF8000000000000ULL
               : bits;
}

enum class Type : std::uint8_t { Int, F32, F64, Ref, Ptr, None };

struct ValueType {
    Type type = Type::None;
    // 1..64 for Int, 64 for Ref, 32 and 64 for floats, 0 for Ptr and None.
    std::uint8_t width = 0;
    bool operator==(const ValueType&) const = default;
};

enum class Op : std::uint8_t {
    // Pure values.
    Const,         // imm = bits
    RunConst,      // imm = image constant index (a text or bytes handle the run assigned); type.width masks it
    EntryLoad,     // imm = slot: the slot's value in the frame when the activation starts
    EntryFlag,     // imm = slot: its initialized flag then
    EntryCounter,  // imm = 0: C, 1: K, as the context holds them (at an entry, and after a native call)
    Phi,           // extras: one operand per predecessor, in predecessor order
    Lift,          // `lifted` on operands[0], operands[1]; Checked: deoptimizes (Checks) when its check fails
    Mask,          // operands[0] & mask(imm)
    Gather,        // extras: `imm` pairs (value, bit); lane i is bit `bit` of `value`
    CounterAdd,    // operands[0] + imm
    // Checks: no effect; each names a frame state to deoptimize to.
    Budget,        // operands[0] = C, operands[1] = K (none without inline kernels), imm = P
    SwitchCheck,   // deoptimizes (Selectors) when operands[0] >= imm
    // Deoptimizes (Guards) when operands[0] & 1 is 0, to the frame state `state`. A Guard stands in a
    // loop's preheader and asserts a fact the loop's eliminated checks rest on: the loop head's entry
    // state (the head's own state with each of its phis replaced by what the preheader gives it) is
    // its state, so tier 1 re-runs the loop from its head, where it traps exactly as the reference
    // does when the fact does not hold. An operation whose check a guard replaced names it in
    // `guard`, and the guard dominates the operation (V10).
    Guard,
    // Effects.
    StateCall,     // an inline state or task operation of exits[aux] on the extras (Fault: StateTraps), or, with
                   // CheckReference, a reference check of operands[0] against type imm (Fault: References)
                   // Take's only extra is the receiving slot's type index.
    WriteBack,     // writes the physical frame from the state: its slots, flags and block
    Helper,        // exits[aux] on the extras under R3: operands[0] = C (the block's step is in it), operands[1] = K.
                   // A Host exit (behind its HostReady) is the request served in place: the value is 1 when it
                   // succeeded, and ResultWord 1 of it is the answer, ResultWord 2 the error (the other is 0)
    Call,          // function imm through exits[aux] on the extras; operands[0] = C (the call block's step in it),
                   // operands[1] = K
    Return,        // operands[0] = C before the return block's step, operands[1] = the value (none: void),
                   // operands[2] = K; the extras are the words after the first of a function with several
                   // result words (NVR 1.7), at most Context::max_result_words - 1
    // Terminators.
    Jump,
    Branch,        // operands[0] & 1: succs[0] when set, else succs[1]
    Switch,        // succs[operands[0]]
    Dispatch,      // dispatch_tables[imm] on operands[0]: succs[exit]
    Leave,         // the activation ends at image block imm; operands[0] = C, operands[1] = K
    Deopt,         // tier 1 runs the state's block; operands[0] = C

    // Heap access through the published layout (heap.hpp), the inline form
    // of the state operations (docs/runtime/NVM.md, "Execution tiers"). An
    // entry is a Ptr: the address of its header. The checks deoptimize to
    // their state (reason References with flag ReferenceCheck, else
    // StateTraps); tier 1 re-runs the block and traps there as the
    // reference does.
    CheckNotNil,      // deoptimizes when the handle operands[0] is 0
    Lookup,           // Ptr: the entry of handle operands[0]; deoptimizes when there is none. imm bit 0: nil gives a
                      // null Ptr instead
    CheckKind,        // deoptimizes unless entry operands[0] passes type_tests[imm]; a null entry passes
    CheckInit,        // deoptimizes unless field imm of object entry operands[0] is initialized
    CheckIndex,       // deoptimizes unless operands[0] < operands[1] (unsigned)
    CheckGlobalInit,  // deoptimizes unless global imm is initialized
    // Heap reads: no effect; each reads words a heap write, a Widen, a
    // helper or a call may change (the passes keep them after those).
    TestKind,         // 1 when entry operands[0] is not null and passes type_tests[imm], else 0
    LoadTag,          // the type word (u32 at 4) of entry operands[0]
    LoadField,        // field imm of object entry operands[0]; aux: the entry's initialized-word count when every
                      // layout it can have shares it, else none (the count word decides)
    LoadLength,       // the count word (u64 at 8)
    LoadData,         // Ptr: the element data pointer (at 16)
    LoadStorage,      // the storage width byte (at 3)
    LoadElement,      // element operands[1] of data operands[0], stored at width operands[2]; imm: the declared width
    LoadVersion,      // a list's version (u64 at 32)
    LoadGlobal,       // global imm
    Select,           // extras[operands[0]] (operands[0] is below count)
    // Heap writes: effects.
    StoreField,       // field imm of object entry operands[0] = operands[1], and its initialized bit; aux as LoadField
    StoreElement,     // element operands[1] of data operands[0] at width operands[2] = operands[3]; imm: declared
                      // width. The value fits the declared width.
    StoreGlobal,      // global imm = operands[0], initialized
    Widen,            // element operands[1] of the array or list with handle operands[0] = operands[2] through
                      // Heap::set_element, which widens the storage first when the value does not fit it
    // Allocation and append with a fast path (design 6.7, 6.8): what the
    // helper exits[aux] would do, done inline when the heap's state shows
    // the reference would neither collect, nor trap, nor move the collection
    // threshold, nor take a new page or chunk; otherwise the helper itself
    // under R3 (Helper), after writing back the frame of `state` (the state
    // after the block's commit). operands[0] = C with the block's step.
    AllocObject,      // a new object of exits[aux] (layout: the exit's immediate; imm: its field count). With extras,
                      // the values of all its fields, which are scalars, it starts out with them
    Append,           // the list entry operands[1] (checked) gets operands[2]; extras: the helper's arguments; imm:
                      // the list's declared element width in bytes. Without operands[2] it gets the aggregate
                      // element whose words are the arguments after the list, at most max_append_words
    // Floats (design 7). Canon: operands[0] with a NaN of the value's format
    // (F32 or F64) replaced by the format's canonical quiet NaN; no other
    // value changes. Sqrt: the square root of the binary64 operands[0]
    // rounded to nearest even, a NaN for a negative or NaN operand; with
    // Deferred, the NaN is the hardware's (the kernel neura.math.sqrt gives
    // Canon of it). Both pure, but for a Canon whose aux names an Unsettled
    // store: when the value that store wrote is a NaN, it writes the
    // canonical NaN over it. Nothing between the two can tell (rule V9).
    Canon,
    Sqrt,
    // Word `imm` (above 0) of the result of the Call operands[0], which follows it in its block: the callee's
    // Return left it in Context::result_words, and nothing else runs between the two (a PureKernel likewise
    // leaves its outcome's value, 1, and error offset, 2, there). The value of a call's
    // first word is the Call itself. Of a Helper of a Host exit: its answer (1) or its error (2), likewise.
    ResultWord,
    // Inline text equality: compares two checked EntryKind::Text entries (operands[0], operands[1]), returning 0/1.
    TextEqual,
    // Inline pure text kernel with variable step cost (1 + len/64): operands[0] = C, operands[1] = checked Text entry,
    // operands[2] = K_next; imm = TextKernelKind; aux = remaining block budget P from compute_budgets.
    TextKernel,
    // A call of kernel `imm` of the kernel table, one that detail::pure_kernel
    // (tier3_kernels.hpp) admits: operands[0] = C, operands[2] = K with the
    // kernel's step charge added; extras: for each argument a text's checked
    // entry and its length, or a scalar's bits; aux as TextKernel's. Its value
    // is the kernel's scalar. It deoptimizes before the call when the steps do
    // not fit the room, and after it when the kernel's status is a trap, which
    // tier 1 then raises: nothing has been charged or written by then. Of a
    // kernel with an outcome (detail::kernel_outcome) the value is the status,
    // and ResultWord 1 and 2 of it are the kernel's value and error offset.
    PureKernel,
    // Fast-path allocating helper (same slow-path contract as AllocObject): operands[0] = C, extras = helper arguments,
    // aux = exit index, imm = packed FastOpKind + type metadata.
    FastOp,
    // A counted loop that runs its turns against a bound in place of a Budget
    // (tier3_chunk.cpp, docs/runtime/NVM.md "Steps and checks"). The loop's
    // head H compares its counter i with a bound b (a phi) and goes on while
    // i < b; otherwise to a block X that holds the loop's Budget, the loop's
    // own test of i against n, and a LoopBound, which gives the bound for the
    // turns that follow.
    //
    // LoopBound: operands[0] = C, operands[1] = K (as its block's Budget,
    // which precedes it and has passed), operands[2] = i, operands[3] = n;
    // lifted.width and lifted.is_signed are those of the loop's test. With
    // room - (C + (K - context.K) + imm) blocks left over by the Budget and
    // a turn of at most 2^aux blocks, m = 1 + (left >> aux) turns fit; the
    // value is i + min((n - i) mod 2^width, m), in `width` bits. It checks
    // nothing and changes nothing. imm and aux are compute_budgets's.
    LoopBound,
    // The first instruction of the block H goes to while i < b: a Budget of
    // operands[0] = C, operands[1] = K and imm = P that cannot fail, since
    // the LoopBound counted the turn it starts. It ends the run that reaches
    // it, as a Budget does. Native code has nothing for it; the interpreter
    // of the IR checks it and reports a failure as a fault of the compiler.
    BudgetHeld,
    // 1 when this run serves requests of import `imm` in place
    // (Context::host_ready), else 0. Pure: it does not change during a run.
    // The code of a host exit starts with a Branch on it, before anything of
    // its block commits, and its 0 side is the Deopt a host exit always was.
    HostReady,
    // The heap cells of an inlined frame (Variant::Tasks), as push_frame and
    // a return account for them. FrameEnter stands in the call block before
    // its commit: it deoptimizes to the block's entry when `imm` cells do not
    // fit below the collection threshold (tier 1 then makes the push, with its
    // collection or its trap), else it adds them to the live cells and the
    // peak. The builder puts one before every call; the inliner marks those
    // of the calls it inlines (Charged) and drops the others, whose push
    // accounts for itself. FrameLeave takes `imm` cells off again, at an
    // inlined return.
    FrameEnter,
    FrameLeave,
    // The turns of a loop that copies bytes of a text to the end of a list,
    // done at once (docs/runtime/NVM.md, "Copy loops"). It stands in the
    // loop's head after its Budget. operands[0] = C, operands[1] = K (none
    // without inline kernels), operands[2] = the loop's index i, operands[3]
    // = its end; extras: the checked list entry and the checked text (or
    // bytes) entry; imm: run_spec; aux = P, as a Budget's. The value is the
    // index after the turns it made: either every whole turn from i to the
    // end or, when one of its conditions does not hold (they are those under
    // which no turn could collect, trap or reach a limit), none, and the
    // loop's own code makes them. It is no safepoint and commits nothing:
    // it leaves the frame at a later arrival at the same head. A
    // RunCounter follows it at once.
    // The text may be a RunConst instead of an entry (passes,
    // spell_literals): the run is then of a short text constant, whose bytes
    // Function::literals holds, one byte a turn, and its end the constant's
    // length. It makes all turns, and only from index 0.
    TextRun,
    // C after the TextRun operands[1] of index operands[2]: operands[0] plus
    // the charge of its turns. imm as the TextRun's.
    RunCounter,
    // The byte a turn's read of element i + k left in its slot after the
    // TextRun operands[0] of index operands[1] over the text entry
    // operands[2]; operands[3], the slot's value before, when no turn was
    // made. imm: byte_spec. Pure (a text's bytes never change).
    RunByte,
};

// TextRun and RunCounter: the blocks (Variant::Tasks: and polls) of a turn,
// below 2^31, the bytes it appends, 1 to 8, and the length from which the
// reference appends the bytes after the first turn's others in one
// append-run (0: it never does; otherwise a multiple of the group, and at
// least two turns).
constexpr std::uint64_t run_spec(std::uint32_t charge, std::uint32_t group, std::uint32_t batch) {
    return charge | (std::uint64_t{group} << 32) | (std::uint64_t{batch} << 40);
}
constexpr std::uint64_t run_charge(std::uint64_t spec) { return spec & 0xFFFFFFFFU; }
constexpr std::uint64_t run_group(std::uint64_t spec) { return (spec >> 32) & 0xFFU; }
constexpr std::uint64_t run_batch(std::uint64_t spec) { return spec >> 40; }
// How many of the n bytes of a run the reference appends one at a time,
// before its append-run: they decide how the list grows.
constexpr std::uint64_t run_singles(std::uint64_t spec, std::uint64_t n) {
    return run_batch(spec) != 0 && n >= run_batch(spec) ? run_group(spec) - 1 : n;
}
// The longest text constant a TextRun appends without reading its entry: four
// stores of machine code.
constexpr std::uint64_t literal_bytes = 32;
// RunByte: the byte's place in its turn, the bytes of a turn, and the length
// from which the reference makes the turns as one append-run, which reads the
// first turn's bytes only (0: it never does).
constexpr std::uint64_t byte_spec(std::uint32_t place, std::uint32_t group, std::uint32_t batch) {
    return place | (std::uint64_t{group} << 8) | (std::uint64_t{batch} << 16);
}
constexpr std::uint64_t byte_place(std::uint64_t spec) { return spec & 0xFFU; }
constexpr std::uint64_t byte_group(std::uint64_t spec) { return (spec >> 8) & 0xFFU; }
constexpr std::uint64_t byte_batch(std::uint64_t spec) { return spec >> 16; }

// The most texts a ConcatText joins as a fast op, and so in machine code.
inline constexpr std::uint32_t max_fast_concat = 16;

enum class FastOpKind : std::uint8_t {
    TextSlice = 1,
    IntText = 2,
    ConcatText = 3,
    AllocCollection = 4,
    ConstructText = 5,
    TextFromUtf8 = 6,
    // The removal of a list's last element: operands[1] is the checked list
    // entry, the extras are the list and the index, the packed extra is the
    // words of an element. Its value stands for nothing. Any other index, a
    // list in a storage region, and what the variant must record go to the
    // helper, which may move elements.
    RemoveLast = 7,
    // A kernel that text_kernel_spec accepts. The extra is the index of its
    // KERN entry and, from bit 8, the type of its byte lists. It charges the
    // kernel's steps, so C and K are in the context before it is tried.
    KernelText = 8,
};
constexpr bool charges_steps(std::uint64_t spec) {
    return (spec & 0xFFU) == static_cast<std::uint64_t>(FastOpKind::KernelText);
}
constexpr bool removes_last(std::uint64_t spec) {
    return (spec & 0xFFU) == static_cast<std::uint64_t>(FastOpKind::RemoveLast);
}
constexpr std::uint64_t removed_words(std::uint64_t spec) { return spec >> 40; }

// Whether machine code tries Context::HeapFunctions::region_op for a state
// operation before its helper.
inline constexpr bool is_fast_region_operation(nvr::StateOp operation) {
    return operation == nvr::StateOp::EnterRegion || operation == nvr::StateOp::ReleaseRegion ||
           operation == nvr::StateOp::RegionObject || operation == nvr::StateOp::RegionCollection;
}

// The most words of elements a list or array is made with by AllocCollection.
// More go through the reference operation.
inline constexpr std::size_t max_fast_elements = 32;

enum class TextKernelKind : std::uint8_t {
    SpacePrefix = 0,
    SpaceSuffix = 1,
    BlankPrefix = 2,
    BlankSuffix = 3,
    HashString = 4,
};

enum Flag : std::uint16_t {
    Checked = 1,         // may deoptimize
    Effect = 2,          // changes state outside the SSA values
    CheckReference = 4,  // StateCall: the reference check
    ReferenceCheck = 8,  // a heap check made for a CheckRef (deoptimization reason References)
    // A Lift of FloatAdd, FloatSubtract, FloatMultiply or FloatDivide (binary32
    // or binary64), or a Sqrt, whose NaN result is the hardware's rather than
    // the canonical NaN: NaN exactly where the reference's is, and equal to
    // it elsewhere (tier3_float.cpp places the Canons that make every
    // observed bit the reference's).
    Deferred = 16,
    BoundsProven = 32,   // Element access whose bounds were proved without a guard.
    RefWrite = 64,       // Heap write/append whose target field or element can hold a reference.
    Charged = 128,       // FrameEnter: its call is inlined, so the op stands for the push.
    Unsettled = 256,     // StoreField, StoreElement: writes a deferred float as it is; a Canon further on names it.
    // A checked Lift that a test keeps beside the operation whose check the range analysis removed. It has
    // no other purpose than to fail: the process ends then (NEURA_TIER3_TEST_KEEP_CHECKS, test builds only).
    Kept = 512,
};

struct Inst {
    Op op = Op::Const;
    ValueType type;
    std::uint32_t operands[4] = {none, none, none, none};
    // The variable-length operands of Phi, Gather, StateCall, Helper and Call:
    // Function::extras[extra, extra + count).
    std::uint32_t extra = 0;
    std::uint32_t count = 0;
    std::uint64_t imm = 0;
    // The index of the exit in Function::exits (StateCall, Helper, Call).
    std::uint32_t aux = none;
    lift::Instruction lifted;
    std::uint32_t state = none;
    // For an op whose check a guard replaced: the Guard that covers it. An
    // element access with an intact check names its CheckIndex here, and one
    // with BoundsProven the LoadLength its proof is about, until the passes
    // that move reads have run. Each dominates the op (verifier rule V10). A NotEqual
    // comparison that exits an induction loop and whose true edge the
    // analysis reads as "the variable is below the bound" names the Guard
    // that asserts the variable starts at or below it, and its `imm` says
    // which: bit 0 is the operand holding the variable, bit 1 set when it
    // counts down, bit 2 set when the order is signed.
    std::uint32_t guard = none;
    // The image block whose execution the op belongs to, its function, and
    // the position of the program op it came from (program order).
    std::uint32_t origin_block = none;
    std::uint32_t origin_function = none;
    std::uint32_t origin_seq = 0;
    std::uint16_t flags = 0;
};

struct Block {
    std::vector<std::uint32_t> insts;
    std::vector<std::uint32_t> preds;
    std::vector<std::uint32_t> succs;
    std::uint32_t loop_depth = 0;
    bool cold = false;
    // The image block whose code this is, and its function.
    std::uint32_t origin_block = none;
    std::uint32_t origin_function = none;
    // The first IR block of an image block's execution (its label): the end
    // of one execution of an image block and the start of the next.
    bool image_start = false;
    // For the block an entry starts at: the index of the program entry.
    std::uint32_t entry = none;
    // A preheader the passes made: a block with one successor, the loop head,
    // that every entry into the loop passes through.
    bool preheader = false;
};

struct StateSlot {
    enum class Kind : std::uint8_t {
        // The frame already holds the value (an inlined frame: zero).
        Unchanged,
        Value,
        Const,
        // A scalar that the reference continuation cannot read before replacing.
        // Its physical value word keeps what it held; recovery clears one that
        // was not initialized before.
        Dead,
    };
    Kind kind = Kind::Unchanged;
    // The SSA value (Value), or the bits (Const).
    std::uint64_t value = 0;
    bool operator==(const StateSlot&) const = default;
};

struct StateFlag {
    enum class Kind : std::uint8_t { Unchanged, One, Value };
    Kind kind = Kind::Unchanged;
    std::uint32_t value = 0;
    bool operator==(const StateFlag&) const = default;
};

// What tier 1 needs at one point to go on as if it had run every block
// itself. A chain of states, innermost first through `caller`, describes the
// frames from the innermost to the physical frame (the frame on the stack
// when the activation started); only the innermost carries the counters.
struct FrameState {
    std::uint32_t function = none;
    // The block tier 1 runs next in this frame (every frame but the
    // innermost: its call block).
    std::uint32_t block = none;
    // The index in Function::programs of the function's program: the
    // `called_from` of the frame this level's callee pushes.
    std::uint32_t program = 0;
    // Inlined frames: where the caller receives the result.
    std::uint32_t return_slot = none;
    std::uint32_t return_block = 0;
    std::vector<StateSlot> slots;
    std::vector<StateFlag> flags;
    std::uint32_t caller = none;
    // SSA values of C and K (K: none while no inline kernel runs).
    std::uint32_t blocks = none;
    std::uint32_t kernel_steps = none;
    // A speculative heap preflight can fail even when the original loop
    // succeeds. Its state names the original loop header for back-off.
    bool loop_preflight = false;
    // The preflight compares the loop's inputs (guard_value_ranges, and the
    // limit of a product in guard_heap_bounds). It is backed off by itself:
    // the loop keeps its other preflights.
    bool input_preflight = false;
    // A guard of the value a loop's variable starts with. It is no heap
    // preflight, and is backed off by itself as well.
    bool start_guard = false;
    // A rarely taken call in an inlined callee resumes here before
    // committing. Repeated hits retire the speculation for this run.
    bool outlined_call = false;
    // The same for an exit at a target that a dispatch has not seen. Where it
    // is known there, the SSA value of its tag, and the dispatch table of
    // `program`: the runtime records the tag, so the code built next knows
    // the target.
    bool outlined_target = false;
    std::uint32_t tag = none;
    std::uint32_t table = none;
    // The slots whose word or flag recovery writes (state_writes), in
    // ascending order: the only ones a write-back or a deoptimization visits,
    // so that it does not walk a large frame's unchanged slots. Filled by
    // list_state_writes once the IR is final (place_canons runs it last);
    // until then `writes_listed` is false and recovery visits every slot.
    std::vector<std::uint32_t> writes;
    bool writes_listed = false;
};

// Whether recovery writes slot `index` of `state`: its word (a Value or a
// Const; Unchanged and Dead leave it) or its flag (anything but Unchanged).
inline bool state_writes(const FrameState& state, std::size_t index) {
    const auto slot = state.slots[index].kind;
    return slot == StateSlot::Kind::Value || slot == StateSlot::Kind::Const ||
           state.flags[index].kind != StateFlag::Kind::Unchanged;
}

struct LoopSite {
    std::uint32_t function;
    std::uint32_t block;
    // Which of the loop's preflights: FrameState::input_preflight.
    bool inputs = false;
    // Or its guards of start values: FrameState::start_guard.
    bool starts = false;
    auto operator<=>(const LoopSite&) const = default;
};
// Stands for every loop and every kind of preflight.
inline constexpr LoopSite every_loop{0xFFFFFFFFU, 0xFFFFFFFFU};

// The kind and type an entry must have: the static type of a reference
// (typed_entry's check, machine.cpp), or for a class test the layouts that
// derive from a class.
struct TypeTest {
    // The EntryKind byte (heap.hpp) the entry has.
    std::uint8_t kind = 0;
    // Text and bytes: the kind alone.
    bool any_type = false;
    // Objects: the layouts accepted; arrays and lists: the type indices
    // (every index the same canonical type as the static type). Ascending.
    std::vector<std::uint32_t> types;
    // Objects: the initialized-word count (ceil(fields / 64)) every accepted
    // layout has, or none when they differ.
    std::uint32_t words = 0xffffffffU;
    bool operator==(const TypeTest&) const = default;
};

struct Entry {
    // The image block and the index of the program entry (Region::entries).
    std::uint32_t block = 0;
    // The IR block holding the entry's loads, with one edge to its target.
    std::uint32_t ir_block = 0;
};

// The variants of a native program; a cache holds at most one native program
// per program version and variant. Standard inlines; Profile (--profile)
// and Checkable (NEURA_TIER_CHECK=1) do not, so that every frame is the
// reference's at every call and return. Journal keeps its own cache entry:
// a standard program could overwrite a reference without logging it. Tasks
// is for a run with a scheduler (docs/runtime/NVM.md, "Tier 3 with tasks"):
// its counter C also counts polls, and it accounts for the frames' cells.
enum class Variant : std::uint8_t {
    Standard, Profile, Checkable, SparseFrames, Journal, Concurrent, ConcurrentSparse, Tasks
};
inline constexpr unsigned variant_count = 8;

constexpr bool task_variant(Variant variant) { return variant == Variant::Tasks; }

// The counter of the Tasks variant: the blocks in the low `step_bits` bits
// and the polls they made above. The two counts of one activation chain are
// added, compared and stored as one word: a block that polls adds step + poll.
//
// A chain counts at most `chain_steps` blocks before a Budget ends it, so the
// steps never carry into the polls. A room is one more step than may come,
// and the polls that may come. The difference d = C + P - room then borrows
// from the polls when the steps are within the room, which sets d's `guard`
// bit, and is negative when the polls are too. That needs
// C + (K - context.K) + P < guard, which `chain_steps`, `run_steps` (the most
// steps of a P) and `kernel_steps` (the most a TextKernel charges) keep.
namespace packed {
inline constexpr unsigned step_bits = 20;
inline constexpr std::uint64_t poll = std::uint64_t{1} << step_bits;
inline constexpr std::uint64_t step_mask = poll - 1;
inline constexpr std::uint64_t guard = poll >> 1;
inline constexpr std::uint64_t chain_steps = guard >> 1;
inline constexpr std::uint64_t kernel_steps = guard >> 3;
inline constexpr std::uint64_t run_steps = guard >> 3;
// The most polls of a P (an immediate of the machine code holds P), and of
// the room of a task that no poll can stop.
inline constexpr std::uint64_t run_polls = std::uint64_t{1} << 10;
inline constexpr std::uint64_t unbounded_polls = std::uint64_t{1} << 40;
constexpr std::uint64_t steps(std::uint64_t counter) { return counter & step_mask; }
constexpr std::uint64_t polls(std::uint64_t counter) { return counter >> step_bits; }
constexpr std::uint64_t room(std::uint64_t steps, std::uint64_t polls) { return steps + 1 + (polls << step_bits); }
constexpr bool fits(std::uint64_t used, std::uint64_t room) {
    const auto difference = used - room;
    return (difference >> 63) != 0 && (difference & guard) != 0;
}
// The larger of each count.
constexpr std::uint64_t larger(std::uint64_t a, std::uint64_t b) {
    const auto s = steps(a) > steps(b) ? steps(a) : steps(b);
    const auto p = polls(a) > polls(b) ? polls(a) : polls(b);
    return s + (p << step_bits);
}
// The counts of a run of blocks: `first`, then `rest`. More steps than the
// field holds stay at its end, which no budget accepts (run_steps).
constexpr std::uint64_t run(std::uint64_t first, std::uint64_t rest) {
    const auto s = steps(first) + steps(rest);
    return (s < step_mask ? s : step_mask) + ((polls(first) + polls(rest)) << step_bits);
}
static_assert(chain_steps + kernel_steps + 2 * run_steps < guard);
} // namespace packed

constexpr bool concurrent_variant(Variant variant) {
    return variant == Variant::Concurrent || variant == Variant::ConcurrentSparse;
}

constexpr bool sparse_frames(Variant variant) {
    return variant == Variant::SparseFrames || variant == Variant::ConcurrentSparse;
}

constexpr bool standard_variant(Variant variant) {
    return variant == Variant::Standard || variant == Variant::SparseFrames;
}

// Concurrent field stores dirty their entry. Raw sequence stores have
// only a data pointer, so they invalidate every copied sequence row.
// Widen uses the typed helper and globals are rescanned at every cut.
constexpr bool inline_overwrites(Variant variant) {
    return standard_variant(variant) || concurrent_variant(variant) || task_variant(variant);
}

// The words of an aggregate element that Op::Append writes itself.
inline constexpr std::size_t max_append_words = 8;

// The most words of an element that Op::FastOp removes itself.
inline constexpr std::size_t max_remove_words = 1024;

// Whether an element of the list type `list` can hold a reference (RefWrite).
inline bool appends_reference(const nvr::Image& image, std::uint32_t list) {
    const auto reference = [&](std::uint32_t type) { return nvr::is_reference(image.types[type].kind); };
    const auto* components = nvr::collection_components(image, list);
    return components != nullptr ? std::any_of(components->begin(), components->end(), reference)
                                 : reference(image.types[list].reference);
}

// A fresh object and the new last element of a list have no old edge to log.
// This does not authorize inline stores into existing fields or elements.
constexpr bool inline_insertions(Variant variant) {
    return standard_variant(variant) || variant == Variant::Journal || concurrent_variant(variant) || task_variant(variant);
}

// Journal does not observe frame traffic. Callees must use the caller's
// variant, including nested clones, so stores keep the caller's policy.
constexpr bool fast_calls(Variant variant) {
    return standard_variant(variant) || variant == Variant::Journal || concurrent_variant(variant) || task_variant(variant);
}

#ifdef NEURA_TEST_FRAME_HOOKS
// The checker can ask generated code to deoptimize at sampled checkpoints.
std::optional<std::uint64_t> frame_replay_seed();
// NEURA_TIER3_TEST_KEEP_CHECKS: "1" keeps every check of arithmetic that the
// range analysis removes, as a Lift marked Kept. "unproved" also removes, and
// keeps, those of sums, differences and products it cannot prove: a run in
// which one fails has to end, which shows that a wrong proof is seen.
// Value numbering merges an operation without its check into its own copy
// where both have one opcode, so such a build does not run the unchecked form
// of every operation: it does not replace the plain runs. The bounds checks
// of lists go without a copy.
enum class KeepChecks : std::uint8_t { Off, Proved, Unproved };
KeepChecks keep_checks();

// NEURA_TIER3_TEST_POISON_REQUESTS: how many slots the runs of this process
// have overwritten around host requests (State::tier3_poison_request).
std::atomic<std::uint64_t>& poisoned_slots();

// When it is not 0, the runs of this process assign only handles past this one
// from their first native entry on: a test reaches the end of the heap's flat
// table with few entries. And how many tables such runs have extended.
std::atomic<std::uint64_t>& handles_from();
std::atomic<std::uint64_t>& extended_tables();
#endif

struct Function {
    std::vector<Inst> insts;
    std::vector<Block> blocks;
    std::vector<FrameState> states;
    std::vector<std::uint32_t> extras;
    std::vector<Entry> entries;
    std::vector<const nvr::Exit*> exits;
    // Those of them that no region has: the allocation of a direct kernel
    // call's outcome (AllocObject with its fields as arguments).
    std::vector<std::shared_ptr<const nvr::Exit>> own_exits;
    std::vector<tier2::Region::DispatchTable> dispatch_tables;
    // The tests of CheckKind and TestKind.
    std::vector<TypeTest> type_tests;
    // For each dispatch table: the index in `programs` of the program it
    // came from, and its index in that program's dispatch_tables (the
    // speculation record of its Dispatch op).
    std::vector<std::pair<std::uint32_t, std::uint32_t>> dispatch_origins;
    // programs[0] is the function's own program.
    std::vector<const tier2::Region*> programs;
    const tier2::Region* region = nullptr;
    // The image function, its slot count, and the type of each slot.
    std::uint32_t function = none;
    std::uint32_t slot_count = 0;
    std::uint32_t parameter_count = 0;
    std::vector<ValueType> slot_types;
    bool uses_float = false;
    // NEURA_TIER3_VERIFY=1: after every inline allocation and append the
    // code asks the executor to check the heap's consistency.
    bool check_heap = false;
    // NEURA_TIER3_VERIFY=1 or =code: the code keeps the most live cells there
    // were and compares the peak it takes with them (Context::most_cells).
    bool check_peak = false;
    // Whether native code adds to the statistics-only counters in the
    // context (native calls, cell entries, inline calls and returns, fast
    // allocations and appends). Off when the cache records no statistics.
    bool count_native = true;
    // The counted loops get a bound in place of their head's Budget
    // (tier3_chunk.cpp): TierOptions::loop_bounds, set before the passes run.
    bool loop_bounds = false;
    // The deepest inlining: a native activation is entered only with room
    // for the frames it may materialize.
    std::uint32_t max_inline_depth = 0;
    // What the inliner did: calls inlined (at every level), and dispatch
    // sites given class tests from recorded tags.
    std::uint64_t inlined_calls = 0;
    std::uint64_t class_tested_dispatches = 0;
    // Helper and call edges lowered to precommit exits for inlining.
    std::uint64_t outlined_helper_exits = 0;
    // The bytes of the text constants that a TextRun appends without reading
    // their entries, by image constant index.
    std::map<std::uint32_t, std::string> literals;
    // The variant it is built for. Machine code with fast_calls
    // pushes and pops the frames of its calls itself where there is room;
    // the profile variant leaves them to the helpers, which add the steps
    // to the running function at every call and return (--profile).
    Variant variant = Variant::Standard;
    // The slot count of each function the program calls (not inlined): the
    // size of the frame a call pushes.
    std::map<std::uint32_t, std::uint32_t> call_frames;
    // The result words (1 or more) of each function the program calls (not
    // inlined): a Return writes that many slots of the caller's frame.
    std::map<std::uint32_t, std::uint32_t> call_results;
    // The widths (lanes, at most 64) of the parameters of each function the
    // program calls (not inlined): the widths an argument must fit for the
    // callee's entry (a call's enter helper checks them, and so does native
    // code that enters from the callee's cell).
    std::map<std::uint32_t, std::vector<std::uint8_t>> call_widths;
    // What the passes did, by kind (tier3_passes.cpp lists the names), for
    // the tests and for NEURA_TIER_DUMP.
    std::map<std::string, std::uint64_t> pass_counts;
    // Whether the function has inline kernels (a Sqrt): its K is an SSA
    // value, which Budget, Helper, Call, Return and Leave name and every
    // frame state holds. Without them K is not an SSA value at all, and the
    // context's K stays what the activation chain has charged.
    bool inline_kernels = false;
    // K is a value only for a kernel that a callee is expected to bring:
    // the function has none itself (expects_inline_kernel).
    bool kernel_steps_ahead = false;
    // Whether the function has an EnterRegion exit (NVR 1.7; from the image,
    // lifted or not, tier2::Region::enters_region): its frame may own storage
    // regions, which the return helper releases. In the Tasks variant also a
    // function with a scope-enter exit: the helper refuses a return with a
    // scope open.
    bool enters_region = false;
    // Whether a Return of the function may find one of these open
    // (tier2::returns_in_region). When not, native code pops its frame in
    // place as it does any other.
    bool returns_open = false;
    // By SSA value, after place_canons (tier3_float.cpp): 32 or 64 for a
    // value whose bits a frame write canonicalizes in that format (a
    // Deferred result, or a value of only such results and canonical ones);
    // 0 for a value whose bits are the reference's. Empty before.
    std::vector<std::uint8_t> frame_canon;
    // By entry (after place_canons; empty before): the float slots (F32 or
    // F64) whose value at that entry must be no NaN but the canonical NaN of
    // the slot's format. The run enters only then: a frame write
    // canonicalizes a phi of a deferred value and of such an entry value.
    std::vector<std::vector<std::uint32_t>> clean_slots;
};

// Whether an operation charges the run steps besides those of its block, which
// no Budget before it covers: a helper that runs a kernel or an append run.
inline bool charges_own_steps(const Function& function, const Inst& in) {
    if (in.op == Op::FastOp) return charges_steps(in.imm);
    if (in.op != Op::Helper || in.aux >= function.exits.size()) return false;
    const auto& exit = *function.exits[in.aux];
    return exit.kind == nvr::ExitKind::State &&
           (exit.operation == nvr::StateOp::Kernel || exit.operation == nvr::StateOp::AppendRun);
}

struct Context;

// The IR instructions of the specialized graphs that wait for their machine
// code (Program::LazyEntry::candidate), over all programs of a cache. A graph
// that would pass the limit is dropped, and its entry keeps its generic code.
struct WaitingGraphs {
    explicit WaitingGraphs(std::uint64_t most) : limit(most) {}
    const std::uint64_t limit;
    std::atomic<std::uint64_t> held = 0;

    // What one graph holds, given back when it goes.
    class Share {
    public:
        Share() = default;
        Share(const Share&) = delete;
        Share& operator=(const Share&) = delete;
        ~Share() { release(); }
        // False when the graph does not fit.
        bool take(const std::shared_ptr<WaitingGraphs>& graphs, std::uint64_t instructions) {
            release();
            if (!graphs) return false;
            const auto before = graphs->held.fetch_add(instructions, std::memory_order_relaxed);
            if (before + instructions > graphs->limit) {
                graphs->held.fetch_sub(instructions, std::memory_order_relaxed);
                return false;
            }
            graphs_ = graphs;
            instructions_ = instructions;
            return true;
        }
        void release() {
            if (graphs_) graphs_->held.fetch_sub(instructions_, std::memory_order_relaxed);
            graphs_.reset();
        }

    private:
        std::shared_ptr<WaitingGraphs> graphs_;
        std::uint64_t instructions_ = 0;
    };
};

// Tests: every function entry from now on is refused. Size: as if the graph
// were too large to count its polls, so that one graph, optimized with the
// program, serves every entry. Code: as if the generator had refused the
// entry's own graph when a run enters there; the graph with every entry
// serves it. Every: as if it had refused that as well; it gets no code.
// Throws: the build of the entry's own graph throws. EveryThrows: that graph
// is refused, and the build of the other throws.
enum class EntryFailure : std::uint8_t { None, Size, Code, Every, Throws, EveryThrows };
void set_function_entry_failure_for_testing(EntryFailure failure);

// Tests: from now on every build of this kind for a loop entry throws at its
// end; returns how many have thrown since the last call. Own: the graph
// specialized to one entry. Nest: the graphs of a nest's loops. Generic: the
// entry's code in the graph with every entry. Later: the code of a
// specialized graph that had waited. Refused is no throw: the generator
// refuses the entry's code in the graph with every entry, as it does code
// that is too large, and the refusals are counted as the others are.
enum class EntryBuild : std::uint8_t { None, Own, Nest, Generic, Later, Refused };
std::uint64_t throw_in_entry_builds_for_testing(EntryBuild kind);

// What making the code of an entry took (Program::entry): the size of the
// code, why none could be made, and what the passes did to the generic graph
// if that was made for it (the graph's own counts, else null).
struct EntryWork {
    std::uint64_t bytes = 0;
    std::string failure;
    const std::map<std::string, std::uint64_t>* pass_counts = nullptr;
    // The work on the program's start, where a refused entry asked for it.
    std::unique_ptr<EntryWork> start;
    // Whether the program's start was refused here, and with it the program.
    bool refused = false;
};

// A native program: the IR of one function program and, where tier 3 has a
// code generator (x86-64 Linux, src/jit/tier3_native.hpp), its machine code.
// Without code the IR interpreter runs the IR.
struct Program {
    Function ir;
    // The code of entry 0 and the stub that enters code, read-only and
    // executable; null without code. The stub alone where entry 0 has a graph
    // of its own.
    std::shared_ptr<jit::Program> machine;
    // Entry zero may have its own graph, with all interpreter resume roots
    // removed, and its own code. Both are made when a run first enters there
    // (entry): a function whose loops turned it native is often never called
    // again. In a cache that serves its second run or a later one they are
    // made with the program: a function of such an image is called again, and
    // the run that calls it should not wait. So are those of the code without
    // preflights (TierCache::checked_native). No arrivals are counted first, so that a function that is called
    // has its code with that call. Set once, under lazy_mutex, before
    // `start` says Made; read by others only after it does.
    mutable std::unique_ptr<Program> function_entry;
    // Shared: entry zero is served by this program, as every other entry is.
    // Waits: no run has entered there. Failed: its code could not be made,
    // and the program interpreter runs from there. That refuses the program
    // (TierCache::withdraw_native): most entries reach much the same blocks,
    // and each would be refused for the same reason. The first entry whose
    // code is refused has the start's made, which decides it.
    enum class Start : std::uint8_t { Shared, Waits, Made, Failed };
    mutable std::atomic<Start> start = Start::Shared;
    bool starts_apart() const { return start.load(std::memory_order_relaxed) != Start::Shared; }
    // The published code this program was built to replace, or null.
    const Program* replaces = nullptr;
    const Program& for_entry(std::uint32_t index) const {
        return index == 0 && start.load(std::memory_order_acquire) == Start::Made ? *function_entry : *this;
    }
    // With a graph of its own for entry zero, `ir` is the graph as it was
    // built and inlined, from which every entry's own graph is specialized.
    // What serves the entries without one, the optimized graph with every
    // entry (index for index those of `ir`), is made here, once, when one
    // needs its code: many programs run in their specialized code alone.
    // Without a graph of entry zero's own `ir` itself is optimized, and this
    // is the program.
    const Program& generic(const nvr::Image& image) const;
    // The offset in `machine` of each IR entry's code (Function::entries),
    // or jit::native::lazy for an entry whose code is made when a run first
    // enters there; and the offset of the stub a run calls to enter code.
    std::vector<std::uint32_t> entry_code;
    std::uint32_t trampoline = 0;
    // Whether to check the register allocation of code made later.
    bool verify = false;
    CompileObserver* compile_observer = nullptr;
    // The cache's: what the graphs that wait for their code may hold.
    std::shared_ptr<WaitingGraphs> waiting_graphs;
    // The cache's too: what its machine code may map.
    std::shared_ptr<jit::CodeRoom> code_room;
    // What the code that replaces this one may map where a dispatch of this
    // one leaves targets out: room that no other code takes from it.
    std::shared_ptr<jit::CodeRoom> replacement_room;
    // Whether the cache has counted it among such code. Under its mutex.
    mutable bool replaceable_noted = false;

    struct EntryCode {
        const Program* program;
        const std::uint8_t* address;
        std::uint32_t index;
        // Whether `program` is a specialization of the entry.
        bool osr = false;
        // The program and the entry of it that were asked for.
        const Program* owner = nullptr;
        std::uint32_t entry = 0;
    };
    // A lazy entry can have its own single-entry program. Its IR, address,
    // and local entry index always travel together. A null address means
    // code could not be made. `work` reports what was done here.
    EntryCode entry(const nvr::Image& image, std::uint32_t index, EntryWork& work) const;
    // The code an entry in a nest of loops gets when it is entered after the
    // nest's code has run for `nest_steps`, or null: the outermost loop's own
    // graph for its entry, and for the others a graph that ends at that
    // loop's head.
    const Program* leave_nest(const nvr::Image& image, std::uint32_t index, std::uint64_t& bytes) const;
    // Runs the code at `address` (an entry's) with `context` filled as
    // run_native_program fills it; the context's `outcome` says how it ended.
    // The chain ends at `stack_floor` (Context::stack_floor), which has to
    // be of the stack the caller runs on (util::stack_bounds::chain_floor).
    void enter(Context& context, const std::uint8_t* address, std::uint64_t stack_floor) const;

    // Makes the code of an entry's candidate, and publishes it when it is
    // estimated to cost less than the generic code; otherwise null.
    const Program* replace_entry(std::uint32_t index, std::uint64_t& bytes) const;
    // Takes a specialized entry with its loaded code into osr_programs.
    const Program* keep_osr(std::unique_ptr<Program> osr, std::uint32_t index, jit::native::Code& code) const;

    // The lazy entries' code and IR stay live with the parent, including when
    // callee settlement or loop preflight back-off replaces the parent.
    struct LazyEntry {
        std::atomic<const std::uint8_t*> address = nullptr;
        const Program* program = nullptr;
        // The single-entry graph of an entry whose generic code runs for
        // now (entry, below), under lazy_mutex, with that code's estimated
        // cost. While `waiting`, `ran` counts the blocks runs entered here
        // have done in the generic code. `replacement` is set at most once.
        std::unique_ptr<Program> candidate;
        WaitingGraphs::Share share;
        std::uint64_t generic_cost = 0;
        std::atomic<bool> waiting = false;
        std::atomic<std::uint64_t> ran = 0;
        std::atomic<const Program*> replacement = nullptr;
        // What leave_nest made for this entry, set at most once, and whether
        // a run has asked for it. At the entry of a nest's outermost loop,
        // under lazy_mutex: whether leave_nest has been here.
        std::atomic<const Program*> outward = nullptr;
        std::atomic<bool> outward_tried = false;
        bool outward_made = false;
        // At the entry of a nest's outermost loop: the steps run in code
        // entered at the nest's loops, and those of them run since the code
        // was last left for good.
        std::atomic<std::uint64_t> nest_ran = 0;
        std::atomic<std::uint64_t> nest_held = 0;
        // The arrivals counted while the entry had no code (wants_entry).
        std::atomic<std::uint64_t> arrivals = 0;
        // The run that arrived last, 0 before the first.
        std::atomic<std::uint64_t> last_run = 0;
    };
    // Counts blocks run in the generic code of a lazy entry.
    void count_lazy(std::uint32_t index, std::uint64_t blocks) const {
        auto* entries = generic_of ? generic_of->lazy_entries.get() : lazy_entries.get();
        if (!entries) return;
        auto& slot = entries[index];
        if (slot.waiting.load(std::memory_order_relaxed)) slot.ran.fetch_add(blocks, std::memory_order_relaxed);
    }
    // Whether the entry at `index` is to get the nest's other code
    // (leave_nest) when it is entered next.
    bool nest_due(std::uint32_t index) const {
        return in_nest(index) && !lazy_entries[index].outward_tried.load(std::memory_order_relaxed) &&
               lazy_entries[nest_of[index]].nest_ran.load(std::memory_order_relaxed) >= nest_steps;
    }
    bool in_nest(std::uint32_t index) const { return lazy_entries && index < nest_of.size() && nest_of[index] != index_none; }
    // Counts steps run in code entered at `index`. `stays`: a budget ended
    // the code, so the activation is still in the nest and comes back. It is
    // not to pay for other code then, perhaps for its last steps.
    void count_nest(std::uint32_t index, std::uint64_t steps, bool stays) const {
        if (!in_nest(index)) return;
        auto& nest = lazy_entries[nest_of[index]];
        if (stays) {
            nest.nest_held.fetch_add(steps, std::memory_order_relaxed);
        } else {
            steps += nest.nest_held.exchange(0, std::memory_order_relaxed);
            nest.nest_ran.fetch_add(steps, std::memory_order_relaxed);
        }
    }
    // Whether an activation at entry `index` should go on in native code:
    // the entry's code is made, could not be made, or is worth making now.
    // Counts one arrival at an entry whose code is not made. Until they pay
    // for it, the program interpreter runs from there. The first arrival of
    // each further run (`run`, TierCache::next_run) pays a quarter: an entry
    // that every run of a shared cache reaches is worth its code even when
    // each does so once, on the way into a long loop.
    bool wants_entry(std::uint32_t index, std::uint64_t run) const {
        if (index == 0 && starts_apart()) return start.load(std::memory_order_relaxed) != Start::Failed;
        const auto& code = for_entry(index);
        return !code.machine || !code.lazy_entries || code.entry_code[index] != jit::native::lazy ||
               code.lazy_entries[index].address.load(std::memory_order_relaxed) != nullptr ||
               code.lazy_entries[index].outward.load(std::memory_order_relaxed) != nullptr || code.nest_due(index) ||
               code.count_arrival(index, run);
    }
    bool count_arrival(std::uint32_t index, std::uint64_t run) const;
    // The arrivals that make the code of a lazy entry worth its compilation.
    // They grow with the graph, as what the compilation costs does, and with
    // TierOptions::native_after.
    std::uint64_t entry_arrivals = 0;
    mutable std::mutex lazy_mutex;
    mutable std::unique_ptr<LazyEntry[]> lazy_entries;
    mutable std::vector<std::unique_ptr<jit::Program>> lazy_code;
    // The entries that may be specialized, of which at most max_osr_attempts
    // are, and the original loops whose checks stay in place, in them and in
    // the generic graph.
    static constexpr unsigned max_osr_attempts = 8;
    std::vector<std::uint32_t> osr_entries;
    // The graph they are specialized from where it is not `ir`: without the
    // code of a function entry, `ir` is optimized in place and its canons are
    // placed, and no pass may run on it again.
    std::unique_ptr<Function> osr_template;
    std::vector<LoopSite> checked_loops;
    // generic(), under lazy_mutex, and in that program the one it belongs to.
    const Program& make_generic(const nvr::Image& image) const;
    // Makes function_entry; null when it cannot be. Under lazy_mutex.
    const Program* make_start(const nvr::Image& image, EntryWork& work) const;
    mutable std::unique_ptr<Program> generic_program;
    const Program* generic_of = nullptr;
    // The code of a specialization without a heap preflight is made once the
    // entry's generic code has run this many blocks for each instruction of
    // the graph, so that a short run does not pay for a second compilation.
    std::uint64_t osr_blocks = 0;
    // By entry: the entry of the outermost loop round its loop, that loop's
    // own entry included, or index_none; empty without nests.
    static constexpr std::uint32_t index_none = 0xFFFFFFFFU;
    std::vector<std::uint32_t> nest_of;
    std::uint64_t nest_steps = 0;
    // leave_nest makes at most this many graphs; the entries after them keep
    // the code they have.
    static constexpr unsigned max_nest_attempts = 16;
    mutable unsigned nest_attempts = 0;
    mutable unsigned osr_attempts = 0;
    mutable std::vector<std::unique_ptr<Program>> osr_programs;

    // Calls the first inlining pass left because the callee's Tier 2 program
    // was not settled: the callee, and the function whose body has the call.
    // The list is immutable after publication. The IR and machine code of
    // both versions stay live. The attempt flag is set under the
    // cache's mutex, and read without it to skip a revisit.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pending_callees;
    // The graph as the inliner left it, before any pass. A second build whose
    // graph is of the same shape has inlined nothing more and is not finished.
    struct InlinedShape {
        std::uint64_t calls = 0, class_tests = 0;
        std::size_t values = 0, blocks = 0, states = 0;
        bool operator==(const InlinedShape&) const = default;
    } inlined_shape;
    mutable std::atomic<bool> rebuild_attempted = false;
    // Whether a second build that did not wait for all of them inlined
    // nothing more. The next one then waits for all.
    mutable std::atomic<bool> early_rebuild_failed = false;
    // Whether a call left out of this code runs often after all
    // (TierCache::retire_call_exits), and a rebuild without such exits was
    // tried. Under the cache's mutex.
    mutable bool call_exits_retired = false;
};

// What code leaves out where it leaves native code: a rare call
// (FrameState::outlined_call), or the targets that a dispatch has not seen
// (FrameState::outlined_target).
enum class LeftOut : std::uint8_t { Call, Targets };

// The speculation record of one Dispatch op of a function program: the first
// `size` distinct tags the program interpreter and the IR interpreter
// selected there, in the order they were first seen, each held as the tag
// plus one (0 is empty), and whether a further distinct tag came. Relaxed
// atomics: runs sharing a cache record concurrently. The records decide only
// what the inliner inlines (tier3_inline.cpp); nothing a run observes
// depends on them.
struct DispatchRecord {
    static constexpr unsigned size = 8;
    std::atomic<std::uint64_t> tags[size] = {};
    std::atomic<std::uint8_t> megamorphic = 0;
    // Whether a tag was added after code without it had been left there often.
    // The inliner then takes each target by itself: the targets that were
    // inlined before stay so where the late one cannot be.
    std::atomic<bool> late = false;

    void record(std::uint64_t tag);
    void record_late(std::uint64_t tag) {
        late.store(true, std::memory_order_relaxed);
        record(tag);
    }
    // The recorded tags in recording order; false when megamorphic.
    bool read(std::vector<std::uint64_t>& tags) const;
};

// Per dispatch table of a function program the tags whose targets its native
// code keeps. An empty list keeps the whole table.
using KeptTags = std::vector<std::vector<std::uint64_t>>;

// What the inliner reads from the cache: each function's Tier 2 program and
// readiness, and the speculation record of a dispatch table (if any).
struct InlineSource {
    // Not settled with a region: an open callee, whose program was formed for
    // a caller before the callee had run often enough for one.
    struct CalleeProgram {
        const tier2::Region* region = nullptr;
        bool settled = true;
        // An observed call target still well below native warm-up.
        bool cold = false;
    };

    // The program of `function` for a call in the body of `within`.
    std::function<CalleeProgram(std::uint32_t function, std::uint32_t within)> program;
    // The inlining left a call in the body of `within` of a callee that is
    // not settled.
    std::function<void(std::uint32_t function, std::uint32_t within)> left;
    // What an open callee needs for a program now, in graph nodes to prove
    // (nothing: it can have none), and that program.
    std::function<std::optional<std::uint64_t>(std::uint32_t function)> can_form;
    std::function<const tier2::Region*(std::uint32_t function)> form;
    std::function<const DispatchRecord*(const tier2::Region& program, std::uint32_t table)> record;
    std::map<std::string, std::uint64_t>& refusals;
    // The targets each dispatch of `program` keeps, the same for all graphs
    // of one native program, or null where all are kept.
    std::function<const KeptTags*(const tier2::Region& program)> kept = {};
};

// Inlines calls into `function` (the IR of a function program, built and not
// yet optimized), as tier3_inline.cpp describes: direct calls, and the calls
// of dispatch and closure sites behind class tests on recorded tags. Checks
// any inlined graph and returns a violation if it is unsuitable to publish.
// In verification mode, always checks the result and aborts on a violation.
std::string inline_calls(const nvr::Image& image, Function& function, const InlineSource& source, bool verify);

// Whether inlining into `program` is likely to bring an inline kernel into a
// function that has none. Its graph is then built with K from the start. The
// inliner builds it again when this was wrong, so the guess changes no code.
bool expects_inline_kernel(const nvr::Image& image, const tier2::Region& program, const InlineSource& source);

// Whether `program` itself has a kernel that is inline wherever it is
// inlined: a square root or a text kernel.
bool has_inline_kernel(const nvr::Image& image, const tier2::Region& program);

struct BuildResult {
    std::unique_ptr<Program> program;
    // Why there is no program ("tier 3: REASON" in the statistics).
    std::string reason;
};

// `kept`: a dispatch that has only seen some of its targets keeps those; at
// any other, native code is left before the block, as at an outlined call.
// `variant`: the profile and checkable variants write the heap and the
// globals through the reference state operations (which log the writes of
// NEURA_TIER_CHECK=1) instead of inline, and allocate and append through the
// helpers.
// Builds the IR of `program` (a function program of `image`) and verifies it
// when `verify` is set (NEURA_TIER3_VERIFY=1 or =code, and debug builds).
BuildResult build(const nvr::Image& image, const tier2::Region& program, bool verify,
                  Variant variant = Variant::Standard, bool carry_kernel_steps = false, const KeptTags* kept = nullptr);

// Builds a callee clone in its caller's variant. Its outlined helper edges
// replay the original image block with the frame chain supplied by inlining.
BuildResult build_inline_callee(const nvr::Image& image, const tier2::Region& program, Variant variant,
                                bool carry_kernel_steps = false, std::span<const std::uint32_t> cold_blocks = {},
                                const KeptTags* kept = nullptr);

// The violations of the verifier's rules (V1-V10) in `function`; empty when
// it is well formed. Each message starts with the rule's name.
std::vector<std::string> verify(const nvr::Image& image, const Function& function);

// NEURA_TIER3_VERIFY=1 or =code: the checks of the code and of its frames.
bool verify_enabled();
// NEURA_TIER3_VERIFY=1: the heap as well, after every inline allocation and
// append, which costs a visit of the whole heap each time.
bool verify_heap_enabled();

// Runs the passes over a built `function` (the pipeline of tier3_passes.cpp:
// fold and propagate, number values, analyse ranges, eliminate checks, hoist
// out of loops, number again, remove dead values, recompute the Budgets),
// verifying after each pass when `verify` is set; a violation prints the
// pass and the IR and aborts. `NEURA_TIER3_PASSES=0` (a testing aid, read
// once) turns the pipeline off in TierCache::compile_native.
void optimize(const nvr::Image& image, Function& function, bool verify,
              std::span<const LoopSite> checked_loops = {});

// Marks the float arithmetic and the Sqrts Deferred and places the Canons
// that make every observed bit the reference's (tier3_float.cpp, design 7.2),
// then fills Function::frame_canon and lists every state's writes
// (list_state_writes). Runs last, after the passes; verifies the result when
// `verify` is set.
void place_canons(const nvr::Image& image, Function& function, bool verify);
// Fills FrameState::writes of every state of `function` from its slots and
// flags. A pass that changes a state after it must run it again.
void list_state_writes(Function& function);
bool passes_enabled();
// NEURA_EXPERIMENT_LOOP_BOUNDS=1: the counted loops of every native program
// get a bound (TierOptions::loop_bounds, tier3_chunk.cpp).
bool loop_bounds_enabled();

// A readable listing, for tests and debugging.
std::string describe(const Function& function);

// --- The IR interpreter (tier3_interp.cpp) ---------------------------------

enum class Status : std::uint8_t {
    Ok = 0,
    // A Fault: the operation's check failed (the run deoptimizes) or, for a
    // call, the frame limit.
    Fault = 1,
    // Any other exception: the helper kept it for the executor to rethrow.
    Exception = 2,
    // A helper's Fault became the run's trap (R3), or the run's last frame
    // returned: the run is finished.
    Trapped = 3,
    // The operation of a Host exit or of a channel operation
    // (tier2::channel_transfer) is done, or its task has parked, and the frame
    // is complete; the activation ends at Context::next_block. No other helper
    // answers this.
    Left = 4,
};

enum class Reason : std::uint8_t { Budget, Checks, Selectors, References, StateTraps, Guards, Exits, FrameReplay, Kept };
inline constexpr unsigned reason_count = 9;

enum class Outcome : std::uint8_t {
    // The activation returned its value to a native caller.
    Return,
    // The activation ended at image block `next_block`, outside native code.
    Leave,
    Deopt,
    Trapped,
    Exception,
};

struct Context;

// What native code asks the executor for. Each function is a static member
// of the executor; the context's `owner` is the executor.
struct Helpers {
    // The frame the activation starts in: its slots and initialized flags.
    void (*frame)(Context*, std::uint64_t** slots, std::uint8_t** initialized);
    std::uint64_t (*run_constant)(Context*, std::uint32_t index);
    Status (*state)(Context*, const nvr::Exit*, const std::uint64_t* arguments, std::uint32_t count,
                    std::uint64_t* result);
    Status (*check_reference)(Context*, std::uint32_t type, std::uint64_t bits);
    // R3: flushes the steps (C and K are in the context), runs the reference
    // state operation, and turns a Fault into the run's trap.
    Status (*helper)(Context*, const nvr::Exit*, const std::uint64_t* arguments, std::uint32_t count,
                     std::uint64_t* result);
    // Writes the physical frame from `state` (values indexed by SSA value).
    void (*write_back)(Context*, const Function*, std::uint32_t state, const std::uint64_t* values);
    // Materializes every frame of `state`, flushes and ends: the context's
    // C, `next_block` and `reason` say how.
    void (*deoptimize)(Context*, const Function*, std::uint32_t state, Reason, const std::uint64_t* values);
    // Ends the activation at image block `block` of the innermost frame.
    void (*leave)(Context*, std::uint32_t block);
    // commit_exit's Call: flushes, pushes the callee's frame. Trapped for a
    // fault (the frame limit).
    Status (*call)(Context*, const nvr::Exit*, std::uint32_t callee, const std::uint64_t* arguments,
                   std::uint32_t count, const tier2::Region* caller);
    // The native code a call to `callee` runs, or null: the callee's frame
    // is pushed, and Leave at its block 0 follows when this is null.
    const Program* (*callee_code)(Context*, std::uint32_t callee);
    // commit_exit's Return for the innermost frame, after the preconditions
    // (Fault: they do not hold, the run deoptimizes). On Ok the frame is
    // popped, the caller's result slot written (and, for a function with
    // several result words, the slots after it from the context's
    // result_words), `next_block` is the caller's return block.
    Status (*ret)(Context*, std::uint64_t value, bool has_value, std::uint64_t blocks, std::uint32_t words);
    // Heap::set_element on the live array or list with handle `handle`
    // (Widen); Exception when it throws.
    Status (*set_element)(Context*, std::uint64_t handle, std::uint64_t index, std::uint64_t bits);
    // Checks the heap's own consistency and the executor's cell accounting
    // after an inline allocation or append, and stops the process with a
    // report when they do not hold (NEURA_TIER3_VERIFY=1).
    void (*check_heap)(Context*);
    // Records `tag` in the speculation record of dispatch table `table` of
    // `program` (DispatchRecord).
    void (*record)(Context*, const tier2::Region* program, std::uint32_t table, std::uint64_t tag);
    // The slow path of an allocation or append inside inlined code (design
    // 3.6): every frame of `state` materialized from `values` (the physical
    // frame written, each inlined frame pushed), the helper of `exit` run
    // under R3 with C in the context, its result stored into the innermost
    // frame's result slot, and the activation ended at the exit's resume
    // block (`next_block`). Trapped for the helper's fault.
    Status (*inlined_helper)(Context*, const Function*, std::uint32_t state, const std::uint64_t* values,
                             const nvr::Exit* exit, const std::uint64_t* arguments, std::uint32_t count,
                             std::uint64_t* result);
};

// The frame stack of a run as native code sees it (machine.cpp, FrameStack):
// `size` frame headers of `capacity` at `headers`, and the slot and
// initialized-flag arenas, `slot_size` used of `slot_capacity`. These are
// the stack's own storage, which only the stack grows (by doubling); native
// code pushes a frame without growing it and pops one, exactly as
// FrameStack::push and pop_back do, and calls a helper otherwise.
struct FrameRecord {
    void* headers = nullptr;
    std::size_t size = 0;
    std::size_t capacity = 0;
    std::uint64_t* slots = nullptr;
    std::uint8_t* initialized = nullptr;
    std::size_t slot_size = 0;
    std::size_t slot_capacity = 0;
};

// The offsets native code uses in a FrameRecord and in a frame header
// (FrameStack's FrameHeader, which machine.cpp asserts them for).
namespace frame_offsets {
inline constexpr std::int32_t headers = 0;
inline constexpr std::int32_t size = 8;
inline constexpr std::int32_t capacity = 16;
inline constexpr std::int32_t slots = 24;
inline constexpr std::int32_t initialized = 32;
inline constexpr std::int32_t slot_size = 40;
inline constexpr std::int32_t slot_capacity = 48;
inline constexpr std::int32_t header_bytes = 40;
inline constexpr std::int32_t function = 0;
inline constexpr std::int32_t block = 4;
inline constexpr std::int32_t return_slot = 8;
inline constexpr std::int32_t return_block = 12;
inline constexpr std::int32_t base = 16;
inline constexpr std::int32_t boundary = 24;
inline constexpr std::int32_t called_from = 32;
} // namespace frame_offsets

static_assert(std::is_standard_layout_v<FrameRecord>);
#ifndef NEURA_WASM_RUNTIME
static_assert(offsetof(FrameRecord, headers) == frame_offsets::headers &&
              offsetof(FrameRecord, size) == frame_offsets::size &&
              offsetof(FrameRecord, capacity) == frame_offsets::capacity &&
              offsetof(FrameRecord, slots) == frame_offsets::slots &&
              offsetof(FrameRecord, initialized) == frame_offsets::initialized &&
              offsetof(FrameRecord, slot_size) == frame_offsets::slot_size &&
              offsetof(FrameRecord, slot_capacity) == frame_offsets::slot_capacity);
#endif

// How a helper of native code went (Context::status).
enum class NativeStatus : std::uint32_t {
    Ok = 0,
    // The operation's check failed: the code deoptimizes.
    Fault = 1,
    // An exception other than a Fault, kept for the executor to rethrow.
    Exception = 2,
    // A helper's Fault became the run's trap (R3), or the run's last frame
    // returned: the run is finished.
    Trapped = 3,
    // A call left the activation at the callee's block 0 (it has no native
    // code to enter, or the native stack is spent), or a host request or a
    // channel operation left it at its continuation.
    Left = 4,
};

// The helpers native code calls (System V AMD64, the context first), each a
// static member of the executor in tier3_steps.inc. Every one sets
// `status`, catches every exception, and leaves `slots`, `flags` and
// `block` describing the innermost frame, which native code reloads after
// it: a push or pop may move the frame arenas.
struct NativeHelpers {
    // An inline state operation (exits[exit] of the running program) on
    // `count` arguments: its result; Fault deoptimizes (StateTraps).
    std::uint64_t (*state)(Context*, std::uint32_t exit, const std::uint64_t* arguments, std::uint32_t count);
    // A reference check: Fault deoptimizes (References).
    std::uint64_t (*check_reference)(Context*, std::uint32_t type, std::uint64_t bits);
    // R3, with C in the context: its result, or Trapped.
    std::uint64_t (*helper)(Context*, std::uint32_t exit, const std::uint64_t* arguments, std::uint32_t count);
    // commit_exit's Call, with C in the context: the callee's frame pushed
    // (Trapped at the frame limit), then the address of the callee's native
    // entry 0, with `program` set to it, or Left.
    std::uint64_t (*call)(Context*, std::uint32_t exit, std::uint32_t callee, const std::uint64_t* arguments,
                          std::uint32_t count);
    // commit_exit's Return of `value` with C = `blocks` before the return
    // block's step, and `words` more words in the context's result_words
    // (NVR 1.7): Fault deoptimizes (Exits); on Ok the value comes back and C in
    // the context counts the return block.
    std::uint64_t (*ret)(Context*, std::uint64_t value, std::uint64_t blocks, std::uint32_t words);
    // Ends the activation at block `block` of the innermost frame, with C in
    // the context.
    std::uint64_t (*leave)(Context*, std::uint32_t block);
    // Materializes frame state `state` of the running program from `values`
    // and ends the activation, for `reason` (a Reason).
    std::uint64_t (*deoptimize)(Context*, std::uint32_t state, std::uint32_t reason);
    // lift::evaluate of the Lift instruction `inst` of the running program:
    // its result; Fault when its check fails.
    std::uint64_t (*evaluate)(Context*, std::uint32_t inst, std::uint64_t a, std::uint64_t b);
    // What `call` does after the push, for a frame of `callee` native code
    // pushed itself (with C in the context): the address of the callee's
    // native entry 0, with `program` set to it, or Left.
    std::uint64_t (*enter)(Context*, std::uint32_t callee);
};

// What native code needs to enter the native code of a callee without the
// enter helper (Context::callee_cells, one per function of the image, kept by
// the run): the callee's entry, its program and region. Zero (`entry` null)
// until the helper has entered the callee once, and again whenever the run's
// program of the function changes. Only for fast_calls variants and callees
// without entry-0 clean slots and with at most `spare_frames` inlined frames at
// once. The dispatcher drops cells for floating-point callees when it next
// enters a chain in a nondefault floating-point environment.
struct CalleeCell {
    const std::uint8_t* entry = nullptr;
    const Program* program = nullptr;
    const tier2::Region* region = nullptr;
};

#ifdef _WIN32
// MSVC checked iterators make std::vector non-standard-layout. Keep the
// executor-owned arrays behind a pointer so Context's native ABI and all
// offsetof assertions remain valid, including in Debug builds.
class ValuePool {
public:
    ValuePool() = default;
    ~ValuePool() { delete values_; }
    ValuePool(const ValuePool&) = delete;
    ValuePool& operator=(const ValuePool&) = delete;
    bool empty() const { return values_ == nullptr || values_->empty(); }
    void resize(std::size_t size) {
        if (values_ == nullptr) values_ = new std::vector<std::vector<std::uint64_t>>;
        values_->resize(size);
    }
    std::vector<std::uint64_t>& operator[](std::size_t index) { return (*values_)[index]; }

private:
    std::vector<std::vector<std::uint64_t>>* values_ = nullptr;
};
static_assert(std::is_standard_layout_v<ValuePool>);
#endif

// What a native activation chain reads and writes. The fields up to
// `functions` are native code's, at the offsets of `offsets` below (asserted
// after the struct); the rest are the executor's.
struct Context {
    // Blocks completed since the dispatcher entered the activation chain,
    // and inline kernel steps. Native code keeps C in r12 and stores it here
    // before every helper that reads it.
    std::uint64_t C = 0;
    std::uint64_t K = 0;
    // The most C + P a Budget lets pass, the kernel steps K up to now taken
    // off (a function with inline kernels adds the ones it charged since);
    // the executor recomputes it after every flush, and machine code takes
    // off the kernel steps it charged where it stores K without one.
    std::uint64_t room = 0;
    // The frame stack's innermost frame: its slots, initialized flags and
    // block. With native frames (native_frame) the running code's frame may
    // be past it; the block is then the running frame's all the same.
    std::uint64_t* slots = nullptr;
    std::uint8_t* flags = nullptr;
    std::uint32_t* block = nullptr;
    // The program of the running activation, for the helpers. Machine code
    // is entered with its program in r11, keeps it in its own stack frame,
    // and stores it here before each helper that reads it.
    const Program* program = nullptr;
    // The values a deoptimization stub stores, by SSA value of the running
    // program, for `deoptimize`; and the run's constant values.
    std::uint64_t* values = nullptr;
    const std::uint64_t* run_constants = nullptr;
    // A NativeStatus.
    std::uint32_t status = 0;
    // How the code ended (an Outcome), from the stub that entered it.
    std::uint32_t outcome = 0;
    std::uint32_t native_depth = 0;
    // Where the ending went on.
    std::uint32_t next_block = 0;
    NativeHelpers functions{};
    // The frame stack (FrameRecord), the frame limit, and the calls and
    // returns native code made by pushing and popping frames itself.
    FrameRecord* frames = nullptr;
    std::uint64_t max_frames = 0;
    std::uint64_t inline_calls = 0;
    std::uint64_t inline_returns = 0;
    CalleeCell* callee_cells = nullptr;
    // Calls native code entered from a callee's cell, for the statistics.
    std::uint64_t cell_entries = 0;
    // The words after the first that the last Return of a function with several result words left
    // (result_words[i] is word i + 1). A Return writes them before it pops the frame (the `ret`
    // helpers take their count), and the Call that follows reads them (ResultWord) before anything
    // else runs.
    static constexpr std::uint32_t max_result_words = 64;
    std::uint64_t result_words[max_result_words] = {};

    void* owner = nullptr;
    const Helpers* helpers = nullptr;
    // What has been added to the run's steps.
    std::uint64_t flushed = 0;
    std::uint64_t allowance = 0;
    // The most the allowance may grow to inside the chain, in blocks (the
    // dispatcher's own allowance, without a request's next clock read), or 0
    // where only the dispatcher renews it.
    std::uint64_t allowance_limit = 0;
    // The steps that the turns of a TextRun need from C, where they do not fit
    // the room: for renew_room, which takes them. 0 at any other Budget.
    std::uint64_t run_steps = 0;
    bool float_default = true;
    // The program running (the innermost activation's), for statistics.
    const tier2::Region* region = nullptr;
    // Why it deoptimized.
    Reason reason = Reason::Budget;
    // One value array per native depth, reused.
#ifdef _WIN32
    ValuePool pool;
#else
    std::vector<std::vector<std::uint64_t>> pool;
#endif

    // The heap and the globals, as the executor publishes them (heap.hpp,
    // "Published layout"): the handle table and allocator records, the
    // global words and flags, and the executor's own cell accounting. Native
    // code allocates inline only when `fast_allocation` is set (the pool is
    // in use, no fleet shares the cells, no heap log records writes).
    const void* handle_table = nullptr;
    // Stable mapping for the entire activation. Zero capacity selects
    // the checked page walk, including when no mapping was available.
    const void* flat_handles = nullptr;
    std::uint64_t flat_capacity = 0;
    void* allocator = nullptr;
    std::uint64_t* globals = nullptr;
    std::uint8_t* global_initialized = nullptr;
    std::uint64_t* live_cells = nullptr;
    std::uint64_t* next_collection = nullptr;
    // The peak of the live cells up to when they last fell: machine code
    // raises the live cells alone, and whoever lowers them or reads the peak
    // takes the larger of the two first.
    std::uint64_t* peak_cells = nullptr;
    // NEURA_TIER3_VERIFY=1 or =code: the most live cells there were, which machine code
    // raises with every cell it adds. The peak taken as above is never below
    // it: machine code compares them where it lowers the live cells, and the
    // executor where it lowers them or reads the peak (check_peak reports).
    std::uint64_t* most_cells = nullptr;
    std::uint64_t max_handles = 0;
    std::uint64_t fast_allocation = 0;
    // Within a native chain, through object_limit inclusive the handle
    // page exists and every remaining handle can charge four cells. No
    // allocation or charge happens until the inline store commits.
    std::uint64_t object_limit = 0;
    void* object_page = nullptr;
    // Inline allocations and appends made, for the statistics.
    std::uint64_t fast_allocations = 0;
    std::uint64_t fast_appends = 0;
    // Lists try_grow_list has grown.
    std::uint64_t fast_growths = 0;
    // The heap's test-only text counters (Heap::TextCounters: entries made,
    // then payload bytes copied), which inline text allocation adds to.
    std::uint64_t* text_counters = nullptr;
    // Required for Concurrent. The owner resets this byte at capture start.
    std::uint8_t* gc_sequence_write = nullptr;
    // Set when a reference field/element of an old-gen entry is mutated.
    // The heap's record of such writes (Heap::OldWrites); the default is one
    // with a log that takes nothing.
    struct NoOldWrites {
        std::uint8_t dirty, elements;
        void* next;
        void* end;
    };
    static inline NoOldWrites default_old_writes_{0, 0, nullptr, nullptr};
    std::uint8_t* old_gen_dirty = &default_old_writes_.dirty;
    // The heap's helpers for native code (System V AMD64, the context
    // first); each sets `status`.
    struct HeapFunctions {
        // Widen: Exception when the store throws.
        std::uint64_t (*set_element)(Context*, std::uint64_t handle, std::uint64_t index, std::uint64_t bits);
        void (*check_heap)(Context*);
        // Helpers::inlined_helper for the running program, from the values
        // its stub stored; C is in the context.
        std::uint64_t (*inlined_helper)(Context*, std::uint32_t exit, const std::uint64_t* arguments, std::uint32_t count,
                                        std::uint32_t state);
        // Grows the full list whose entry is the second argument (Heap::grow);
        // status Ok, or Exception when the allocation fails.
        std::uint64_t (*grow_list)(Context*, void* entry);
        // Grows it for the `bytes` of a TextRun of `spec` (Heap::grow_list_entry_for_run);
        // status as grow_list.
        std::uint64_t (*grow_run)(Context*, void* entry, std::uint64_t bytes, std::uint64_t spec);
        // Fast non-throwing helper for Op::FastOp: returns new handle (!= 0) on
        // success, or 0 without modifying the heap to fall back to slow_path.
        std::uint64_t (*fast_op)(Context*, std::uint64_t spec, const std::uint64_t* arguments, std::uint32_t count);
        // At a Budget that does not fit the room, with C and K in the
        // context: 1 when a request's clock was read there and the room
        // renewed, 0 when the Budget has to deoptimize, as it always does
        // unless the executor says otherwise. It touches no frame. With
        // `run_steps`, 1 only when the room then holds them.
        std::uint64_t (*renew_room)(Context*) = [](Context*) -> std::uint64_t { return 0; };
        // Stops the process with a report that the peak is below `most_cells`.
        void (*check_peak)(Context*);
        // The storage region operation (NVR 1.7) of exits[exit], when it needs
        // no memory of its own, cannot fail, and nothing watches the heap: the
        // handle or the token, 1 for a release. Otherwise 0, and nothing has
        // changed. `frame` is the running frame's slots: native frames that
        // are not in the frame stack yet stay as they are.
        std::uint64_t (*region_op)(Context*, std::uint32_t exit, const std::uint64_t* arguments, std::uint32_t count,
                                   const std::uint64_t* frame);
        // As grow_list, when a block is at hand (Heap::try_grow_list_entry): 1,
        // or 0 and nothing has changed. It touches neither a frame nor
        // `status`, and cannot fail.
        std::uint64_t (*try_grow_list)(Context*, void* entry) = [](Context*, void*) -> std::uint64_t { return 0; };
    } heap_functions{};

    // Execution-local counts. Only instrumented machine code writes them.
    struct Operations {
        std::uint64_t helper, fast_op, lookup, allocate, barrier;
    } operations{};

    // Native frames (native_frames_enabled): a call between machine code
    // places the callee's slots in the slot arena past the caller's, after
    // three link words (NativeLink), and
    // writes no frame header. The frames past the innermost one the frame
    // stack holds (`slots`) are written to it by `sync_frames` before any
    // helper runs, from the innermost one (`native_frame`, which the code
    // stores first) through the links.
    std::uint64_t* native_frame = nullptr;
    // The initialized flag of the slot at address a is at flag_bias + a / 8.
    std::intptr_t flag_bias = 0;
    // The end of the slot arena.
    std::uint64_t* slot_end = nullptr;
    // Machine code nests no activation when its stack pointer is below this
    // (util/stack_bounds.hpp): the chain then ends with Leave at the callee.
    // An activation takes at most jit::native::max_frame_bytes more.
    // Program::enter sets it for the stack it runs on.
    std::uint64_t stack_floor = 0;
    // The one bound a native call compares the stack pointer with: it is at
    // least `stack_floor`, and high enough that the frame limit holds above
    // it. An activation that calls is one frame and takes at least
    // `activation_bytes` of the stack, so `n` more of them are below a point
    // that has `n * activation_bytes` to go. Program::enter sets it. A call
    // past it has the frames counted exactly and gives the callee's
    // activation a bound of its own (`call_room`), until that returns.
    std::uint64_t call_floor = 0;
    // What the frame limit leaves the activation about to start, in bytes of
    // the machine stack (call_room()).
    std::uint64_t call_room = 0;
    // The callee's entry, for a call that lowers the call floor around it.
    const void* call_entry = nullptr;
    // The stack pointer the trampoline called with: an activation that
    // returns to below it returns to machine code.
    std::uint64_t native_base = 0;
    // Calls made with native frames, for the statistics.
    std::uint64_t native_calls = 0;
    void (*sync_frames)(Context*) = nullptr;
    // Sets `call_room` for a callee of the frame `native_frame`, without
    // writing frames, and returns it: 0 when the call has to go the way that
    // pushes the frame.
    std::uint64_t (*count_frames)(Context*) = nullptr;

    // At most one temporary table for a native activation chain. It is
    // neither persisted with the code nor shared with another execution.
    static constexpr std::uint32_t trip_capacity = 1u << 22;
    std::uint16_t* trips = nullptr;
    // `outer`: the stack pointer once the asking activation has returned.
    std::uint16_t* (*reserve_trips)(Context*, std::uint64_t outer) = nullptr;

    // Large text hashes use the runtime's vectorized implementation.
    // Keep its address out of the generated machine code.
    decltype(&neura_k_hash_string) hash_string = &neura_k_hash_string;
    // The kernels by their place in the kernel table, which Op::PureKernel
    // calls, and where one that returns a status leaves its scalar.
    const kernels::Function* kernel_functions = kernels::kKernelFunctions;
    std::uint64_t kernel_result = 0;
    // A failed speculation can otherwise repeat in materialized callees.
    std::uint8_t probe_failed = 0;
    // By import of the image: 1 when this run serves the import's requests
    // from inside native code (Op::HostReady), 0 when they leave as events.
    // One byte per import, the run's own, set before the run starts.
    const std::uint8_t* host_ready = nullptr;
    // Valid only while running a native task without frame hooks.
    TaskReceipt* receipt = nullptr;
};

// The call a native frame came from: its last link word points at one, in
// the caller's machine code. The one before it holds the caller's slots.
struct NativeLink {
    std::uint32_t callee;
    std::uint32_t slots;
    std::uint32_t return_slot;
    std::uint32_t return_block;
    // The caller's block at the call.
    std::uint32_t block;
    std::uint32_t reserved;
    const void* called_from;
};

// A native frame whose number on the frame stack is known: its last link
// word points at `link`, a copy, for as long as the frame lasts, because
// each call writes that word anew.
struct CountedFrame {
    NativeLink link;
    const std::uint64_t* frame;
    std::uint64_t number;
};

// Machine code calls with native frames unless NEURA_TIER3_NATIVE_FRAMES=0.
// With it off, only eligible self calls use native frame links.
bool native_frames_enabled();

// The offsets native code uses.
namespace offsets {
inline constexpr std::int32_t C = 0;
inline constexpr std::int32_t K = 8;
inline constexpr std::int32_t room = 16;
inline constexpr std::int32_t slots = 24;
inline constexpr std::int32_t flags = 32;
inline constexpr std::int32_t block = 40;
inline constexpr std::int32_t program = 48;
inline constexpr std::int32_t values = 56;
inline constexpr std::int32_t run_constants = 64;
inline constexpr std::int32_t status = 72;
inline constexpr std::int32_t outcome = 76;
inline constexpr std::int32_t native_depth = 80;
inline constexpr std::int32_t next_block = 84;
inline constexpr std::int32_t state = 88;
inline constexpr std::int32_t check_reference = 96;
inline constexpr std::int32_t helper = 104;
inline constexpr std::int32_t call = 112;
inline constexpr std::int32_t ret = 120;
inline constexpr std::int32_t leave = 128;
inline constexpr std::int32_t deoptimize = 136;
inline constexpr std::int32_t evaluate = 144;
inline constexpr std::int32_t enter = 152;
inline constexpr std::int32_t frames = 160;
inline constexpr std::int32_t max_frames = 168;
inline constexpr std::int32_t inline_calls = 176;
inline constexpr std::int32_t inline_returns = 184;
inline constexpr std::int32_t callee_cells = 192;
inline constexpr std::int32_t cell_entries = 200;
inline constexpr std::int32_t result_words = 208;
} // namespace offsets

static_assert(std::is_standard_layout_v<Context>);
#ifndef NEURA_WASM_RUNTIME
static_assert(sizeof(NativeLink) == 32);
static_assert(offsetof(Context, C) == offsets::C && offsetof(Context, K) == offsets::K &&
              offsetof(Context, room) == offsets::room && offsetof(Context, slots) == offsets::slots &&
              offsetof(Context, flags) == offsets::flags && offsetof(Context, block) == offsets::block &&
              offsetof(Context, program) == offsets::program && offsetof(Context, values) == offsets::values &&
              offsetof(Context, run_constants) == offsets::run_constants &&
              offsetof(Context, status) == offsets::status && offsetof(Context, outcome) == offsets::outcome &&
              offsetof(Context, native_depth) == offsets::native_depth &&
              offsetof(Context, next_block) == offsets::next_block);
static_assert(offsetof(Context, functions) + offsetof(NativeHelpers, state) == offsets::state &&
              offsetof(Context, functions) + offsetof(NativeHelpers, check_reference) == offsets::check_reference &&
              offsetof(Context, functions) + offsetof(NativeHelpers, helper) == offsets::helper &&
              offsetof(Context, functions) + offsetof(NativeHelpers, call) == offsets::call &&
              offsetof(Context, functions) + offsetof(NativeHelpers, ret) == offsets::ret &&
              offsetof(Context, functions) + offsetof(NativeHelpers, leave) == offsets::leave &&
              offsetof(Context, functions) + offsetof(NativeHelpers, deoptimize) == offsets::deoptimize &&
              offsetof(Context, functions) + offsetof(NativeHelpers, evaluate) == offsets::evaluate &&
              offsetof(Context, functions) + offsetof(NativeHelpers, enter) == offsets::enter);
static_assert(offsetof(Context, callee_cells) == offsets::callee_cells &&
              offsetof(Context, cell_entries) == offsets::cell_entries &&
              offsetof(Context, result_words) == offsets::result_words);
static_assert(offsetof(Context, frames) == offsets::frames && offsetof(Context, max_frames) == offsets::max_frames &&
              offsetof(Context, inline_calls) == offsets::inline_calls &&
              offsetof(Context, inline_returns) == offsets::inline_returns);
#endif

// The fields of a CalleeCell.
namespace cell_offsets {
inline constexpr std::int32_t entry = static_cast<std::int32_t>(offsetof(CalleeCell, entry));
inline constexpr std::int32_t program = static_cast<std::int32_t>(offsetof(CalleeCell, program));
inline constexpr std::int32_t region = static_cast<std::int32_t>(offsetof(CalleeCell, region));
inline constexpr std::int32_t size = static_cast<std::int32_t>(sizeof(CalleeCell));
} // namespace cell_offsets

// The offsets of the heap's fields (Context, "The heap and the globals").
namespace offsets {
inline constexpr std::int32_t region = static_cast<std::int32_t>(offsetof(Context, region));
inline constexpr std::int32_t handle_table = static_cast<std::int32_t>(offsetof(Context, handle_table));
inline constexpr std::int32_t flat_handles = static_cast<std::int32_t>(offsetof(Context, flat_handles));
inline constexpr std::int32_t flat_capacity = static_cast<std::int32_t>(offsetof(Context, flat_capacity));
inline constexpr std::int32_t allocator = static_cast<std::int32_t>(offsetof(Context, allocator));
inline constexpr std::int32_t globals = static_cast<std::int32_t>(offsetof(Context, globals));
inline constexpr std::int32_t global_initialized = static_cast<std::int32_t>(offsetof(Context, global_initialized));
inline constexpr std::int32_t live_cells = static_cast<std::int32_t>(offsetof(Context, live_cells));
inline constexpr std::int32_t next_collection = static_cast<std::int32_t>(offsetof(Context, next_collection));
inline constexpr std::int32_t peak_cells = static_cast<std::int32_t>(offsetof(Context, peak_cells));
inline constexpr std::int32_t most_cells = static_cast<std::int32_t>(offsetof(Context, most_cells));
inline constexpr std::int32_t max_handles = static_cast<std::int32_t>(offsetof(Context, max_handles));
inline constexpr std::int32_t object_limit = static_cast<std::int32_t>(offsetof(Context, object_limit));
inline constexpr std::int32_t object_page = static_cast<std::int32_t>(offsetof(Context, object_page));
inline constexpr std::int32_t fast_allocation = static_cast<std::int32_t>(offsetof(Context, fast_allocation));
inline constexpr std::int32_t fast_allocations = static_cast<std::int32_t>(offsetof(Context, fast_allocations));
inline constexpr std::int32_t gc_sequence_write = static_cast<std::int32_t>(offsetof(Context, gc_sequence_write));
inline constexpr std::int32_t old_gen_dirty = static_cast<std::int32_t>(offsetof(Context, old_gen_dirty));
inline constexpr std::int32_t fast_appends = static_cast<std::int32_t>(offsetof(Context, fast_appends));
inline constexpr std::int32_t text_counters = static_cast<std::int32_t>(offsetof(Context, text_counters));
inline constexpr std::int32_t set_element =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, set_element));
inline constexpr std::int32_t check_heap =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, check_heap));
inline constexpr std::int32_t grow_list =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, grow_list));
inline constexpr std::int32_t grow_run =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, grow_run));
inline constexpr std::int32_t inlined_helper =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, inlined_helper));
inline constexpr std::int32_t fast_op =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, fast_op));
inline constexpr std::int32_t renew_room =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, renew_room));
inline constexpr std::int32_t run_steps = static_cast<std::int32_t>(offsetof(Context, run_steps));
inline constexpr std::int32_t check_peak =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, check_peak));
inline constexpr std::int32_t region_op =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, region_op));
inline constexpr std::int32_t try_grow_list =
    static_cast<std::int32_t>(offsetof(Context, heap_functions) + offsetof(Context::HeapFunctions, try_grow_list));
inline constexpr std::int32_t native_frame = static_cast<std::int32_t>(offsetof(Context, native_frame));
inline constexpr std::int32_t flag_bias = static_cast<std::int32_t>(offsetof(Context, flag_bias));
inline constexpr std::int32_t slot_end = static_cast<std::int32_t>(offsetof(Context, slot_end));
inline constexpr std::int32_t stack_floor = static_cast<std::int32_t>(offsetof(Context, stack_floor));
inline constexpr std::int32_t call_floor = static_cast<std::int32_t>(offsetof(Context, call_floor));
inline constexpr std::int32_t call_room = static_cast<std::int32_t>(offsetof(Context, call_room));
inline constexpr std::int32_t call_entry = static_cast<std::int32_t>(offsetof(Context, call_entry));
inline constexpr std::int32_t count_frames = static_cast<std::int32_t>(offsetof(Context, count_frames));
inline constexpr std::int32_t native_base = static_cast<std::int32_t>(offsetof(Context, native_base));
inline constexpr std::int32_t native_calls = static_cast<std::int32_t>(offsetof(Context, native_calls));
inline constexpr std::int32_t sync_frames = static_cast<std::int32_t>(offsetof(Context, sync_frames));
inline constexpr std::int32_t host_ready = static_cast<std::int32_t>(offsetof(Context, host_ready));
inline constexpr std::int32_t receipt = static_cast<std::int32_t>(offsetof(Context, receipt));
} // namespace offsets

// How deep activations of the IR interpreter nest. Machine code nests as
// deep as its stack allows (Context::stack_floor), and so does the IR
// interpreter up to this number.
inline constexpr std::uint32_t max_native_depth = 256;

// The least a machine-code activation that makes calls takes of the stack,
// its return address included (Context::call_floor).
inline constexpr std::uint64_t activation_bytes = 32;
// The inlined frames an activation may hold besides its own and still be
// called without the enter helper.
inline constexpr std::uint32_t spare_frames = 8;

// Context::call_room for a frame stack of `frames` frames, of which the
// innermost is the frame of the activation about to start.
inline std::uint64_t call_room(std::uint64_t max_frames, std::uint64_t frames) {
    const auto used = frames + spare_frames;
    // (More than any stack holds, and no address goes below zero by it.)
    constexpr std::uint64_t most = std::uint64_t{1} << 30;
    return used < max_frames ? std::min(max_frames - used, most / activation_bytes) * activation_bytes : 0;
}

// The steps between two clock readings of a request: how much room a reading
// gives (Context::HeapFunctions::renew_room).
inline constexpr std::uint32_t clock_interval = 1024;
// The same inside an append run or the turns of a TextRun, whose steps take a
// fraction of a block's time.
inline constexpr std::uint32_t append_run_clock_interval = 16 * clock_interval;

struct Result {
    Outcome outcome = Outcome::Leave;
    std::uint64_t value = 0;
};

// Runs `program` from the entry `entry_index`. `from_native`: the caller is
// an activation of native code that continues when this one returns.
//
// A call to a function with native code runs the callee's IR in a nested
// activation (up to `max_native_depth` deep) and goes on when it returns
// Return; any other outcome ends this activation too, touching nothing.
// Native code does the same with a native call, as deep as its stack allows
// (Context::stack_floor). Past that, or when the callee has no native code,
// the call ends the activation with Leave at the callee's block 0.
Result interpret(Context& context, const Program& program, std::uint32_t entry_index, bool from_native);

// The fast paths of AllocObject and Append on the heap the context
// publishes, which native code repeats instruction for instruction: true when
// they ran (the handle in `handle`); false, having changed nothing, when the
// reference would collect, trap, move the collection threshold, take a page
// or a chunk, or widen (a full list grows inside native code instead).
bool allocate_inline(Context& context, std::uint32_t layout, std::uint64_t fields, std::uint64_t& handle);
// A full list grows here when the context has the grow helper
// (Context::heap_functions); `failed` is set when that fails (the status of
// the context says how).
bool append_inline(Context& context, std::uint64_t entry, std::uint64_t value, bool* failed = nullptr);
// The same for the words of one aggregate element, which a list holds at eight
// bytes each.
bool append_words_inline(Context& context, std::uint64_t entry, std::span<const std::uint64_t> words,
                         bool* failed = nullptr);
// The removal of element `index`, of `words` words, when it is the last of its
// list (FastOpKind::RemoveLast); false, having changed nothing, for any other
// and where the helper has to do it.
bool remove_last_inline(Context& context, std::uint64_t entry, std::uint64_t index, std::uint64_t words);

} // namespace neura::nvm::tier3
