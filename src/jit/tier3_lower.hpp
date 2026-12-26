#pragma once

#include "jit/gather_runs.hpp"
#include "jit/mir.hpp"
#include "lift/lowered_block.hpp"
#include "nvm/tier3.hpp"

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace neura::jit::native {

// The lowering of tier 3 (tier3_lower.cpp): the IR of a native program as
// machine IR for the register allocator, and what the emitter
// (tier3_emit.cpp) needs to turn each machine instruction into code.

// Why a function cannot be lowered; the program then stays on the program
// interpreter with this reason.
struct LoweringError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// What one machine instruction does. mir::Inst::opcode is the index of its
// Step in Lowered::steps.
enum class Kind : std::uint8_t {
    Const,           // defs[0] = imm
    RunConst,        // defs[0] = run constant `index`, masked to `width`
    EntryLoad,       // defs[0] (any location) = frame slot `index`
    EntryFlag,       // defs[0] = the initialized flag of slot `index`
    CounterAdd,      // C (r12) += imm
    Lift,            // the IR Lift `inst` (LiftShape)
    Mask,            // defs[0] = uses[0] & mask(width)
    Gather,          // defs[0] = the lanes of `runs[i]` of uses[i], for each i, from lane 0
    Budget,          // deoptimizes when C + imm > room
    SwitchCheck,     // deoptimizes when uses[0] >= imm
    Guard,           // deoptimizes when uses[0] & 1 is 0
    GuardCompare,    // deoptimizes when the integer compare Lift `inst` does not hold
    StateCall,       // inline state operation exits[index] of the uses
    Take,            // defs[0] = the task's pending scalar of type index, consuming it on success
    CheckReference,  // reference check of uses[0] against type `index`
    WriteBack,       // writes the physical frame from frame state `state`
    Helper,          // R3 helper exits[index] of the uses
    Call,            // function imm through exits[index] of the uses
    Return,          // returns uses[0] (or nothing) and `index` more words, which follow it in the uses
    Leave,           // ends at block imm of the innermost frame
    Deopt,           // deoptimizes to frame state `state`
    Branch,          // uses[0] & 1: succs[0], else succs[1]
    CompareBranch,   // the compare Lift `inst`: succs[0] when it holds, else succs[1]
    Switch,          // succs[uses[0]], of imm successors
    Dispatch,        // dispatch_tables[imm] on uses[0]
    // Heap access (the IR's heap operations, src/nvm/tier3.hpp); a check
    // deoptimizes to `state` for `reason`.
    Lookup,          // defs[0] = the entry of handle uses[0]; imm 1: nil gives 0
    CheckNotNil,     // deoptimizes when uses[0] is 0
    CheckKind,       // deoptimizes unless entry uses[0] (0 passes) passes type test `index`
    CheckInit,       // deoptimizes unless field imm of entry uses[0] is initialized
    CheckIndex,      // deoptimizes unless uses[0] < uses[1] (or the constant b_value)
    CheckGlobalInit, // deoptimizes unless global imm is initialized
    TestKind,        // defs[0] = whether entry uses[0] is not 0 and passes type test `index`
    LoadTag,         // defs[0] = the type word of entry uses[0]
    LoadField,       // defs[0] = field imm of entry uses[0]; index: extra flag words, or none
    LoadLength,      // defs[0] = the count word of entry uses[0]
    LoadData,        // defs[0] = the data pointer of entry uses[0]
    LoadStorage,     // defs[0] = the storage width of entry uses[0]
    LoadElement,     // defs[0] = element uses[1] of data uses[0] at storage uses[2]; imm: the declared width
    LoadVersion,     // defs[0] = the version of list entry uses[0]
    LoadGlobal,      // defs[0] = global imm
    Select,          // defs[0] = uses[1 + uses[0]]
    StoreField,      // field imm of entry uses[0] = uses[1]; index as LoadField
    StoreElement,    // element uses[1] of data uses[0] at storage uses[2] = uses[3]; imm: the declared width
    StoreGlobal,     // global imm = uses[0]
    Widen,           // the set_element helper on uses[0..2] (in rsi, rdx, rcx)
    // Inline allocation and append (design 6.7, 6.8): exits[index] inline,
    // else its helper, after writing the frame back from `state`. uses: the
    // `arguments` helper arguments, then the write-back's values.
    AllocObject,     // defs[0] = a new object of imm fields (layout: the exit's immediate)
    Append,          // the list entry uses[0] gets uses[1]; `checked`: the value may not fit the storage
    // Floats (design 7). A float value of binary32 or binary64 lives in an
    // XMM register. A raw binary32 word can retain bits above its numeric lane.
    Convert,         // defs[0] = uses[0] moved to the other register file (`width` 32: the low 32 bits)
    KernelLoad,      // defs[0] = the context's K
    KernelAdd,       // defs[0] = uses[0] + imm (K, in a function with inline kernels)
    Canon,           // defs[0] = uses[0] with a NaN of `width` bits replaced by the canonical NaN; `settles`:
                     // the store of uses[1] at uses[2] (and uses[3]) again if that is a NaN
    Sqrt,            // defs[0] = the binary64 square root of uses[0]; canonical unless `checked` is false
    Abs,             // defs[0] = uses[0] with the sign bit of `width` bits cleared
    RotateRight,     // defs[0] = ror(uses[0], imm) at `width` bits (32 or 64)
    AndNot,          // defs[0] = ~uses[0] & uses[1] (Features::bmi)
    ResultWord,      // defs[0] = the context's result word imm (a word after the first of a multi-word result)
    TextEqual,       // defs[0] = 1 iff checked Text entries uses[0] and uses[1] have identical bytes
    PureKernel,      // defs[0] = kernel imm of the kernel table on uses[1..] (budget uses[0] = K, P=index)
    TextKernel,      // defs[0] = inline pure text kernel imm on checked Text entry uses[0] (budget uses[1], P=index)
    FastOp,          // defs[0] = fast non-throwing allocating helper imm, falling back to exits[index] slow path
    // defs[0] (in the register of uses[0], the counter) = the counter plus the lesser of its distance to
    // uses[1] at `width` bits and 1 + ((room - C - imm) >> index); uses[2]: K, in a function with inline kernels
    LoopBound,
    HostReady,       // defs[0] = whether the run serves import `index` in place
    FrameEnter,      // the imm cells of an inlined frame onto the live cells and the peak, or its stub
    FrameLeave,      // the imm cells of an inlined frame off the live cells
    // defs[0] = the index after the turns of a copy loop (Op::TextRun) from uses[0] to uses[1], which append the
    // bytes of text entry uses[3] to list entry uses[2]; uses[4]: K, in a function with inline kernels; imm: its
    // run_spec, index: its P. Its charge goes onto the counter register.
    TextRun,
    // defs[0] = the byte (imm: a byte_spec) that the turns from uses[1] to uses[0] leave of text entry uses[2], or
    // uses[3] when there were none
    RunByte,
};

struct Step {
    Kind kind = Kind::Const;
    // The IR instruction it comes from.
    std::uint32_t inst = nvm::tier3::none;
    // TextRun: the bytes of the text constant it appends (the function's
    // literals), when the text is one; its uses are the index, the list and K.
    const std::string* literal = nullptr;
    // TextRun: its end is the length of its text.
    bool to_length = false;
    // The frame state a stub materializes or a write-back writes.
    std::uint32_t state = nvm::tier3::none;
    // Why its stub deoptimizes (an nvm::tier3::Reason).
    std::uint8_t reason = 0;
    std::uint64_t imm = 0;
    std::uint32_t index = 0;
    std::uint8_t width = 0;
    // Lift and CompareBranch: the static widths of the operands (their IR
    // types) and the constant second operand, when it is one.
    std::uint8_t a_width = 64;
    std::uint8_t b_width = 64;
    bool b_constant = false;
    std::uint64_t b_value = 0;
    // CompareBranch: the bits of its use that the compare looks at, where it
    // compares them with 0 (Lowering::match_bit_test); otherwise 0.
    std::uint64_t test = 0;
    // Lift: whether the operation is checked. An unchecked Multiply, Negate,
    // Divide, Remainder, ShiftLeft, ShiftRight, Index or ConvertInteger (the
    // passes proved that lift::evaluate reports no failure for its operands)
    // computes evaluate's result only.
    bool checked = true;
    // Lift of a checked Index whose failure the CheckIndex that reads it
    // reports (Lowering::sign_checked_by_bounds): its result is the operand
    // sign-extended to 64 bits, which no length exceeds when it is negative.
    bool sign_index = false;
    // StoreField, StoreElement, Append: whether the written field/element can hold a reference.
    bool ref_write = false;
    // LoadElement reads the data and storage directly from the entry.
    bool from_entry = false;
    // StoreField: a prior check, store or the allocation itself sets the bit.
    bool initialized = false;
    // Gather: one run of lanes for each use (gather_runs.hpp).
    std::vector<GatherRun> runs;
    // AllocObject, Append: the uses that are the helper's arguments (the
    // write-back's values follow them).
    std::uint32_t arguments = 0;
    // Canon: the IR's Unsettled store it settles, or none.
    std::uint32_t settles = nvm::tier3::none;
    // Append of an aggregate element: its words, the arguments after the list.
    std::uint32_t words = 0;
    // AllocObject, Append inside inlined code: the slow path stores the
    // values of every level of `state` (its state uses) and materializes the
    // frames instead of writing the physical frame back.
    bool inlined = false;
    // The SSA values the frame state names, each with the index of the state
    // use (mir::Inst::state_uses) that holds it: several values can be one
    // virtual register.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> state_values;
    // Lift: the values of the frame state that are the first operand, whose
    // register the result has taken (undo_on_overflow). The stub makes the
    // operand again from the result and the second operand, which is state
    // use `undo_with`, or b_value.
    std::vector<std::uint32_t> undone;
    std::uint32_t undo_with = nvm::tier3::none;
    // The values of the frame state (a check's or a write-back's) whose bits
    // are known: (SSA value, bits). They have no state use.
    std::vector<std::pair<std::uint32_t, std::uint64_t>> state_constants;
};

struct Lowered {
    mir::Function function;
    std::vector<Step> steps;
    // By machine block: whether a loop starts there (its code is aligned).
    std::vector<bool> loop_head;
    // The machine blocks in the order of their code: that of `function`, but
    // an edge that leaves a loop comes behind them all where the loop goes on
    // behind the edge, so that staying in the loop takes no jump over it.
    std::vector<std::uint32_t> code_order;
    // By IR entry (Function::entries): its machine block.
    std::vector<std::uint32_t> entry_blocks;
    // The largest argument array of a helper call, in words.
    std::uint32_t argument_words = 0;
    // By virtual register: 32 or 64 for a deferred float value (Function::
    // frame_canon), which a move into its frame slot stores with the
    // canonical NaN of that format in place of a NaN; 0 otherwise.
    std::vector<std::uint8_t> canon_vreg;
    // The texts of the joins of more than four that are made inline.
    std::uint32_t long_join_texts = 0;
};

// How many texts the joins of more than four of one piece of code may take
// together to be made inline (tier3_emit's concat_text). A text costs such a
// join about 250 bytes, so they are at most a sixteenth of max_code_bytes: a
// function with more of them keeps calls, and with them its native code.
inline constexpr std::uint32_t max_long_join_texts = 256;

// The code of one unit: the blocks the IR entries `entries` reach, entered
// at those entries. `long_join_texts` is the unit's share of the texts above.
Lowered lower(const nvm::tier3::Function& function, const std::vector<std::uint32_t>& entries,
              std::uint32_t long_join_texts = max_long_join_texts);

// `x = x + y` in place. The state of a checked add or subtract names the old
// x, so that the result would need a register of its own and a move, in a loop
// often one on its back edge. The wrapped result and y still determine x: the
// state gives it up, and the overflow's stub computes it (Emitter::stub). An x
// that is read later is live without the state. Runs before the allocator.
void undo_on_overflow(const nvm::tier3::Function& function, Lowered& lowered);

// The entries of a function, in units each of whose code the allocator can
// take: every entry is a unit of its own (the first is entry 0), so that the
// code of entry 0 knows the initialized flags of a fresh frame, and the
// allocator takes no loop entered other than at its header.
std::vector<std::vector<std::uint32_t>> entry_units(const nvm::tier3::Function& function);

// Whether one conversion instruction makes the float of an integer from its own
// register: no sign to extend, and no unsigned value of 2^63 or more.
bool converts_in_place(const lift::Instruction& in, const Step& step);

// How a Lift (or the compare of a CompareBranch) is compiled: where its
// operands are, where its result goes, and what it needs besides.
struct LiftShape {
    enum class Use : std::uint8_t {
        None,
        Register,
        // Encoded as an immediate (Step::b_value): no machine operand.
        Immediate,
        Rax,
        Rcx,
    };
    enum class Def : std::uint8_t { None, Register, SameAsA, Rax, Rdx };
    Use a = Use::Register;
    Use b = Use::None;
    Def def = Def::Register;
    // The register file of the operands and the result: an XMM register for
    // a float of binary32 or binary64 (section 7.1), else a general one.
    bool a_xmm = false;
    bool b_xmm = false;
    bool def_xmm = false;
    // b may be in memory (a stack or frame slot) instead of a register.
    bool b_memory = false;
    std::uint8_t temps = 0;
    std::uint8_t xmm_temps = 0;
    std::uint64_t clobbers = 0;
    // The reference code through the evaluate helper (an operation the code
    // generator does not compile inline).
    bool evaluate = false;
};

// The shape of `in` given the step's operand widths and constant.
LiftShape lift_shape(const lift::Instruction& in, const Step& step);

// Whether a division or remainder by the constant `value` is compiled without
// a divide instruction: by zero (it always fails), and unsigned by a power of
// two, or signed by 1, -1 or a positive power of two (of its width).
bool constant_divisor(const lift::Instruction& in, std::uint64_t value);

// A divisor d that is no power of two, of a dividend x of at most 32 bits:
// the quotient is x * multiplier >> shift, in 64 bits, and one more for a
// negative x. The multiplier is 2^shift / d rounded up, (2^shift + excess) / d.
// The quotient is right while |x| * excess < 2^shift: the product, over
// 2^shift, is then off from x / d by less than 1 / d.
struct ShortReciprocal {
    std::uint64_t divisor;
    std::uint64_t multiplier;
    unsigned shift;
};
std::optional<ShortReciprocal> short_reciprocal(const lift::Instruction& in, const Step& step);

// The arity of a lifted instruction (0, 1 or 2).
unsigned lift_arity(const lift::Instruction& in);

// Whether a 64-bit operation can take `value` as a sign-extended 32-bit
// immediate.
inline bool simm32(std::uint64_t value) {
    const auto v = static_cast<std::int64_t>(value);
    return v >= INT32_MIN && v <= INT32_MAX;
}

} // namespace neura::jit::native
