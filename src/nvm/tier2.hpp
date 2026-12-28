#pragma once

#include "lift/lowered_block.hpp"
#include "nvr/image.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace neura::nvm::tier2 {

// Tier 2 of the executor (docs/runtime/NVM.md, "Execution tiers"): a region
// is a set of blocks of one function, entered at one block, whose proven
// blocks run one after another without returning to the per-step
// dispatcher. A region program is the region compiled to one flat register
// program. It is the input of the native code generator (src/jit) as well
// as of the portable interpreter in tier2_steps.inc, so it says everything
// explicitly:
//
// - Registers. Register r < slots.size() caches frame slot slots[r] for the
//   whole region; the others are temporaries and values loaded at entry. A
//   register holds a value in its slot encoding, 64 bits.
// - Entry. The executor loads every slot register from the frame (value and
//   initialized flag), refuses to enter when a slot in `entry_reads` is not
//   initialized (no other read in the region can find one uninitialized:
//   every other read follows a write on every path), loads `constants`, and
//   refuses when the region computes floats in an environment other than
//   the default.
// - Ops. Straight-line typed operations (Lift: one lowered instruction;
//   Mask, Move, Gather, Store), control flow between the region's blocks
//   (Branch, Switch, Jump), and the effects a block's exit has inside the
//   region (Store into a slot register, an inline state operation, a poll,
//   and Complete, which counts the block's step).
// - Deoptimization points. Every op that can fail (a check of a lowered
//   instruction, a reference check, an inline state operation that
//   traps, an invalid selector) and every exit the region does not run
//   (Deopt) names the image block whose execution it belongs to. A block
//   commits its exit (Store, State's result, Poll, Complete) only after
//   every op that can fail, so at each deoptimization point the slot
//   registers hold the frame as it was when that block was entered: the
//   slot map of the region is the deoptimization map of every point. The
//   executor writes the slot registers back and lets tier 1 run that block.
// - Budget checks. Each checkpoint (the entry, and every block a loop
//   returns to) begins with Budget: the steps and polls any path can take
//   before the next checkpoint or the region's end must fit in what remains
//   of the step limit, of the scheduler's quantum, and of the caller's
//   block allowance; otherwise the region deoptimizes there and tier 1 runs
//   the blocks one at a time.
// - Leave ends the region at a block outside it, after its last block
//   committed.
// - Optimization (local to the region, each step justified there): a
//   block's Complete is folded into the Jump or Leave after it; constant
//   instructions become `immediates`; a Mask is dropped where an analysis of
//   the bits each register can hold shows it changes nothing (slot
//   registers are checked at entry against their types' widths); a checked
//   addition or subtraction of 1 becomes unchecked where a comparison on
//   every path to it shows it cannot overflow (`eliminated_checks`); pure
//   operations whose results are unused are removed; and a lifted
//   instruction writes a slot register directly (flag `defines`) instead of
//   through a Store when nothing between them can deoptimize or reads the
//   slot.
enum class Code : std::uint8_t {
    // Checkpoint `a`: deoptimize to `block` unless the budget covers
    // checkpoints[a].
    Budget,
    // dst = instructions[index](a, b); deoptimize to `block` when its check
    // fails (the block's trap exit, or a decline; tier 1 decides which).
    Lift,
    // dst = a & mask(width).
    Mask,
    // dst = a.
    Move,
    // dst = the bits gathers[index, index + width) (lane i from bit `bit` of
    // register `reg`): the output lanes of a block whose graph has no
    // neuron.
    Gather,
    // dst (a slot register) = a, and its slot becomes initialized.
    Store,
    // pc = (a & 1) ? target : other.
    Branch,
    // Exit index a: deoptimize to `block` when it is not below `width` (an
    // invalid selector); pc = operands[index + a].
    Switch,
    // pc = target.
    Jump,
    // a must be a live reference of type `index` (nil when the type allows
    // it), as the commit checks a reference read from lanes; deoptimize to
    // `block` otherwise.
    CheckRef,
    // The state operation of exits[index] on arguments operands[other,
    // other + width), its result into dst (none when dst is `absent`);
    // deoptimize to `block` when it traps. The operation is one of
    // inline_state_operation's, or, in a function program, a task
    // operation completed without a poll or a task switch. What such an
    // operation refuses goes to tier 1.
    State,
    // One poll of a continue exit (counted toward the scheduler's quantum);
    // the exit resumes at the image's block `index`, which a task dump names.
    Poll,
    // `block` committed: one step.
    Complete,
    // The region ends; execution continues at image block `target`.
    Leave,
    // Deoptimize to `block`: tier 1 runs it from its entry state.
    Deopt,
    // Function programs only (`Region::program`). A call: `block` (the call
    // block) is complete; its exit is exits[index], its arguments
    // operands[other, other + width); the callee is function `a`. The
    // interpreter pushes the callee's frame and continues in the callee's
    // program, or leaves at its block 0. `target` is the label of the
    // exit's resume block, where the caller continues after an in-program
    // Return; `dst` is the result slot (absent for none).
    Call,
    // A return of register `a` (absent for a void function): `block` is
    // complete; the caller continues in the program it called from, at the
    // label of its return block, or the program leaves. A function with
    // several result words (NVR 1.7) has `width` above 1 and one register per
    // word in operands[other, other + width) (`a` is the first): every word is
    // written to the caller's consecutive result slots, flags set. A Call to
    // such a function leaves its words in the slots from `dst` on.
    Return,
    // A dispatch block's exit: the exit dispatch_tables[index] selects for
    // the tag in register `a` (the table's default when no entry has the
    // tag); pc = operands[other + exit]. Never fails.
    Dispatch,
    // Function programs only. The state operation of exits[index] on
    // arguments operands[other, other + width) that allocates, grows, frees,
    // builds text, or calls a kernel: `block` commits (the block's Stores came
    // before this op), is one step, and the reference state operation runs
    // after it. A fault is the run's trap in place (the block's step is
    // charged, the frame stays at `block`), never a deoptimization. The
    // result goes into slot register `dst` (absent for none) and the program
    // continues at label `target`, the exit's resume block.
    Helper,
    // Function programs only: pc = target when this run serves requests of
    // import `index` in place, other when it does not. The first op of a host
    // exit's code, before anything of the block commits; `other` holds a
    // Deopt, so a run that does not is as it was without the pair. Only
    // native code serves requests (tier 3): the region interpreter always
    // goes to `other`. Never fails.
    HostReady,
    // Function programs only, dominated by its HostReady. The host request of
    // exits[index] on arguments operands[other, other + width): `block`
    // commits (the block's Stores came before this op) and is one step, the
    // run's service answers, and pc = target with the answer in `dst`
    // (absent for a void type) when the request succeeded, else pc = `b` with
    // the error in `a` (absent likewise). `dst` and `a` are temporaries,
    // which the Stores of the two continuations put into their slots. A fault
    // is the run's trap in place, as a Helper's.
    Host,
};

// Op flags.
inline constexpr std::uint8_t completes = 1;  // Jump, Leave: the block committed, one step
inline constexpr std::uint8_t defines = 2;    // Lift into a slot register: its slot is initialized

struct Op {
    Code code = Code::Deopt;
    std::uint8_t width = 0;
    std::uint8_t flags = 0;
    std::uint32_t dst = 0;
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    std::uint32_t target = 0;
    std::uint32_t other = 0;
    std::uint32_t block = 0;
    std::uint32_t index = 0;
};

struct GatherBit {
    std::uint32_t reg;
    std::uint32_t bit;
};

// The most blocks, and polls, any path from a checkpoint takes before it
// reaches the next checkpoint or leaves the region.
struct Checkpoint {
    std::uint32_t block = 0;
    std::uint64_t steps = 0;
    std::uint64_t polls = 0;
};

struct Region {
    std::uint32_t function = 0;
    std::uint32_t entry = 0;
    // The image blocks of the region; blocks[0] is the entry.
    std::vector<std::uint32_t> blocks;
    // Register r < slots.size() caches frame slot slots[r].
    std::vector<std::uint32_t> slots;
    // Slot registers the region may write, written back (with their
    // initialized flags) whenever it ends or deoptimizes.
    std::vector<std::uint32_t> written;
    // Slot registers read before any write on some path from the entry:
    // they must be initialized when the region is entered.
    std::vector<std::uint32_t> entry_reads;
    struct Constant {
        std::uint32_t reg;
        std::uint32_t index;
        std::uint8_t width;
    };
    // Registers loaded at entry from the constant pool, masked to `width`.
    std::vector<Constant> constants;
    // Registers loaded at entry with a value known when the region was
    // compiled (a lifted block's constant operations).
    std::vector<std::pair<std::uint32_t, std::uint64_t>> immediates;
    // Slot registers whose value must fit in `width` bits at entry, as
    // every value of the slot's type does; the region is not entered
    // otherwise. The optimizer relies on it to drop masks.
    std::vector<std::pair<std::uint32_t, std::uint8_t>> entry_canonical;
    std::uint32_t register_count = 0;
    std::vector<Op> code;
    std::vector<lift::Instruction> instructions;
    std::vector<GatherBit> gathers;
    std::vector<std::uint32_t> operands;
    std::vector<const nvr::Exit*> exits;
    std::vector<Checkpoint> checkpoints;
    bool uses_float = false;
    // Whether the function has an EnterRegion exit (NVR 1.7), lifted or not:
    // a frame of it may own storage regions, which its return releases.
    bool enters_region = false;
    // Whether a Return of the function may find a storage region or a class
    // hook event of its frame open (returns_in_region).
    bool returns_open = false;
    // Overflow checks removed by the region's range analysis (each proven
    // never to fail; the image keeps them).
    std::uint32_t eliminated_checks = 0;

    // A function program (docs: wo2g design, "Function programs"): every
    // block of the function, entered at any of `entries`. Register r below
    // the function's slot count is frame slot r of the running frame itself
    // (no load at entry, no write-back); the other registers are
    // temporaries, constants and immediates, held per run and program.
    bool program = false;
    // A number the cache gives each program, unique in the cache: the index
    // of the run's register image of the program.
    std::uint32_t program_id = 0;
    std::uint32_t parameter_count = 0;
    struct Entry {
        std::uint32_t block = 0;
        std::uint32_t label = 0;
        // Slots read before any write on some path from this entry: they
        // must be initialized when the program is entered here.
        std::vector<std::uint32_t> reads;
        // Slots that such a path reads too, but that no run reads unset from
        // here (Compiler::analyse_unset_reads): every frame that arrives here
        // without the slot goes on along paths that write it first, because of
        // a constant another slot has (the arm a match chose). The program is
        // entered whether or not they are initialized. One that is must fit
        // its width as a read does, one that is not is zero for the program
        // (clear_unset_slots). Ascending, and disjoint from `reads`.
        std::vector<std::uint32_t> unset;
        // With NEURA_TIER3_VERIFY, what the analysis found the frames that
        // arrive here to have in Region::tracked, one vector for each
        // combination, in that order (no_value where it knows nothing, or where
        // nothing reads the slot before it is written).
        std::vector<std::vector<std::uint64_t>> arrivals{};
        // By slot, what every frame that arrives at this block has of the
        // slot's initialized flag (Builder::analyse_flags): 0 or 1 when the
        // flag is that on every path from block 0, a number above 1 shared by
        // the slots whose flags are equal on every path and that are all dead
        // or all live at the block (FrameLiveness), and `flag_unknown`
        // when no such fact is proven (including every slot when the
        // analysis gives up). A sparse frame can have 0 for a dead slot
        // whatever the fact says. Empty for a region that is not a program.
        std::vector<std::uint32_t> flags{};
        // A back edge in the function program reaches this entry.
        bool loop_header = false;
    };
    static constexpr std::uint32_t flag_unknown = 0xFFFFFFFFU;
    // Ascending by block.
    std::vector<Entry> entries;
    // What Entry::arrivals describes: a slot's initialized flag, or the value
    // of a slot that decides an exit. Empty where the analysis did not run or
    // gave up.
    struct Tracked {
        std::uint32_t slot = 0;
        bool flag = false;
    };
    static constexpr std::uint64_t no_value = ~std::uint64_t{0};
    std::vector<Tracked> tracked;
    // With NEURA_TIER3_VERIFY, whether check_unset_reads followed every
    // combination of this program (a refuted program aborts the process), or
    // gave up and proved nothing. None where there was nothing to check.
    enum class UnsetCheck : std::uint8_t { None, Agreed, GaveUp };
    UnsetCheck unset_check = UnsetCheck::None;
    // The label of every block (by image block; 0xFFFFFFFF for a block the
    // program does not hold, which only the program of a loop lacks).
    std::vector<std::uint32_t> block_labels;
    // Lanes of each slot's type, at most 64: a slot that an entry reads must
    // fit them when the program is entered there from the dispatcher
    // (Entry::reads; every path of the program writes another slot before it
    // reads it).
    std::vector<std::uint8_t> slot_widths;
    struct DispatchTable {
        std::vector<std::pair<std::uint64_t, std::uint32_t>> exits;
        std::uint32_t fallback = 0;
    };
    std::vector<DispatchTable> dispatch_tables;
    // Blocks compiled as a deoptimization because tier 1 does not run them
    // lifted, wired or empty.
    std::uint32_t stubs = 0;

    // The entry of `block`, or null.
    const Entry* entry_at(std::uint32_t block) const;
};

// Whether a state operation runs inside a region: one that only reads or
// writes existing heap or global storage, never allocates, grows, frees, or
// builds text, and calls no kernel. A region calls the executor's own
// state-operation code for it, with the same checks and traps. The component
// operations of collections of aggregates (NVR 1.7) are among them, and so are
// the length and version reads of such a collection; the operations that
// allocate, append or remove on one are not (a program runs them as helpers).
bool inline_state_operation(const nvr::Exit& exit);

// Whether `exit` is a scheduler operation that only reads what the running
// task inherited from its scopes: it has no arguments, cannot fail, parks and
// wakes nobody, and leaves every queue as it is. A function program runs it as
// a helper, like a state operation.
bool scheduler_read(const nvr::Exit& exit);

// Whether a program can make the scheduler operation before its block commits,
// without a poll or a task switch (Code::State). Which of these it does make
// so also depends on the types of the values.
bool task_operation_in_place(const nvr::Exit& exit);

// Whether `exit` moves a value through a channel or takes a received one. It
// can fail, wake another task and, when it waits, park its own: a function
// program runs it as a helper that ends the activation when the task parks,
// and starts a new checkpoint after it, since a woken task ends the time in
// which the quantum does not count.
bool channel_transfer(const nvr::Exit& exit);

// Whether every slot that `entry` of the function program `program` reads is
// initialized in the frame and fits its width (Region::slot_widths), and every
// slot of Entry::unset that is initialized fits its own: what the dispatcher
// checks before it enters the program there, at tier 2 and in native code.
inline bool entry_reads_hold(const Region& program, const Region::Entry& entry, const std::uint64_t* slots,
                             const std::uint8_t* initialized) {
    const auto fits = [&](const std::uint32_t slot) {
        const auto width = program.slot_widths[slot];
        return width >= 64 || (slots[slot] >> width) == 0;
    };
    return std::ranges::all_of(entry.reads, [&](const std::uint32_t slot) { return initialized[slot] != 0 && fits(slot); }) &&
           std::ranges::all_of(entry.unset, [&](const std::uint32_t slot) { return initialized[slot] == 0 || fits(slot); });
}

// Gives the slots of Entry::unset that the frame has uninitialized the word
// zero. A frame that native code pushed holds there what the stack held before
// (tier3_emit.cpp, inline_push), such as a handle that has since been reused
// or a word too wide for the slot. Nothing reads the word of an uninitialized
// slot, so the write is seen by nobody; the program may carry the word along
// and move an operation on it to where it runs before the slot is written.
inline void clear_unset_slots(const Region::Entry& entry, std::uint64_t* slots, const std::uint8_t* initialized) {
    for (const auto slot : entry.unset) {
        if (initialized[slot] == 0) slots[slot] = 0;
    }
}

#ifndef NEURA_WASM_RUNTIME
// Looks for a run that refutes an Entry::unset of the program `region`, by
// another road than the analysis that made it (tier2_unset_check.cpp): it
// follows the image's blocks forwards from block 0 with the constants the
// slots hold, choosing exits with the reference evaluator, and looks at every
// read. `leaves` says that the program does not run on through an exit of a
// block (with a null exit: does not run the block).
struct UnsetReadCheck {
    // More combinations than it follows: neither proven nor refuted.
    bool gave_up = false;
    // A read of a slot that is not set, in block `block` of a run that passed
    // the entry at `entry` with the slot unset.
    bool refuted = false;
    std::uint32_t entry = 0;
    std::uint32_t block = 0;
    std::uint32_t slot = 0;
};
UnsetReadCheck check_unset_reads(const nvr::Image& image, const Region& region,
                                 const std::function<bool(std::uint32_t block, const nvr::Exit* exit)>& leaves);
#endif

// How tier 1 runs a block, as region formation needs it.
struct BlockForm {
    enum class Kind : std::uint8_t { None, Lifted, Wired, Empty };
    Kind kind = Kind::None;
    const lift::LoweredBlock* lifted = nullptr;
    // Not yet settled (the block may still be lifted later).
    bool pending = false;
};

struct Formation {
    std::shared_ptr<const Region> region;
    // Why no region was formed, for the statistics.
    std::string reason;
    // Blocks the region would have reached that are not settled yet.
    bool pending = false;
};

// Forms and compiles the region of `function` entered at `entry`: the
// blocks reachable from it through continue exits and inline state
// operations whose tier-1 form is lifted, wired, or empty, at most
// `max_blocks` of them. No region when the entry has no exit that stays in
// the region.
Formation form_region(const nvr::Image& image, std::uint32_t function, std::uint32_t entry,
                      const std::function<BlockForm(std::uint32_t block)>& form, std::size_t max_blocks = 128);

// Forms and compiles the function program of `function` (Region::program):
// every block, each compiled with its tier-1 form, its calls and returns
// as Call and Return ops (as deoptimizations when `checkable`, the region
// check of NEURA_TIER_CHECK=1, is on). No program, with the reason, when a
// block is not lifted, wired or empty (pending: one is not settled yet), or
// an exit is one a program cannot run yet. With `channels_wait` a send or a
// receive is expected to wait each time, and none is tried in place.
Formation form_program(const nvr::Image& image, std::uint32_t function,
                       const std::function<BlockForm(std::uint32_t block)>& form, bool checkable,
                       bool channels_wait = false);

// The function program of `loop`, some blocks of `function`: it leaves where
// an exit goes on at another block, and its calls and returns are
// deoptimizations. It can be entered at the heads of its loops.
Formation form_loop(const nvr::Image& image, std::uint32_t function, std::span<const std::uint32_t> loop,
                    const std::function<BlockForm(std::uint32_t block)>& form);

// A readable listing of a region program, for tests and debugging.
std::string describe(const Region& region);

// Whether some path through the blocks of `function` reaches a Return with a
// storage region open that the frame entered (NVR 1.7). A ReleaseRegion ends
// the region whose EnterRegion last wrote the slot it reads, and those entered
// after it; where that is not certain, the answer is that a Return may.
bool returns_in_region(const nvr::Image& image, const nvr::Function& function);

} // namespace neura::nvm::tier2
