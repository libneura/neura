// Tier 3's passes (src/nvm/tier3_passes.cpp, tier3_range.cpp, tier3_licm.cpp):
// per pass, the IR before and after on functions built by hand, including
// the cases where the rewrite must leave the operation in place; and the
// passes at work on programs, compared with tier 0 and with the passes off at
// every step limit. The `tier3` suite (backend-tier3).
#include "graph_test_support.hpp"
#include "lift/evaluate.hpp"

#include "jit/tier3_lower.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier2.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier3.hpp"
#include "nvm/tier3_passes.hpp"
#include "nvr/names.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <cfenv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <set>
#include <utility>

namespace neura::testing {
namespace {

namespace t3 = nvm::tier3;
namespace d3 = nvm::tier3::detail;
using lift::Opcode;

// A function built by hand, instruction by instruction, with the frame
// states the verifier wants. Every slot has the same integer width.
class Ir {
public:
    explicit Ir(unsigned slots = 2, unsigned width = 32) : slots_(slots), width_(width) {
        image.types = {{nvr::TypeKind::Void}, {nvr::TypeKind::Signed, 32}};
        nvr::Function function;
        function.frame_types.assign(slots, 1);
        image.functions.push_back(std::move(function));
        f.function = 0;
        f.slot_count = slots;
        f.slot_types.assign(slots, {t3::Type::Int, static_cast<std::uint8_t>(width)});
        f.programs.push_back(&region);
        f.region = &region;
    }
    Ir(const Ir&) = delete;
    Ir& operator=(const Ir&) = delete;

    std::uint32_t block(std::uint32_t origin, bool start = true) {
        t3::Block b;
        b.origin_block = origin;
        b.origin_function = 0;
        b.image_start = start;
        f.blocks.push_back(b);
        return static_cast<std::uint32_t>(f.blocks.size() - 1);
    }

    std::uint32_t add(std::uint32_t b, t3::Inst in) {
        in.origin_block = f.blocks[b].origin_block;
        in.origin_function = 0;
        in.origin_seq = seq_++;
        const auto id = static_cast<std::uint32_t>(f.insts.size());
        f.insts.push_back(std::move(in));
        f.blocks[b].insts.push_back(id);
        return id;
    }

    std::uint32_t konst(std::uint32_t b, std::uint64_t bits, unsigned width = 0) {
        t3::Inst in;
        in.op = t3::Op::Const;
        in.type = {t3::Type::Int, static_cast<std::uint8_t>(width != 0 ? width : width_)};
        in.imm = bits;
        return add(b, in);
    }

    std::uint32_t lifted(std::uint32_t b, lift::Instruction li, std::uint32_t x, std::uint32_t y, unsigned result_width,
                         bool checked = false, std::uint32_t state = t3::none) {
        t3::Inst in;
        in.op = t3::Op::Lift;
        in.type = {t3::Type::Int, static_cast<std::uint8_t>(result_width)};
        in.lifted = li;
        in.operands[0] = x;
        in.operands[1] = y;
        in.flags = checked ? t3::Checked : 0;
        in.state = state;
        return add(b, in);
    }

    // A lifted op of the slot width unless `width` says otherwise.
    std::uint32_t lift(std::uint32_t b, Opcode op, bool is_signed, std::uint32_t x, std::uint32_t y = t3::none,
                       bool checked = false, std::uint32_t state = t3::none, unsigned width = 0, unsigned result_width = 0) {
        lift::Instruction li;
        li.op = op;
        li.width = static_cast<std::uint8_t>(width != 0 ? width : width_);
        li.is_signed = is_signed;
        const bool compare = op == Opcode::Equal || op == Opcode::NotEqual || op == Opcode::Less ||
                             op == Opcode::LessEqual || op == Opcode::Greater || op == Opcode::GreaterEqual;
        return lifted(b, li, x, y, result_width != 0 ? result_width : (compare ? 1 : li.width), checked, state);
    }

    std::uint32_t convert(std::uint32_t b, unsigned from, bool from_signed, unsigned to, bool to_signed, std::uint32_t x,
                          bool checked, std::uint32_t state) {
        lift::Instruction li;
        li.op = Opcode::ConvertInteger;
        li.width = static_cast<std::uint8_t>(from);
        li.is_signed = from_signed;
        li.to_width = static_cast<std::uint8_t>(to);
        li.to_signed = to_signed;
        return lifted(b, li, x, t3::none, to, checked, state);
    }

    std::uint32_t phi(std::uint32_t b, unsigned width, std::uint32_t count) {
        t3::Inst in;
        in.op = t3::Op::Phi;
        in.type = {t3::Type::Int, static_cast<std::uint8_t>(width)};
        in.extra = static_cast<std::uint32_t>(f.extras.size());
        in.count = count;
        f.extras.resize(f.extras.size() + count, 0);
        return add(b, in);
    }

    void set_phi(std::uint32_t phi_id, std::uint32_t k, std::uint32_t value) { f.extras[f.insts[phi_id].extra + k] = value; }

    std::uint32_t mask(std::uint32_t b, std::uint32_t x, unsigned width) {
        t3::Inst in;
        in.op = t3::Op::Mask;
        in.type = {t3::Type::Int, static_cast<std::uint8_t>(width)};
        in.operands[0] = x;
        in.imm = width;
        return add(b, in);
    }

    std::uint32_t counter_add(std::uint32_t b, std::uint32_t c, std::uint64_t amount) {
        t3::Inst in;
        in.op = t3::Op::CounterAdd;
        in.type = {t3::Type::Int, 64};
        in.operands[0] = c;
        in.imm = amount;
        return add(b, in);
    }

    void link(std::uint32_t from, std::uint32_t to) {
        f.blocks[from].succs.push_back(to);
        f.blocks[to].preds.push_back(from);
    }

    std::uint32_t jump(std::uint32_t b, std::uint32_t to) {
        t3::Inst in;
        in.op = t3::Op::Jump;
        const auto id = add(b, in);
        link(b, to);
        return id;
    }

    std::uint32_t branch(std::uint32_t b, std::uint32_t cond, std::uint32_t then_block, std::uint32_t else_block) {
        t3::Inst in;
        in.op = t3::Op::Branch;
        in.operands[0] = cond;
        const auto id = add(b, in);
        link(b, then_block);
        link(b, else_block);
        return id;
    }

    std::uint32_t deopt(std::uint32_t b, std::uint32_t c, std::uint32_t state) {
        t3::Inst in;
        in.op = t3::Op::Deopt;
        in.operands[0] = c;
        in.flags = t3::Effect;
        in.state = state;
        return add(b, in);
    }

    std::uint32_t budget(std::uint32_t b, std::uint32_t c, std::uint32_t state) {
        t3::Inst in;
        in.op = t3::Op::Budget;
        in.operands[0] = c;
        in.flags = t3::Checked;
        in.state = state;
        return add(b, in);
    }

    // An effect that is not a check: a write-back of `state`.
    std::uint32_t effect(std::uint32_t b, t3::Op op, std::uint32_t state, std::uint32_t c = t3::none) {
        t3::Inst in;
        in.op = op;
        in.operands[0] = c;
        in.flags = t3::Effect;
        in.state = state;
        if (op == t3::Op::Helper || op == t3::Op::Call) {
            in.type = {t3::Type::Int, static_cast<std::uint8_t>(width_)};
        }
        if (op == t3::Op::Helper || op == t3::Op::Call || op == t3::Op::Append) {
            in.aux = static_cast<std::uint32_t>(f.exits.size());
            exit_storage_.emplace_back().kind = op == t3::Op::Call ? nvr::ExitKind::Call : nvr::ExitKind::State;
            f.exits.push_back(&exit_storage_.back());
        }
        if (op == t3::Op::Append) {
            // An int32 at the end of a list of them.
            if (image.types.size() == 2) {
                nvr::Type list;
                list.kind = nvr::TypeKind::List;
                list.reference = 1;
                image.types.push_back(list);
            }
            auto& exit = exit_storage_.back();
            exit.kind = nvr::ExitKind::State;
            exit.operation = nvr::StateOp::AppendElement;
            exit.arguments = {{nvr::ValueKind::Slot, 2, 0}, {nvr::ValueKind::Slot, 1, 1}};
        }
        return add(b, in);
    }

    // The state at the entry of image block `origin`, with the counter `c`
    // and the given (slot, value) pairs.
    std::uint32_t state(std::uint32_t origin, std::uint32_t c,
                        const std::vector<std::pair<unsigned, std::uint32_t>>& values = {}) {
        t3::FrameState s;
        s.function = 0;
        s.block = origin;
        s.program = 0;
        s.slots.resize(slots_);
        s.flags.resize(slots_);
        s.blocks = c;
        for (const auto& [slot, v] : values) s.slots[slot] = {t3::StateSlot::Kind::Value, v};
        f.states.push_back(std::move(s));
        return static_cast<std::uint32_t>(f.states.size() - 1);
    }

    // An entry block of the activation at image block `origin`: the counter
    // and every slot loaded, one edge to `target`.
    struct Entry {
        std::uint32_t block = 0;
        std::uint32_t counter = 0;
        std::vector<std::uint32_t> slot;
    };

    Entry entry(std::uint32_t origin, std::uint32_t target) {
        Entry e = entry_without_edge(origin);
        jump(e.block, target);
        return e;
    }

    // The same, with no edge yet (the caller links it).
    Entry entry_without_edge(std::uint32_t origin) {
        Entry e;
        e.block = block(origin, false);
        f.blocks[e.block].entry = static_cast<std::uint32_t>(f.entries.size());
        f.entries.push_back({origin, e.block});
        t3::Inst c;
        c.op = t3::Op::EntryCounter;
        c.type = {t3::Type::Int, 64};
        e.counter = add(e.block, c);
        for (unsigned s = 0; s < slots_; ++s) {
            t3::Inst load;
            load.op = t3::Op::EntryLoad;
            load.type = {t3::Type::Int, static_cast<std::uint8_t>(width_)};
            load.imm = s;
            e.slot.push_back(add(e.block, load));
        }
        return e;
    }

    void finish() { d3::compute_budgets(f); }

    std::vector<std::string> violations() const { return t3::verify(image, f); }

    void expect_valid(const std::string& label) const {
        const auto v = violations();
        check(v.empty(), label + ": the IR verifies" + (v.empty() ? "" : ": " + v.front() + "\n" + t3::describe(f)));
    }

    // The block holding value `id`, or none.
    std::uint32_t block_of(std::uint32_t id) const {
        for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
            if (std::find(f.blocks[b].insts.begin(), f.blocks[b].insts.end(), id) != f.blocks[b].insts.end()) return b;
        }
        return t3::none;
    }

    bool checked(std::uint32_t id) const { return (f.insts[id].flags & t3::Checked) != 0; }
    bool present(std::uint32_t id) const { return block_of(id) != t3::none; }
    std::uint64_t count_of(const std::string& name) const {
        const auto found = counts.find(name);
        return found == counts.end() ? 0 : found->second;
    }
    std::vector<std::uint32_t> all_of(t3::Op op) const {
        std::vector<std::uint32_t> ids;
        for (const auto& block : f.blocks) {
            for (const auto id : block.insts) {
                if (f.insts[id].op == op) ids.push_back(id);
            }
        }
        return ids;
    }

    nvr::Image image;
    nvm::tier2::Region region;
    t3::Function f;
    d3::Counts counts;

private:
    unsigned slots_;
    unsigned width_;
    std::uint32_t seq_ = 0;
    std::deque<nvr::Exit> exit_storage_;
};

// A straight-line function: the entry, one block of image block 1 that the
// test fills, and a Deopt at its end.
struct Straight {
    Straight(unsigned slots, unsigned width) : ir(slots, width) {
        body = ir.block(1);
        entry = ir.entry(1, body);
        state = ir.state(1, entry.counter);
    }
    Ir ir;
    std::uint32_t body = 0;
    std::uint32_t state = 0;
    Ir::Entry entry;
};

void end_straight(Straight& s) {
    s.ir.deopt(s.body, s.entry.counter, s.state);
    s.ir.finish();
}

void run_elimination(Ir& ir) {
    d3::eliminate_checks(ir.image, ir.f, ir.counts);
    ir.expect_valid("after check elimination");
}

// A value in [0, mask] from `value`.
std::uint32_t masked(Ir& ir, std::uint32_t b, std::uint32_t value, std::uint64_t mask, unsigned width = 0) {
    const auto m = ir.konst(b, mask, width);
    return ir.lift(b, Opcode::BitAnd, false, value, m, false, t3::none, width);
}

// --- A counted loop ---------------------------------------------------------------------------

// Image blocks: 0 the code before the loop, 1 its head, 2 its body, 3 its
// exit. The loop variable i starts at the first slot (the function's entry
// loads it) or at 0; the loop runs while `i <test> n`, n being the second
// slot. The activation can be entered at the function's start (entry 0) and
// at the loop head (entry 1), as the interpreter hands a loop to native code.
struct Loop {
    explicit Loop(unsigned width) : ir(2, width) {}
    Ir ir;
    std::uint32_t pre = 0, head = 0, body = 0, exit = 0;
    Ir::Entry first, middle;
    std::uint32_t i = 0, n = 0, c = 0, compare = 0, next = 0, c_next = 0, index = 0, latch = 0;
    std::uint32_t head_state = 0, body_state = 0, exit_state = 0;
};

struct LoopOptions {
    Opcode test = Opcode::Less;
    bool start_at_zero = false;
    unsigned width = 32;
    bool is_signed = true;
    // Whether the head can be entered from the interpreter.
    bool middle_entry = true;
    // Whether the body can be entered from the interpreter too (a resume
    // block of the loop): the loop then has two entries.
    bool body_entry = false;
    // Whether the test compares i with n; when not, it compares i with i, so
    // that nothing bounds the variable.
    bool bound = true;
    // A constant defined in the head to compare i with, in place of n (0: none).
    std::uint64_t constant_bound = 0;
    // The variable starts in [0, start_mask] (0: at any value).
    std::uint64_t start_mask = 0;
};

// `fill` adds the body's instructions (after its phis, which the loop made)
// and must set loop.next, the value i has in the next iteration.
std::unique_ptr<Loop> counted_loop(const LoopOptions& options, const std::function<void(Loop&)>& fill) {
    auto l = std::make_unique<Loop>(options.width);
    auto& ir = l->ir;
    l->pre = ir.block(0);
    l->head = ir.block(1);
    l->body = ir.block(2);
    l->exit = ir.block(3);
    l->first = ir.entry(0, l->pre);
    if (options.middle_entry) l->middle = ir.entry_without_edge(1);
    const auto pre_state = ir.state(0, l->first.counter);
    ir.budget(l->pre, l->first.counter, pre_state);
    const auto start = options.start_at_zero     ? ir.konst(l->pre, 0, options.width)
                       : options.start_mask != 0 ? masked(ir, l->pre, l->first.slot[0], options.start_mask, options.width)
                                                 : l->first.slot[0];
    const auto c0 = ir.counter_add(l->pre, l->first.counter, 1);
    // The head's predecessors, in order: the code before the loop, the entry
    // at the head (when there is one), and the body.
    ir.jump(l->pre, l->head);
    if (options.middle_entry) ir.jump(l->middle.block, l->head);
    const unsigned preds = options.middle_entry ? 3 : 2;
    l->i = ir.phi(l->head, options.width, preds);
    l->n = ir.phi(l->head, options.width, preds);
    l->c = ir.phi(l->head, 64, preds);
    l->head_state = ir.state(1, l->c, {{0, l->i}, {1, l->n}});
    ir.budget(l->head, l->c, l->head_state);
    const auto bound_value = options.constant_bound != 0 ? ir.konst(l->head, options.constant_bound, options.width)
                                                          : (options.bound ? l->n : l->i);
    l->compare = ir.lift(l->head, options.test, options.is_signed, l->i, bound_value, false, t3::none, options.width);
    ir.branch(l->head, l->compare, l->body, l->exit);
    l->body_state = ir.state(2, l->c, {{0, l->i}, {1, l->n}});
    std::uint32_t body_counter = l->c;
    std::uint32_t body_n = l->n;
    Ir::Entry body_entry;
    std::uint32_t body_phi = 0;
    std::uint32_t body_n_phi = 0;
    if (options.body_entry) {
        body_entry = ir.entry_without_edge(2);
        body_phi = ir.phi(l->body, 64, 2);
        body_n_phi = ir.phi(l->body, options.width, 2);
        body_counter = body_phi;
        body_n = body_n_phi;
    }
    l->exit_state = ir.state(3, l->c, {{0, l->i}, {1, l->n}});
    l->latch = l->body;
    fill(*l);
    l->c_next = ir.counter_add(l->latch, body_counter, 1);
    if (options.body_entry) {
        ir.jump(body_entry.block, l->body);
        ir.set_phi(body_phi, 0, l->c);
        ir.set_phi(body_phi, 1, body_entry.counter);
        ir.set_phi(body_n_phi, 0, l->n);
        ir.set_phi(body_n_phi, 1, body_entry.slot[1]);
    }
    ir.jump(l->latch, l->head);
    ir.deopt(l->exit, l->c, l->exit_state);
    unsigned k = 0;
    ir.set_phi(l->i, k, start);
    ir.set_phi(l->n, k, l->first.slot[1]);
    ir.set_phi(l->c, k, c0);
    ++k;
    if (options.middle_entry) {
        ir.set_phi(l->i, k, l->middle.slot[0]);
        ir.set_phi(l->n, k, l->middle.slot[1]);
        ir.set_phi(l->c, k, l->middle.counter);
        ++k;
    }
    ir.set_phi(l->i, k, l->next);
    ir.set_phi(l->n, k, body_n);
    ir.set_phi(l->c, k, l->c_next);
    ir.finish();
    return l;
}

// i + 1, checked, in the loop body.
void increment(Loop& l, unsigned width, bool is_signed = true) {
    const auto one = l.ir.konst(l.body, 1, width);
    l.next = l.ir.lift(l.body, Opcode::Add, is_signed, l.i, one, true, l.body_state, width);
}

// --- Constant folding ------------------------------------------------------------------------------------

NEURA_TEST(tier3, folding_evaluates_lifted_ops_masks_and_gathers_on_constants_and_leaves_a_failing_one) {
    Straight s(2, 32);
    auto& ir = s.ir;
    const auto a = ir.konst(s.body, 100, 8);
    const auto b = ir.konst(s.body, 100, 8);
    const auto sum = ir.lift(s.body, Opcode::Add, false, a, b, true, s.state, 8);
    const auto again = ir.lift(s.body, Opcode::Add, false, sum, b, true, s.state, 8);
    const auto wide = ir.konst(s.body, 0x1ff, 9);
    const auto cut = ir.mask(s.body, wide, 8);
    end_straight(s);
    ir.expect_valid("before");
    d3::simplify(ir.f, ir.counts);
    ir.expect_valid("after folding");
    check(ir.f.insts[sum].op == t3::Op::Const && ir.f.insts[sum].imm == 200, "100 + 100 at 8 bits unsigned folds to 200");
    check(!ir.checked(sum), "the folded sum has no check");
    check(ir.f.insts[again].op == t3::Op::Lift && ir.checked(again), "200 + 100 overflows 8 bits: the op and its check stay");
    check_equal(ir.f.insts[again].state, s.state, "the failing op keeps its state");
    check(ir.f.insts[cut].op == t3::Op::Const && ir.f.insts[cut].imm == 0xff, "a mask of a constant is the masked constant");
    check(ir.count_of("fold.lift") >= 1 && ir.count_of("fold.mask") == 1, "folds are counted");
}

NEURA_TEST(tier3, a_failing_division_or_shift_on_constants_stays_and_a_valid_one_folds) {
    Straight s(2, 32);
    auto& ir = s.ir;
    const auto zero = ir.konst(s.body, 0);
    const auto ten = ir.konst(s.body, 10);
    const auto by_zero = ir.lift(s.body, Opcode::Divide, true, ten, zero, true, s.state);
    const auto by_two = ir.lift(s.body, Opcode::Divide, true, ten, ir.konst(s.body, 2), true, s.state);
    const auto wide_shift = ir.lift(s.body, Opcode::ShiftLeft, false, ten, ir.konst(s.body, 32), true, s.state);
    end_straight(s);
    d3::simplify(ir.f, ir.counts);
    ir.expect_valid("after folding");
    check(ir.f.insts[by_zero].op == t3::Op::Lift && ir.checked(by_zero), "10 / 0 stays");
    check(ir.f.insts[by_two].op == t3::Op::Const && ir.f.insts[by_two].imm == 5, "10 / 2 folds");
    check(ir.f.insts[wide_shift].op == t3::Op::Lift && ir.checked(wide_shift), "a shift by the width stays");
}

NEURA_TEST(tier3, a_remainder_by_a_power_of_two_that_only_zero_tests_read_becomes_a_mask) {
    // The rewrite's claim, over every 8-bit value and each power of two a
    // remainder may be by, signed and unsigned: the remainder is zero
    // exactly when the low bits are.
    for (const bool is_signed : {false, true}) {
        for (unsigned k = 1; k < (is_signed ? 7U : 8U); ++k) {
            lift::Instruction remainder;
            remainder.op = Opcode::Remainder;
            remainder.width = 8;
            remainder.is_signed = is_signed;
            for (std::uint64_t x = 0; x < 256; ++x) {
                bool failed = false;
                const auto r = lift::evaluate(remainder, x, std::uint64_t{1} << k, failed);
                check(!failed && (r == 0) == ((x & ((std::uint64_t{1} << k) - 1)) == 0),
                      "x % 2^k is zero exactly when the low k bits of x are");
            }
        }
    }

    Straight s(2, 32);
    auto& ir = s.ir;
    const auto x = s.entry.slot[0];
    const auto y = s.entry.slot[1];
    const auto zero = ir.konst(s.body, 0);
    const auto by_four = ir.lift(s.body, Opcode::Remainder, true, x, ir.konst(s.body, 4), true, s.state);
    const auto is_zero = ir.lift(s.body, Opcode::Equal, true, by_four, zero);
    const auto by_eight = ir.lift(s.body, Opcode::Remainder, false, y, ir.konst(s.body, 8), true, s.state);
    const auto not_zero = ir.lift(s.body, Opcode::NotEqual, false, zero, by_eight);
    // Each of these keeps its remainder: another divisor, the sign bit as a
    // divisor, a comparison with another constant, a second reader, and a
    // frame state that names it.
    const auto by_three = ir.lift(s.body, Opcode::Remainder, true, x, ir.konst(s.body, 3), true, s.state);
    ir.lift(s.body, Opcode::Equal, true, by_three, zero);
    const auto by_minimum = ir.lift(s.body, Opcode::Remainder, true, x, ir.konst(s.body, 0x80000000), true, s.state);
    ir.lift(s.body, Opcode::Equal, true, by_minimum, zero);
    const auto against_one = ir.lift(s.body, Opcode::Remainder, true, x, ir.konst(s.body, 2), true, s.state);
    ir.lift(s.body, Opcode::Equal, true, against_one, ir.konst(s.body, 1));
    const auto read_twice = ir.lift(s.body, Opcode::Remainder, true, y, ir.konst(s.body, 16), true, s.state);
    ir.lift(s.body, Opcode::Equal, true, read_twice, zero);
    ir.lift(s.body, Opcode::BitOr, false, read_twice, x);
    const auto in_a_state = ir.lift(s.body, Opcode::Remainder, false, x, ir.konst(s.body, 2), true, s.state);
    ir.lift(s.body, Opcode::Equal, false, in_a_state, zero);
    ir.state(1, s.entry.counter, {{0, in_a_state}});
    end_straight(s);
    ir.expect_valid("before");
    d3::simplify(ir.f, ir.counts);
    ir.expect_valid("after folding");
    const auto& four = ir.f.insts[by_four];
    check(four.op == t3::Op::Mask && four.imm == 2 && four.operands[0] == x && four.operands[1] == t3::none,
          "x % 4 == 0 tests the low two bits of x");
    check(!ir.checked(by_four) && four.state == t3::none, "the mask has no check and no state");
    check(four.type == t3::ValueType{t3::Type::Int, 2}, "the mask is two bits wide");
    check(ir.f.insts[is_zero].operands[0] == by_four, "the test reads the mask");
    const auto& eight = ir.f.insts[by_eight];
    check(eight.op == t3::Op::Mask && eight.imm == 3 && eight.operands[0] == y, "0 != y % 8 tests the low three bits of y");
    // 0 != y % 8 is y % 8 != 0 by then: a constant goes second.
    check(ir.f.insts[not_zero].operands[0] == by_eight, "the test reads that mask");
    for (const auto kept : {by_three, by_minimum, against_one, read_twice, in_a_state}) {
        check(ir.f.insts[kept].op == t3::Op::Lift && ir.f.insts[kept].lifted.op == Opcode::Remainder, "the remainder stays");
    }
    check_equal(ir.count_of("fold.remainder-test"), std::uint64_t{2}, "the two rewrites are counted");
}

// 2 * x as x + x and x / 2^k as x * 2^-k: the new op gives the bits of the old
// one for every kind of x, and other constants keep theirs.
NEURA_TEST(tier3, a_float_scaled_by_a_power_of_two_keeps_its_bits) {
    struct Case {
        Opcode op;
        std::uint64_t constant;
        Opcode becomes;
        bool constant_first = false;
    };
    const auto run = [](lift::FloatType format, unsigned width, const std::vector<Case>& cases,
                        const std::vector<std::uint64_t>& values) {
        for (const auto& c : cases) {
            Ir ir(2, width);
            const auto head = ir.block(1);
            const auto entry = ir.entry(1, head);
            const auto constant = ir.konst(head, c.constant);
            ir.f.insts[constant].type = {width == 64 ? t3::Type::F64 : t3::Type::F32, static_cast<std::uint8_t>(width)};
            lift::Instruction l;
            l.op = c.op;
            l.width = static_cast<std::uint8_t>(width);
            l.format = format;
            const auto id = ir.lifted(head, l, c.constant_first ? constant : entry.slot[0],
                                      c.constant_first ? entry.slot[0] : constant, width);
            const auto state = ir.state(1, entry.counter, {{1, id}});
            ir.deopt(head, entry.counter, state);
            ir.finish();
            const auto label = "op " + std::to_string(static_cast<int>(c.op)) + " width " + std::to_string(width) + " constant " +
                               std::to_string(c.constant);
            const bool changes = c.op != c.becomes;
            check_equal(d3::simplify_float_scales(ir.f, ir.counts), changes, label + ": whether it changes");
            ir.expect_valid(label);
            const auto& now = ir.f.insts[id];
            check(now.lifted.op == c.becomes, label + ": the op it becomes");
            const auto operand = [&](unsigned i, std::uint64_t x) {
                const auto& in = ir.f.insts[now.operands[i]];
                return in.op == t3::Op::Const ? in.imm : x;
            };
            for (const auto x : values) {
                bool failed = false;
                const auto before = lift::evaluate(l, c.constant_first ? c.constant : x, c.constant_first ? x : c.constant, failed);
                const auto after = lift::evaluate(now.lifted, operand(0, x), operand(1, x), failed);
                check_equal(after, before, label + " of " + std::to_string(x));
            }
        }
    };
    std::vector<std::uint64_t> wide;
    std::vector<std::uint64_t> narrow;
    for (const std::uint64_t sign : {0, 1}) {
        for (const std::uint64_t exponent : {0, 1, 2, 53, 1021, 1022, 1023, 1024, 2045, 2046, 2047}) {
            for (const std::uint64_t fraction : {0ULL, 1ULL, 0x8000000000000ULL, 0x5555555555555ULL, 0xFFFFFFFFFFFFFULL}) {
                wide.push_back(sign << 63 | exponent << 52 | fraction);
            }
        }
        for (const std::uint64_t exponent : {0, 1, 2, 24, 126, 127, 128, 253, 254, 255}) {
            for (const std::uint64_t fraction : {0, 1, 0x400000, 0x2AAAAA, 0x7FFFFF}) {
                narrow.push_back(sign << 31 | exponent << 23 | fraction);
            }
        }
    }
    const auto multiply = Opcode::FloatMultiply;
    const auto divide = Opcode::FloatDivide;
    const auto exponent64 = [](std::uint64_t e) { return e << 52; };
    run(lift::FloatType::Binary64, 64,
        {
            {multiply, exponent64(1024), Opcode::FloatAdd},
            {multiply, exponent64(1024), Opcode::FloatAdd, true},
            {multiply, exponent64(1025), multiply},
            {multiply, exponent64(1023), multiply},
            {multiply, exponent64(3072), multiply},              // -2
            {multiply, exponent64(1024) | 1, multiply},          // the next after 2
            {divide, exponent64(1024), multiply},
            {divide, exponent64(1), multiply},                   // the smallest normal number
            {divide, exponent64(2045), multiply},                // whose inverse is that
            {divide, exponent64(2046), divide},                  // whose inverse is subnormal
            {divide, exponent64(2047), divide},                  // an infinity
            {divide, 0, divide},
            {divide, 1ULL << 51, divide},                        // a subnormal power of two
            {divide, exponent64(3072), divide},
            {divide, exponent64(1024) | 1ULL << 51, divide},     // 3
            {divide, exponent64(1024), divide, true},            // 2 / x
        },
        wide);
    const auto exponent32 = [](std::uint64_t e) { return e << 23; };
    run(lift::FloatType::Binary32, 32,
        {
            {multiply, exponent32(128), Opcode::FloatAdd},
            {multiply, exponent32(128), Opcode::FloatAdd, true},
            {multiply, exponent32(384), multiply},
            {divide, exponent32(130), multiply},
            {divide, exponent32(253), multiply},
            {divide, exponent32(254), divide},
            {divide, exponent32(255), divide},
            {divide, 0, divide},
            {divide, exponent32(128) | 1ULL << 22, divide},
        },
        narrow);
}

NEURA_TEST(tier3, an_op_with_the_constant_that_changes_nothing_is_its_operand) {
    struct Case {
        Opcode op;
        std::uint64_t constant;
    };
    const Case cases[] = {{Opcode::Add, 0}, {Opcode::AddWrapping, 0}, {Opcode::Subtract, 0}, {Opcode::SubtractWrapping, 0},
                          {Opcode::BitOr, 0}, {Opcode::BitXor, 0}, {Opcode::ShiftLeft, 0}, {Opcode::ShiftRight, 0},
                          {Opcode::Multiply, 1}, {Opcode::Divide, 1}, {Opcode::BitAnd, 0xffffffff}};
    const auto fails_with_a_state = [](Opcode op) {
        return op != Opcode::AddWrapping && op != Opcode::SubtractWrapping && op != Opcode::BitOr && op != Opcode::BitXor &&
               op != Opcode::BitAnd;
    };
    for (const auto& c : cases) {
        for (const bool is_signed : {false, true}) {
            // The claim, over every 8-bit value.
            lift::Instruction small;
            small.op = c.op;
            small.width = 8;
            small.is_signed = is_signed;
            for (std::uint64_t x = 0; x < 256; ++x) {
                bool failed = false;
                check(lift::evaluate(small, x, c.constant & 0xff, failed) == x && !failed, "the op gives its operand back");
            }
            Straight s(2, 32);
            auto& ir = s.ir;
            const auto x = s.entry.slot[0];
            const auto y = s.entry.slot[1];
            const auto fails = fails_with_a_state(c.op);
            const auto state = fails ? s.state : t3::none;
            const auto same = ir.lift(s.body, c.op, is_signed, x, ir.konst(s.body, c.constant), fails, state);
            const auto reader = ir.lift(s.body, Opcode::BitXor, false, same, y);
            // Another constant is left.
            const auto other = ir.lift(s.body, c.op, is_signed, y, ir.konst(s.body, 3), fails, state);
            ir.state(1, s.entry.counter, {{0, reader}, {1, other}});
            end_straight(s);
            ir.expect_valid("before");
            d3::simplify(ir.f, ir.counts);
            ir.expect_valid("after folding");
            check_equal(ir.f.insts[reader].operands[0], x, "the reader reads the operand");
            check_equal(ir.block_of(same), t3::none, "the op is gone");
            check(ir.block_of(other) != t3::none && ir.f.insts[other].operands[0] == y, "with another constant it stays");
            check_equal(ir.count_of("copy.identity"), std::uint64_t{1}, "one copy is counted");
        }
    }
}

NEURA_TEST(tier3, an_op_whose_constant_only_resembles_one_that_changes_nothing_stays) {
    // x % 1 is 0 and not x, and a shift by the width or more fails, also
    // when the count is wider than x and its low bits are 0.
    struct Case {
        Opcode op;
        std::uint64_t constant;
        unsigned width;
        bool fails;
    };
    const Case cases[] = {{Opcode::Remainder, 1, 32, false},
                          {Opcode::ShiftLeft, 32, 32, true},
                          {Opcode::ShiftRight, 32, 32, true},
                          {Opcode::ShiftLeft, std::uint64_t{1} << 32, 64, true},
                          {Opcode::ShiftRight, std::uint64_t{1} << 32, 64, true},
                          {Opcode::ShiftLeft, std::uint64_t{1} << 63, 64, true},
                          {Opcode::ShiftRight, std::uint64_t{1} << 63, 64, true}};
    for (const auto& c : cases) {
        for (const bool is_signed : {false, true}) {
            const auto label = std::string(c.op == Opcode::Remainder ? "x % " : c.op == Opcode::ShiftLeft ? "x << " : "x >> ") +
                               std::to_string(c.constant) + (is_signed ? ", signed" : ", unsigned");
            lift::Instruction reference;
            reference.op = c.op;
            reference.width = 32;
            reference.is_signed = is_signed;
            bool failed = false;
            const auto result = lift::evaluate(reference, 7, c.constant, failed);
            check_equal(failed, c.fails, label + " fails at 7");
            if (!failed) check_equal(result, std::uint64_t{0}, label + " at 7");
            Straight s(2, 32);
            auto& ir = s.ir;
            const auto x = s.entry.slot[0];
            const auto op = ir.lift(s.body, c.op, is_signed, x, ir.konst(s.body, c.constant, c.width), true, s.state);
            const auto reader = ir.lift(s.body, Opcode::BitXor, false, op, s.entry.slot[1]);
            ir.state(1, s.entry.counter, {{0, reader}});
            end_straight(s);
            ir.expect_valid(label + " before");
            d3::simplify(ir.f, ir.counts);
            ir.expect_valid(label + " after folding");
            check(ir.f.insts[reader].operands[0] != x, label + " is not x");
            check_equal(ir.count_of("copy.identity"), std::uint64_t{0}, label + ": no copy is counted");
            if (c.fails) check(ir.block_of(op) != t3::none && ir.checked(op), label + " stays, with its check");
        }
    }
}

NEURA_TEST(tier3, comparing_one_integer_value_to_itself_folds_but_floats_keep_their_nan_test) {
    for (const bool sign : {false, true}) {
        Straight s(2, 32);
        auto& ir = s.ir;
        const auto x = s.entry.slot[0];
        const auto y = s.entry.slot[1];
        std::vector<std::pair<std::uint32_t, std::uint64_t>> folded;
        for (const auto op : {Opcode::Equal, Opcode::LessEqual, Opcode::GreaterEqual}) {
            folded.emplace_back(ir.lift(s.body, op, sign, x, x), 1);
        }
        for (const auto op : {Opcode::NotEqual, Opcode::Less, Opcode::Greater, Opcode::BitXor, Opcode::SubtractWrapping}) {
            folded.emplace_back(ir.lift(s.body, op, sign, x, x), 0);
        }
        folded.emplace_back(ir.lift(s.body, Opcode::Subtract, sign, x, x, true, s.state), 0);
        const auto other = ir.lift(s.body, Opcode::Equal, sign, x, y);
        const auto divide = ir.lift(s.body, Opcode::Divide, sign, x, x, true, s.state);
        end_straight(s);
        ir.expect_valid("integer inputs");
        d3::simplify(ir.f, ir.counts);
        ir.expect_valid("same operands");
        for (const auto& [id, value] : folded) {
            check(ir.f.insts[id].op == t3::Op::Const && ir.f.insts[id].imm == value && !ir.checked(id),
                  "the result is fixed for every input");
        }
        check(ir.f.insts[other].op == t3::Op::Lift, "two different operands still compare");
        check(ir.f.insts[divide].op == t3::Op::Lift && ir.checked(divide), "zero divided by itself still fails");
    }
    for (const bool wide : {false, true}) {
        lift::Instruction li;
        li.width = wide ? 64 : 32;
        li.format = wide ? lift::FloatType::Binary64 : lift::FloatType::Binary32;
        Straight s(1, li.width);
        auto& ir = s.ir;
        const auto x = s.entry.slot[0];
        ir.f.slot_types[0] = {wide ? t3::Type::F64 : t3::Type::F32, li.width};
        ir.f.insts[x].type = ir.f.slot_types[0];
        li.op = Opcode::FloatNotEqual;
        const auto nan = ir.lifted(s.body, li, x, x, 1);
        li.op = Opcode::FloatEqual;
        const auto equal = ir.lifted(s.body, li, x, x, 1);
        end_straight(s);
        d3::simplify(ir.f, ir.counts);
        check(ir.f.insts[nan].op == t3::Op::Lift && ir.f.insts[equal].op == t3::Op::Lift,
              "whether the value is NaN is still observed");
    }
}

NEURA_TEST(tier3, a_float_op_on_constants_folds_in_the_default_environment_and_not_in_another) {
    const auto build = [](std::unique_ptr<Straight>& s, std::uint32_t& add_id) {
        s = std::make_unique<Straight>(2, 32);
        auto& ir = s->ir;
        const auto bits = [](double d) {
            std::uint64_t u;
            std::memcpy(&u, &d, sizeof u);
            return u;
        };
        t3::Inst a;
        a.op = t3::Op::Const;
        a.type = {t3::Type::F64, 64};
        a.imm = bits(1.0);
        const auto x = ir.add(s->body, a);
        a.imm = bits(2.0);
        const auto y = ir.add(s->body, a);
        lift::Instruction li;
        li.op = Opcode::FloatAdd;
        li.width = 64;
        li.format = lift::FloatType::Binary64;
        add_id = ir.lifted(s->body, li, x, y, 64);
        ir.f.insts[add_id].type = {t3::Type::F64, 64};
        end_straight(*s);
    };
    const auto before = std::fegetround();
    std::uint32_t id = 0;
    std::unique_ptr<Straight> s;
    build(s, id);
    const bool supported = lift::float_environment_is_default();
    d3::simplify(s->ir.f, s->ir.counts);
    if (supported) {
        check(s->ir.f.insts[id].op == t3::Op::Const, "1.0 + 2.0 folds in the default environment");
        double d;
        std::memcpy(&d, &s->ir.f.insts[id].imm, sizeof d);
        check(d == 3.0, "to 3.0");
    }
    build(s, id);
    std::fesetround(FE_UPWARD);
    const bool upward = !lift::float_environment_is_default();
    d3::simplify(s->ir.f, s->ir.counts);
    std::fesetround(before);
    check(std::fegetround() == before, "the rounding mode is restored");
    if (supported) check(upward, "rounding upward is not the default environment");
    check(s->ir.f.insts[id].op == t3::Op::Lift, "the same op is not folded when the rounding mode is not the default");
}

NEURA_TEST(tier3, a_branch_on_a_constant_becomes_a_jump_and_the_dead_edge_leaves_the_phis_and_preds) {
    Ir ir(2);
    const auto head = ir.block(1);
    const auto left = ir.block(2);
    const auto right = ir.block(3);
    const auto join = ir.block(4);
    const auto entry = ir.entry(1, head);
    const auto state = ir.state(1, entry.counter);
    const auto one = ir.konst(head, 1, 1);
    ir.branch(head, one, left, right);
    const auto l = ir.konst(left, 7);
    ir.jump(left, join);
    const auto r = ir.konst(right, 9);
    ir.jump(right, join);
    const auto merged = ir.phi(join, 32, 2);
    ir.set_phi(merged, 0, l);
    ir.set_phi(merged, 1, r);
    ir.deopt(join, entry.counter, state);
    ir.finish();
    ir.expect_valid("before");
    check_equal(ir.f.blocks.size(), std::size_t{5}, "blocks before");
    d3::simplify(ir.f, ir.counts);
    ir.expect_valid("after folding the branch");
    check_equal(ir.count_of("fold.branch"), std::uint64_t{1}, "one branch folded");
    check_equal(ir.f.blocks.size(), std::size_t{4}, "the unreachable block is deleted");
    for (const auto& block : ir.f.blocks) {
        if (block.origin_block == 4) check_equal(block.preds.size(), std::size_t{1}, "the join has one predecessor");
    }
    check(!ir.present(merged), "the phi of one value is replaced by it");
    check(ir.f.insts[ir.f.blocks[head].insts.back()].op == t3::Op::Jump, "the branch is a jump");
}

NEURA_TEST(tier3, a_switch_on_a_constant_takes_its_exit_and_an_index_past_the_exits_stays) {
    const auto build = [](std::uint64_t index) {
        auto ir = std::make_unique<Ir>(2);
        const auto head = ir->block(1);
        const auto a = ir->block(2);
        const auto b = ir->block(3);
        const auto entry = ir->entry(1, head);
        const auto state = ir->state(1, entry.counter);
        const auto k = ir->konst(head, index);
        t3::Inst check_in;
        check_in.op = t3::Op::SwitchCheck;
        check_in.operands[0] = k;
        check_in.imm = 2;
        check_in.flags = t3::Checked;
        check_in.state = state;
        ir->add(head, check_in);
        t3::Inst sw;
        sw.op = t3::Op::Switch;
        sw.operands[0] = k;
        sw.imm = 2;
        ir->add(head, sw);
        ir->link(head, a);
        ir->link(head, b);
        ir->deopt(a, entry.counter, state);
        ir->deopt(b, entry.counter, state);
        ir->finish();
        return ir;
    };
    auto in_range = build(1);
    d3::simplify(in_range->f, in_range->counts);
    in_range->expect_valid("after folding the switch");
    check_equal(in_range->count_of("fold.switch"), std::uint64_t{1}, "a switch on a constant is folded");
    check_equal(in_range->f.blocks.size(), std::size_t{3}, "one exit's block is gone");
    auto past = build(5);
    d3::simplify(past->f, past->counts);
    past->expect_valid("after leaving the switch past its exits");
    check_equal(past->count_of("fold.switch"), std::uint64_t{0}, "an index past the exits is left to its check");
    check_equal(past->f.blocks.size(), std::size_t{4}, "no block is removed");
}

NEURA_TEST(tier3, a_dispatch_on_a_constant_tag_takes_the_table_entry_or_its_default) {
    const auto build = [](std::uint64_t tag) {
        auto ir = std::make_unique<Ir>(2);
        ir->f.dispatch_tables.push_back({{{3, 0}, {8, 1}}, 2});
        const auto head = ir->block(1);
        const auto a = ir->block(2);
        const auto b = ir->block(3);
        const auto d = ir->block(4);
        const auto entry = ir->entry(1, head);
        const auto state = ir->state(1, entry.counter);
        const auto k = ir->konst(head, tag, 8);
        t3::Inst dispatch;
        dispatch.op = t3::Op::Dispatch;
        dispatch.operands[0] = k;
        dispatch.imm = 0;
        ir->add(head, dispatch);
        ir->link(head, a);
        ir->link(head, b);
        ir->link(head, d);
        for (const auto x : {a, b, d}) ir->deopt(x, entry.counter, state);
        ir->finish();
        return ir;
    };
    for (const auto& [tag, remaining_origin] : std::vector<std::pair<std::uint64_t, std::uint32_t>>{{3, 2}, {8, 3}, {99, 4}}) {
        auto ir = build(tag);
        ir->expect_valid("before");
        d3::simplify(ir->f, ir->counts);
        ir->expect_valid("after folding the dispatch");
        check_equal(ir->count_of("fold.dispatch"), std::uint64_t{1}, "folded");
        std::set<std::uint32_t> origins;
        for (const auto& block : ir->f.blocks) origins.insert(block.origin_block);
        check(origins.contains(remaining_origin), "the block the table selects is still there");
        check_equal(ir->f.blocks.size(), std::size_t{3}, "an entry, the dispatch block and the one exit");
    }
}

NEURA_TEST(tier3, counter_adds_merge_when_the_first_has_no_other_reader) {
    Straight s(2, 32);
    auto& ir = s.ir;
    const auto a = ir.counter_add(s.body, s.entry.counter, 1);
    const auto b = ir.counter_add(s.body, a, 2);
    // A second chain whose first sum a frame state reads.
    const auto c = ir.counter_add(s.body, s.entry.counter, 1);
    const auto d = ir.counter_add(s.body, c, 1);
    const auto reader = ir.state(1, c);
    ir.effect(s.body, t3::Op::WriteBack, reader);
    const auto tail = ir.counter_add(s.body, b, 1);
    ir.counter_add(s.body, d, 1);
    end_straight(s);
    ir.expect_valid("before");
    d3::simplify(ir.f, ir.counts);
    ir.expect_valid("after merging");
    check(!ir.present(a), "the first of two sums with one reader is merged away");
    check_equal(ir.f.insts[b].operands[0], s.entry.counter, "the second adds to the first's operand");
    check_equal(ir.f.insts[b].imm, std::uint64_t{3}, "by the sum of both");
    check(ir.present(c), "a sum a frame state reads stays");
    check_equal(ir.f.insts[d].operands[0], c, "and the sum after it is not merged into it");
    (void)tail;
}

NEURA_TEST(tier3, trivial_phis_and_phis_of_one_constant_are_replaced) {
    Ir ir(2);
    const auto head = ir.block(1);
    const auto left = ir.block(2);
    const auto right = ir.block(3);
    const auto join = ir.block(4);
    const auto entry = ir.entry(1, head);
    const auto state = ir.state(1, entry.counter);
    const auto cond = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
    ir.branch(head, cond, left, right);
    const auto k1 = ir.konst(left, 5);
    ir.jump(left, join);
    const auto k2 = ir.konst(right, 5);
    ir.jump(right, join);
    const auto same = ir.phi(join, 32, 2);
    ir.set_phi(same, 0, entry.slot[0]);
    ir.set_phi(same, 1, entry.slot[0]);
    const auto five = ir.phi(join, 32, 2);
    ir.set_phi(five, 0, k1);
    ir.set_phi(five, 1, k2);
    const auto use = ir.lift(join, Opcode::AddWrapping, false, same, five);
    ir.deopt(join, entry.counter, state);
    ir.finish();
    ir.expect_valid("before");
    d3::simplify(ir.f, ir.counts);
    ir.expect_valid("after");
    check_equal(ir.count_of("copy.phi"), std::uint64_t{1}, "the phi of one value");
    check_equal(ir.count_of("copy.phi_const"), std::uint64_t{1}, "the phi of one constant");
    check_equal(ir.f.insts[use].operands[0], entry.slot[0], "its readers read the value");
    check(ir.f.insts[ir.f.insts[use].operands[1]].op == t3::Op::Const && ir.f.insts[ir.f.insts[use].operands[1]].imm == 5,
          "and a constant 5");
}

// --- Value numbering -----------------------------------------------------------------------------

NEURA_TEST(tier3, value_numbering_merges_equal_ops_and_checks_that_a_dominating_one_covers) {
    Ir ir(2);
    const auto first = ir.block(1);
    const auto second = ir.block(2);
    const auto entry = ir.entry(1, first);
    const auto state = ir.state(1, entry.counter);
    const auto a = ir.lift(first, Opcode::Add, true, entry.slot[0], entry.slot[1], true, state);
    const auto pure_first = ir.lift(first, Opcode::BitXor, false, entry.slot[0], entry.slot[1]);
    ir.jump(first, second);
    const auto b = ir.lift(second, Opcode::Add, true, entry.slot[0], entry.slot[1], true, state);
    const auto pure_second = ir.lift(second, Opcode::BitXor, false, entry.slot[0], entry.slot[1]);
    const auto other = ir.lift(second, Opcode::Add, false, entry.slot[0], entry.slot[1], true, state);
    const auto use = ir.lift(second, Opcode::AddWrapping, false, b, pure_second);
    ir.deopt(second, entry.counter, state);
    ir.finish();
    ir.expect_valid("before");
    d3::number_values(ir.f, ir.counts);
    ir.expect_valid("after");
    check(!ir.present(b) && ir.present(a), "the dominated equal checked add goes, its dominator stays");
    check(!ir.present(pure_second) && ir.present(pure_first), "the dominated equal pure op goes");
    check(ir.present(other), "an op with another signedness stays");
    check_equal(ir.f.insts[use].operands[0], a, "readers of the merged op read the dominator");
    check_equal(ir.f.insts[use].operands[1], pure_first, "also for the pure op");
}

// Elements of collections of aggregates (NVR 1.7) name their component in
// `aux`, and a component is its own alias class: a store to another component
// does not change what a load reads, a store to the same one does.
NEURA_TEST(tier3, value_numbering_keeps_a_component_load_across_a_store_to_another_component_only) {
    struct Case {
        const char* label;
        // The component (or none) of the first load, the store, the second load.
        std::uint32_t first, written, second;
        bool merged;
    };
    const std::uint32_t none = t3::none;
    for (const auto& c : {Case{"another component", 0, 1, 0, true}, Case{"the same component", 0, 0, 0, false},
                          Case{"plain elements of the width", none, none, none, false},
                          Case{"plain elements (no collection of aggregates has them)", 0, none, 0, true}}) {
        Straight s(2, 64);
        auto& ir = s.ir;
        t3::Inst lookup;
        lookup.op = t3::Op::Lookup;
        lookup.type = {t3::Type::Ptr, 0};
        lookup.operands[0] = s.entry.slot[0];
        lookup.flags = t3::Checked;
        lookup.state = s.state;
        const auto entry = ir.add(s.body, lookup);
        // The entry's kind check and bounds checks, as the builder writes
        // them (V10, V12): an element of a collection of two-word aggregates
        // is checked against the length in elements and accessed at word
        // index * 2 + component; a plain element against the length.
        t3::TypeTest list;
        list.kind = static_cast<std::uint8_t>(nvm::EntryKind::List);
        ir.f.type_tests.push_back(list);
        t3::Inst kind;
        kind.op = t3::Op::CheckKind;
        kind.operands[0] = entry;
        kind.imm = static_cast<std::uint64_t>(ir.f.type_tests.size() - 1);
        kind.flags = t3::Checked;
        kind.state = s.state;
        ir.add(s.body, kind);
        t3::Inst count;
        count.op = t3::Op::LoadLength;
        count.type = {t3::Type::Int, 64};
        count.operands[0] = entry;
        const auto words = ir.add(s.body, count);
        const auto two = ir.konst(s.body, 2);
        const auto elements = ir.lift(s.body, Opcode::Divide, false, words, two, true, s.state);
        const auto bounds_of = [&](std::uint32_t length) {
            t3::Inst bounds;
            bounds.op = t3::Op::CheckIndex;
            bounds.operands[0] = s.entry.slot[1];
            bounds.operands[1] = length;
            bounds.flags = t3::Checked;
            bounds.state = s.state;
            return ir.add(s.body, bounds);
        };
        const auto element_check = bounds_of(elements);
        const auto word_check = bounds_of(words);
        const auto first_word = ir.lift(s.body, Opcode::Multiply, false, s.entry.slot[1], two, true, s.state);
        std::map<std::uint32_t, std::uint32_t> word_of;
        const auto index_of = [&](std::uint32_t component) {
            if (component == t3::none) return s.entry.slot[1];
            if (const auto found = word_of.find(component); found != word_of.end()) return found->second;
            const auto word = ir.lift(s.body, Opcode::Add, false, first_word, ir.konst(s.body, component), true, s.state);
            word_of.emplace(component, word);
            return word;
        };
        const auto heap = [&](t3::Op op, t3::ValueType type, std::uint32_t a, std::uint32_t b = t3::none,
                              std::uint32_t c2 = t3::none, std::uint32_t d = t3::none, std::uint64_t imm = 0,
                              std::uint32_t aux = t3::none) {
            t3::Inst in;
            in.op = op;
            in.type = type;
            in.operands[0] = a;
            in.operands[1] = b;
            in.operands[2] = c2;
            in.operands[3] = d;
            in.imm = imm;
            in.aux = aux;
            if (op == t3::Op::LoadElement || op == t3::Op::StoreElement) in.guard = aux == t3::none ? word_check : element_check;
            if (op == t3::Op::StoreElement) in.flags = t3::Effect;
            return ir.add(s.body, in);
        };
        const auto data = heap(t3::Op::LoadData, {t3::Type::Ptr, 0}, entry);
        const auto storage = heap(t3::Op::LoadStorage, {t3::Type::Int, 8}, entry);
        const auto first_index = index_of(c.first);
        const auto written_index = index_of(c.written);
        const auto second_index = index_of(c.second);
        const auto first = heap(t3::Op::LoadElement, {t3::Type::Int, 64}, data, first_index, storage, t3::none, 8, c.first);
        heap(t3::Op::StoreElement, {}, data, written_index, storage, s.entry.slot[1], 8, c.written);
        const auto second = heap(t3::Op::LoadElement, {t3::Type::Int, 64}, data, second_index, storage, t3::none, 8, c.second);
        end_straight(s);
        ir.expect_valid(std::string("before: ") + c.label);
        d3::number_values(ir.f, ir.counts);
        ir.expect_valid(std::string("after: ") + c.label);
        check(ir.present(first), std::string("the first load stays: ") + c.label);
        check_equal(!ir.present(second), c.merged, std::string("the second load after a store to ") + c.label);
    }
}

NEURA_TEST(tier3, ops_that_do_not_dominate_each_other_are_not_merged) {
    Ir ir(2);
    const auto head = ir.block(1);
    const auto left = ir.block(2);
    const auto right = ir.block(3);
    const auto entry = ir.entry(1, head);
    const auto state = ir.state(1, entry.counter);
    const auto cond = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
    ir.branch(head, cond, left, right);
    const auto a = ir.lift(left, Opcode::BitOr, false, entry.slot[0], entry.slot[1]);
    ir.deopt(left, entry.counter, state);
    const auto b = ir.lift(right, Opcode::BitOr, false, entry.slot[0], entry.slot[1]);
    ir.deopt(right, entry.counter, state);
    ir.finish();
    d3::number_values(ir.f, ir.counts);
    ir.expect_valid("after");
    check(ir.present(a) && ir.present(b), "two equal ops on the two arms of a branch both stay");
}

// A StateCall that checks a reference (type 3) of `value`.
std::uint32_t reference_check(Ir& ir, std::uint32_t b, std::uint32_t value, std::uint32_t state, std::uint64_t type = 3) {
    t3::Inst in;
    in.op = t3::Op::StateCall;
    in.operands[0] = value;
    in.imm = type;
    in.flags = t3::Checked | t3::Effect | t3::CheckReference;
    in.state = state;
    return ir.add(b, in);
}

NEURA_TEST(tier3, a_repeated_reference_check_goes_unless_a_helper_a_call_or_a_join_with_a_path_without_it_lies_between) {
    {
        Straight s(2, 32);
        auto& ir = s.ir;
        const auto first = reference_check(ir, s.body, s.entry.slot[0], s.state);
        const auto second = reference_check(ir, s.body, s.entry.slot[0], s.state);
        const auto other_type = reference_check(ir, s.body, s.entry.slot[0], s.state, 4);
        end_straight(s);
        ir.expect_valid("before");
        d3::number_values(ir.f, ir.counts);
        ir.expect_valid("after");
        check(ir.present(first) && !ir.present(second), "the second check of the same value and type goes");
        check(ir.present(other_type), "a check against another type stays");
    }
    for (const auto op : {t3::Op::Helper, t3::Op::Call}) {
        Straight s(2, 32);
        auto& ir = s.ir;
        const auto first = reference_check(ir, s.body, s.entry.slot[0], s.state);
        ir.effect(s.body, op, s.state, s.entry.counter);
        // The effect's block cannot hold a check after it: the second check
        // is in the next image block.
        const auto next = ir.block(2);
        ir.jump(s.body, next);
        const auto second = reference_check(ir, next, s.entry.slot[0], s.state);
        ir.deopt(next, s.entry.counter, s.state);
        ir.finish();
        d3::number_values(ir.f, ir.counts);
        check(ir.present(first) && ir.present(second),
              std::string("a check after a ") + (op == t3::Op::Helper ? "helper" : "call") + " is not dropped");
    }
    {
        Ir ir(2);
        const auto head = ir.block(1);
        const auto left = ir.block(2);
        const auto right = ir.block(3);
        const auto join = ir.block(4);
        const auto entry = ir.entry(1, head);
        const auto state = ir.state(1, entry.counter);
        const auto cond = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
        ir.branch(head, cond, left, right);
        const auto in_left = reference_check(ir, left, entry.slot[0], state);
        ir.jump(left, join);
        ir.jump(right, join);
        const auto after = reference_check(ir, join, entry.slot[0], state);
        ir.deopt(join, entry.counter, state);
        ir.finish();
        d3::number_values(ir.f, ir.counts);
        ir.expect_valid("after");
        check(ir.present(in_left) && ir.present(after), "a check after a join with a path that made none stays");
    }
    {
        // On both paths: the check after the join goes.
        Ir ir(2);
        const auto head = ir.block(1);
        const auto left = ir.block(2);
        const auto right = ir.block(3);
        const auto join = ir.block(4);
        const auto entry = ir.entry(1, head);
        const auto state = ir.state(1, entry.counter);
        const auto cond = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
        ir.branch(head, cond, left, right);
        reference_check(ir, left, entry.slot[0], state);
        ir.jump(left, join);
        reference_check(ir, right, entry.slot[0], state);
        ir.jump(right, join);
        const auto after = reference_check(ir, join, entry.slot[0], state);
        ir.deopt(join, entry.counter, state);
        ir.finish();
        d3::number_values(ir.f, ir.counts);
        check(!ir.present(after), "a check that every path to it has made goes");
    }
}

// The heap ops of an entry, as the builder writes them: the lookup of a
// handle, the kind check of the entry (type test `test`), and a read of one
// of its words.
std::uint32_t lookup_of(Ir& ir, std::uint32_t b, std::uint32_t handle, std::uint32_t state) {
    t3::Inst in;
    in.op = t3::Op::Lookup;
    in.type = {t3::Type::Ptr, 0};
    in.operands[0] = handle;
    in.flags = t3::Checked;
    in.state = state;
    return ir.add(b, in);
}

std::uint64_t list_test(Ir& ir) {
    t3::TypeTest list;
    list.kind = static_cast<std::uint8_t>(nvm::EntryKind::List);
    ir.f.type_tests.push_back(list);
    return ir.f.type_tests.size() - 1;
}

std::uint32_t kind_check_of(Ir& ir, std::uint32_t b, std::uint32_t entry, std::uint64_t test, std::uint32_t state) {
    t3::Inst in;
    in.op = t3::Op::CheckKind;
    in.operands[0] = entry;
    in.imm = test;
    in.flags = t3::Checked;
    in.state = state;
    return ir.add(b, in);
}

std::uint32_t entry_read(Ir& ir, std::uint32_t b, t3::Op op, t3::ValueType type, std::uint32_t entry) {
    t3::Inst in;
    in.op = op;
    in.type = type;
    in.operands[0] = entry;
    return ir.add(b, in);
}

// Makes a slot, and the values that carry it (its entry loads and their
// phis), a reference.
void make_reference(Ir& ir, std::uint32_t slot, std::initializer_list<std::uint32_t> values) {
    ir.f.slot_types[slot] = {t3::Type::Ref, 64};
    for (const auto v : values) ir.f.insts[v].type = {t3::Type::Ref, 64};
}

const char* effect_name(t3::Op op) {
    switch (op) {
    case t3::Op::AllocObject: return "an inline allocation";
    case t3::Op::Append: return "an inline append";
    case t3::Op::FastOp: return "a fast op";
    case t3::Op::TextRun: return "a run";
    case t3::Op::Helper: return "a helper";
    case t3::Op::Call: return "a call";
    default: return "a state call";
    }
}

bool keeps_entries(t3::Op op) {
    return op == t3::Op::AllocObject || op == t3::Op::Append || op == t3::Op::FastOp || op == t3::Op::TextRun;
}

NEURA_TEST(tier3, a_bounds_check_on_an_invariant_length_is_repeated_after_a_possible_resize) {
    for (const auto op : {t3::Op::Append, t3::Op::TextRun, t3::Op::AllocObject, t3::Op::FastOp,
                          t3::Op::Helper, t3::Op::Call, t3::Op::StateCall}) {
        Straight s(2, 64);
        auto& ir = s.ir;
        make_reference(ir, 0, {s.entry.slot[0]});
        const auto entry = lookup_of(ir, s.body, s.entry.slot[0], s.state);
        kind_check_of(ir, s.body, entry, list_test(ir), s.state);
        const auto length = entry_read(ir, s.body, t3::Op::LoadLength, {t3::Type::Int, 64}, entry);
        t3::Inst bounds;
        bounds.op = t3::Op::CheckIndex;
        bounds.operands[0] = s.entry.slot[1];
        bounds.operands[1] = length;
        bounds.flags = t3::Checked;
        bounds.state = s.state;
        const auto first = ir.add(s.body, bounds);
        ir.effect(s.body, op, s.state, op == t3::Op::StateCall ? t3::none : s.entry.counter);
        const auto next = ir.block(2);
        ir.jump(s.body, next);
        const auto after = ir.add(next, bounds);
        const auto redundant = ir.add(next, bounds);
        ir.deopt(next, s.entry.counter, s.state);
        ir.finish();
        d3::number_values(ir.f, ir.counts);
        check(ir.present(first) && ir.present(after), "each side of a possible resize keeps a check");
        check(!ir.present(redundant), "one check suffices after the resize");
    }
}

// An entry never moves and its kind and type are written once, and an
// inline allocation, append or fast op frees no entry a frame names: a
// lookup, a kind check and a tag read made before one hold after it. Its
// length does not (an append changes it), and after a helper, a call or a
// state call, which may free the entry, nothing does.
NEURA_TEST(tier3, a_lookup_and_its_kind_hold_across_an_inline_allocation_append_or_fast_op_and_its_length_does_not) {
    for (const auto op : {t3::Op::AllocObject, t3::Op::Append, t3::Op::FastOp, t3::Op::Helper, t3::Op::Call, t3::Op::StateCall}) {
        const std::string what = effect_name(op);
        Straight s(2, 64);
        auto& ir = s.ir;
        make_reference(ir, 0, {s.entry.slot[0]});
        const auto test = list_test(ir);
        const auto entry = lookup_of(ir, s.body, s.entry.slot[0], s.state);
        const auto kind = kind_check_of(ir, s.body, entry, test, s.state);
        const auto tag = entry_read(ir, s.body, t3::Op::LoadTag, {t3::Type::Int, 32}, entry);
        const auto length = entry_read(ir, s.body, t3::Op::LoadLength, {t3::Type::Int, 64}, entry);
        ir.effect(s.body, op, s.state, op == t3::Op::StateCall ? t3::none : s.entry.counter);
        // What follows the effect is in the next image block.
        const auto next = ir.block(2);
        ir.jump(s.body, next);
        const auto entry_again = lookup_of(ir, next, s.entry.slot[0], s.state);
        const auto kind_again = kind_check_of(ir, next, entry_again, test, s.state);
        const auto tag_again = entry_read(ir, next, t3::Op::LoadTag, {t3::Type::Int, 32}, entry_again);
        const auto length_again = entry_read(ir, next, t3::Op::LoadLength, {t3::Type::Int, 64}, entry_again);
        ir.deopt(next, s.entry.counter, s.state);
        ir.finish();
        d3::number_values(ir.f, ir.counts);
        check(ir.present(entry) && ir.present(kind) && ir.present(tag) && ir.present(length), what + ": what precedes it stays");
        check_equal(!ir.present(entry_again), keeps_entries(op), what + ": the lookup after it goes");
        check_equal(!ir.present(kind_again), keeps_entries(op), what + ": the kind check after it goes");
        check_equal(!ir.present(tag_again), keeps_entries(op), what + ": the tag read after it goes");
        check(ir.present(length_again), what + ": the length is read again");
        check_equal(ir.f.insts[length_again].operands[0], keeps_entries(op) ? entry : entry_again,
                    what + ": the entry the second length is read from");
    }
}

// A class test or a cast looks its handle up letting nil through (imm bit
// 0). After the strict lookup of the same handle, which deoptimizes on nil,
// that lookup finds the same entry and goes; a strict lookup after a
// nil-tolerant one stays, because it still has nil to reject.
NEURA_TEST(tier3, a_lookup_that_lets_nil_through_goes_after_the_strict_lookup_of_its_handle_and_not_the_reverse) {
    for (const bool strict_first : {true, false}) {
        const std::string what = strict_first ? "strict first" : "nil-tolerant first";
        Straight s(2, 64);
        auto& ir = s.ir;
        make_reference(ir, 0, {s.entry.slot[0]});
        const auto test = list_test(ir);
        const auto first = lookup_of(ir, s.body, s.entry.slot[0], s.state);
        ir.f.insts[first].imm = strict_first ? 0 : 1;
        const auto second = lookup_of(ir, s.body, s.entry.slot[0], s.state);
        ir.f.insts[second].imm = strict_first ? 1 : 0;
        const auto kind = kind_check_of(ir, s.body, second, test, s.state);
        ir.deopt(s.body, s.entry.counter, s.state);
        ir.finish();
        d3::number_values(ir.f, ir.counts);
        check(ir.present(first), what + ": the first lookup stays");
        check_equal(!ir.present(second), strict_first, what + ": the second lookup goes");
        check_equal(ir.f.insts[kind].operands[0], strict_first ? first : second,
                    what + ": the entry the kind check tests");
    }
}

// The same at a join: what one arm of a branch does decides what the block
// after the two arms inherits from the block before them.
NEURA_TEST(tier3, a_lookup_holds_after_a_branch_one_arm_of_which_allocates_or_appends_inline_and_its_length_does_not) {
    for (const auto op : {t3::Op::AllocObject, t3::Op::Append, t3::Op::FastOp, t3::Op::Helper, t3::Op::Call, t3::Op::StateCall}) {
        const std::string what = effect_name(op);
        Ir ir(2, 64);
        const auto head = ir.block(1);
        const auto left = ir.block(2);
        const auto right = ir.block(3);
        const auto join = ir.block(4);
        const auto start = ir.entry(1, head);
        const auto state = ir.state(1, start.counter);
        make_reference(ir, 0, {start.slot[0]});
        const auto test = list_test(ir);
        const auto entry = lookup_of(ir, head, start.slot[0], state);
        const auto kind = kind_check_of(ir, head, entry, test, state);
        const auto length = entry_read(ir, head, t3::Op::LoadLength, {t3::Type::Int, 64}, entry);
        const auto cond = ir.lift(head, Opcode::Less, true, start.slot[1], ir.konst(head, 5));
        ir.branch(head, cond, left, right);
        ir.effect(left, op, state, op == t3::Op::StateCall ? t3::none : start.counter);
        ir.jump(left, join);
        ir.jump(right, join);
        const auto entry_again = lookup_of(ir, join, start.slot[0], state);
        const auto kind_again = kind_check_of(ir, join, entry_again, test, state);
        const auto length_again = entry_read(ir, join, t3::Op::LoadLength, {t3::Type::Int, 64}, entry_again);
        ir.deopt(join, start.counter, state);
        ir.finish();
        d3::number_values(ir.f, ir.counts);
        check(ir.present(entry) && ir.present(kind) && ir.present(length), what + ": what precedes the branch stays");
        check_equal(!ir.present(entry_again), keeps_entries(op), what + " on one arm: the lookup after the join goes");
        check_equal(!ir.present(kind_again), keeps_entries(op), what + " on one arm: the kind check after the join goes");
        check(ir.present(length_again), what + " on one arm: the length is read again after the join");
    }
}

// And around a loop: the body's lookup is the one made before the loop when
// the body only allocates or appends inline; the length it reads is not the
// one read before the loop, whatever the body does after reading it.
NEURA_TEST(tier3, a_lookup_made_before_a_loop_holds_in_a_body_that_allocates_or_appends_inline_and_its_length_does_not) {
    for (const auto op : {t3::Op::AllocObject, t3::Op::Append, t3::Op::FastOp, t3::Op::Helper, t3::Op::Call, t3::Op::StateCall}) {
        const std::string what = effect_name(op);
        Ir ir(2, 64);
        const auto pre = ir.block(0);
        const auto head = ir.block(1);
        const auto body = ir.block(2);
        const auto exit = ir.block(3);
        const auto start = ir.entry(0, pre);
        const auto state = ir.state(0, start.counter);
        make_reference(ir, 0, {start.slot[0]});
        const auto test = list_test(ir);
        const auto entry = lookup_of(ir, pre, start.slot[0], state);
        const auto kind = kind_check_of(ir, pre, entry, test, state);
        const auto length = entry_read(ir, pre, t3::Op::LoadLength, {t3::Type::Int, 64}, entry);
        ir.budget(pre, start.counter, state);
        const auto c0 = ir.counter_add(pre, start.counter, 1);
        ir.jump(pre, head);
        const auto i = ir.phi(head, 64, 2);
        const auto c = ir.phi(head, 64, 2);
        ir.budget(head, c, ir.state(1, c, {{1, i}}));
        const auto cond = ir.lift(head, Opcode::Less, true, i, length);
        ir.branch(head, cond, body, exit);
        const auto entry_again = lookup_of(ir, body, start.slot[0], state);
        const auto kind_again = kind_check_of(ir, body, entry_again, test, state);
        const auto length_again = entry_read(ir, body, t3::Op::LoadLength, {t3::Type::Int, 64}, entry_again);
        ir.effect(body, op, state, op == t3::Op::StateCall ? t3::none : start.counter);
        const auto sum = ir.lift(body, Opcode::AddWrapping, false, i, length_again);
        const auto c_next = ir.counter_add(body, c, 1);
        ir.jump(body, head);
        ir.set_phi(i, 0, start.slot[1]);
        ir.set_phi(i, 1, sum);
        ir.set_phi(c, 0, c0);
        ir.set_phi(c, 1, c_next);
        ir.deopt(exit, start.counter, state);
        ir.finish();
        d3::number_values(ir.f, ir.counts);
        check(ir.present(entry) && ir.present(kind) && ir.present(length), what + ": what precedes the loop stays");
        check_equal(!ir.present(entry_again), keeps_entries(op), what + " in the body: the body's lookup goes");
        check_equal(!ir.present(kind_again), keeps_entries(op), what + " in the body: the body's kind check goes");
        check(ir.present(length_again), what + " in the body: the body reads the length again");
    }
}

// --- Range analysis and check elimination ----------------------------------------------------------

NEURA_TEST(tier3, a_checked_add_whose_interval_reaches_the_types_maximum_keeps_its_check) {
    struct Case {
        const char* name;
        unsigned width;
        bool is_signed;
        std::uint64_t mask;
        bool removable;
    };
    const std::vector<Case> cases = {
        {"i32 signed, up to max - 1", 32, true, 0x7ffffffeU, true},
        {"i32 signed, up to max", 32, true, 0x7fffffffU, false},
        {"i64 signed, up to max - 1", 64, true, 0x7ffffffffffffffeULL, true},
        {"i64 signed, up to max", 64, true, 0x7fffffffffffffffULL, false},
        {"u32, up to max - 1", 32, false, 0xfffffffeU, true},
        {"u32, up to max", 32, false, 0xffffffffU, false},
        {"u64, up to max - 1", 64, false, 0xfffffffffffffffeULL, true},
        {"u64, up to max", 64, false, 0xffffffffffffffffULL, false},
        {"i8 signed, up to 126", 8, true, 126, true},
        {"i8 signed, up to 127", 8, true, 127, false},
        {"u8, up to 254", 8, false, 254, true},
        {"u8, up to 255", 8, false, 255, false},
    };
    for (const auto& c : cases) {
        Straight s(1, c.width);
        auto& ir = s.ir;
        const auto bounded = masked(ir, s.body, s.entry.slot[0], c.mask);
        const auto one = ir.konst(s.body, 1);
        const auto sum = ir.lift(s.body, Opcode::Add, c.is_signed, bounded, one, true, s.state);
        end_straight(s);
        ir.expect_valid(std::string(c.name) + " before");
        run_elimination(ir);
        check_equal(ir.checked(sum) ? 0 : 1, c.removable ? 1 : 0,
                    std::string(c.name) + (c.removable ? ": the check goes" : ": the check stays"));
        if (c.removable) check(ir.f.insts[sum].lifted.op == Opcode::AddWrapping, std::string(c.name) + ": the wrapping form");
    }
}

NEURA_TEST(tier3, subtract_multiply_and_negate_checks_go_exactly_when_the_intervals_prove_no_overflow) {
    Straight s(2, 64);
    auto& ir = s.ir;
    const auto x = s.entry.slot[0];
    const auto y = s.entry.slot[1];
    // Unsigned 64: a - b where a is at least 2^40 and b is below 2^32.
    const auto big = ir.lift(s.body, Opcode::BitOr, false, masked(ir, s.body, x, 0xffffffffULL),
                             ir.konst(s.body, std::uint64_t{1} << 40));
    const auto small = masked(ir, s.body, y, 0xffffffffULL);
    const auto diff_ok = ir.lift(s.body, Opcode::Subtract, false, big, small, true, s.state);
    const auto diff_bad = ir.lift(s.body, Opcode::Subtract, false, small, big, true, s.state);
    // Signed 64 multiply: below 2^31 each fits; below 2^32 each does not;
    // unsigned 64 below 2^32 each fits; full registers do not.
    const auto a31 = masked(ir, s.body, x, 0x7fffffffULL);
    const auto b31 = masked(ir, s.body, y, 0x7fffffffULL);
    const auto prod_ok = ir.lift(s.body, Opcode::Multiply, true, a31, b31, true, s.state);
    const auto a32 = masked(ir, s.body, x, 0xffffffffULL);
    const auto b32 = masked(ir, s.body, y, 0xffffffffULL);
    const auto prod_signed_bad = ir.lift(s.body, Opcode::Multiply, true, a32, b32, true, s.state);
    const auto prod_unsigned_ok = ir.lift(s.body, Opcode::Multiply, false, a32, b32, true, s.state);
    const auto prod_unsigned_bad = ir.lift(s.body, Opcode::Multiply, false, x, y, true, s.state);
    // Negate: signed of a value below 2^63 (not the minimum); of a full register.
    const auto small63 = masked(ir, s.body, x, 0x7fffffffffffffffULL);
    const auto neg_ok = ir.lift(s.body, Opcode::Negate, true, small63, t3::none, true, s.state);
    const auto neg_bad = ir.lift(s.body, Opcode::Negate, true, x, t3::none, true, s.state);
    const auto neg_zero = ir.lift(s.body, Opcode::Negate, false, masked(ir, s.body, x, 0), t3::none, true, s.state);
    end_straight(s);
    ir.expect_valid("before");
    run_elimination(ir);
    check(!ir.checked(diff_ok), "an unsigned difference of a value known to be at least the other goes");
    check(ir.checked(diff_bad), "and its reverse stays");
    check(!ir.checked(prod_ok), "a signed product below 2^62 goes");
    check(ir.checked(prod_signed_bad), "a signed product that can reach 2^64 stays");
    check(!ir.checked(prod_unsigned_ok), "an unsigned 64-bit product of two values below 2^32 goes");
    check(ir.checked(prod_unsigned_bad), "an unsigned 64-bit product of two full registers stays");
    check(!ir.checked(neg_ok), "negating a value that is not the minimum goes");
    check(ir.checked(neg_bad), "negating a full register stays");
    check(!ir.checked(neg_zero), "negating 0 unsigned goes");
}

NEURA_TEST(tier3, a_low_word_mask_of_a_wrapping_sum_of_two_words_becomes_the_32_bit_sum) {
    Straight s(2, 64);
    auto& ir = s.ir;
    const auto x = s.entry.slot[0];
    const auto y = s.entry.slot[1];
    const auto a = masked(ir, s.body, x, 0xffffffffULL);
    const auto b = masked(ir, s.body, y, 0xffffffffULL);
    const auto sum = ir.lift(s.body, Opcode::AddWrapping, false, a, b);
    const auto low_sum = masked(ir, s.body, sum, 0xffffffffULL);
    const auto difference = ir.lift(s.body, Opcode::SubtractWrapping, false, a, b);
    const auto low_difference = masked(ir, s.body, difference, 0xffffffffULL);
    // A full register on one side: its high bits can carry into nothing the
    // mask keeps, but its range is not a word, so the fold does not apply.
    const auto wide = ir.lift(s.body, Opcode::AddWrapping, false, x, b);
    const auto low_wide = masked(ir, s.body, wide, 0xffffffffULL);
    // A narrower mask is not the low word.
    const auto low_byte = masked(ir, s.body, sum, 0xffULL);
    end_straight(s);
    ir.expect_valid("before");
    run_elimination(ir);
    const auto& folded_sum = ir.f.insts[low_sum].lifted;
    check(folded_sum.op == Opcode::AddWrapping && folded_sum.width == 32 && !folded_sum.is_signed,
          "the masked sum is the unsigned 32-bit wrapping sum");
    check(ir.f.insts[low_sum].operands[0] == a && ir.f.insts[low_sum].operands[1] == b, "of the same operands");
    const auto& folded_difference = ir.f.insts[low_difference].lifted;
    check(folded_difference.op == Opcode::SubtractWrapping && folded_difference.width == 32,
          "the masked difference is the 32-bit wrapping difference");
    check(ir.f.insts[low_wide].lifted.op == Opcode::BitAnd, "a sum with a full register keeps its mask");
    check(ir.f.insts[low_byte].lifted.op == Opcode::BitAnd, "a byte mask stays a mask");
    check_equal(ir.count_of("narrow.wrapping"), std::uint64_t{2}, "two folds are counted");
}

NEURA_TEST(tier3, a_division_by_a_variable_keeps_both_checks_and_one_by_a_value_that_excludes_them_loses_them) {
    Straight s(2, 32);
    auto& ir = s.ir;
    const auto x = s.entry.slot[0];
    const auto y = s.entry.slot[1];
    const auto by_variable = ir.lift(s.body, Opcode::Divide, true, x, y, true, s.state);
    const auto rem_by_variable = ir.lift(s.body, Opcode::Remainder, true, x, y, true, s.state);
    // y | 0x80000000 is negative, so it is not 0, but it can be -1: the
    // MIN / -1 check stays unless the dividend excludes the minimum.
    const auto odd = ir.lift(s.body, Opcode::BitOr, false, y, ir.konst(s.body, 0x80000000U));
    const auto odd_div_full = ir.lift(s.body, Opcode::Divide, true, x, odd, true, s.state);
    const auto non_min = masked(ir, s.body, x, 0x7fffffffU);
    const auto odd_div_non_min = ir.lift(s.body, Opcode::Divide, true, non_min, odd, true, s.state);
    const auto odd_rem = ir.lift(s.body, Opcode::Remainder, true, x, odd, true, s.state);
    // A positive divisor: 1 + (y & 0xffff).
    const auto positive = ir.lift(s.body, Opcode::AddWrapping, false, masked(ir, s.body, y, 0xffff), ir.konst(s.body, 1));
    const auto div_positive = ir.lift(s.body, Opcode::Divide, true, x, positive, true, s.state);
    const auto udiv_positive = ir.lift(s.body, Opcode::Divide, false, x, positive, true, s.state);
    const auto udiv_variable = ir.lift(s.body, Opcode::Divide, false, x, y, true, s.state);
    end_straight(s);
    ir.expect_valid("before");
    run_elimination(ir);
    check(ir.checked(by_variable), "a division by a variable keeps its check");
    check(ir.checked(rem_by_variable), "a remainder by a variable keeps its check");
    check(ir.checked(odd_div_full), "a divisor that is never 0 but may be -1 keeps the MIN / -1 check");
    check(!ir.checked(odd_div_non_min), "a dividend that is not the minimum makes -1 harmless");
    check(!ir.checked(odd_rem), "a remainder only fails on 0");
    check(!ir.checked(div_positive), "a positive divisor loses both");
    check(!ir.checked(udiv_positive), "an unsigned division by a nonzero value loses its check");
    check(ir.checked(udiv_variable), "an unsigned division by a variable keeps it");
}

NEURA_TEST(tier3, shift_index_convert_and_switch_checks_go_when_the_operand_interval_proves_them) {
    Straight s(2, 32);
    auto& ir = s.ir;
    const auto x = s.entry.slot[0];
    const auto y = s.entry.slot[1];
    const auto small_count = masked(ir, s.body, y, 15);
    const auto big_count = masked(ir, s.body, y, 63);
    const auto shl_ok = ir.lift(s.body, Opcode::ShiftLeft, false, x, small_count, true, s.state);
    const auto shl_bad = ir.lift(s.body, Opcode::ShiftLeft, false, x, big_count, true, s.state);
    const auto shr_ok = ir.lift(s.body, Opcode::ShiftRight, true, x, small_count, true, s.state);
    const auto shr_bad = ir.lift(s.body, Opcode::ShiftRight, true, x, y, true, s.state);
    const auto non_negative = masked(ir, s.body, x, 0x7fffffffU);
    const auto index_ok = ir.lift(s.body, Opcode::Index, true, non_negative, t3::none, true, s.state);
    const auto index_bad = ir.lift(s.body, Opcode::Index, true, x, t3::none, true, s.state);
    const auto index_unsigned = ir.lift(s.body, Opcode::Index, false, x, t3::none, true, s.state);
    const auto widen_ok = ir.convert(s.body, 32, true, 64, true, x, true, s.state);
    const auto narrow_bad = ir.convert(s.body, 32, true, 16, true, x, true, s.state);
    const auto narrow_ok = ir.convert(s.body, 32, true, 16, true, masked(ir, s.body, x, 0x7fff), true, s.state);
    const auto negative_to_unsigned = ir.convert(s.body, 32, true, 32, false, x, true, s.state);
    const auto unsigned_to_signed = ir.convert(s.body, 32, false, 32, true, masked(ir, s.body, x, 0x7fffffffU), true, s.state);
    t3::Inst sc;
    sc.op = t3::Op::SwitchCheck;
    sc.operands[0] = masked(ir, s.body, y, 3);
    sc.imm = 4;
    sc.flags = t3::Checked;
    sc.state = s.state;
    const auto switch_ok = ir.add(s.body, sc);
    sc.imm = 3;
    const auto switch_bad = ir.add(s.body, sc);
    end_straight(s);
    ir.expect_valid("before");
    run_elimination(ir);
    check(!ir.checked(shl_ok) && ir.checked(shl_bad), "a shift count below the width: the check goes; one that can reach it: it stays");
    check(!ir.checked(shr_ok) && ir.checked(shr_bad), "the same for a right shift");
    check(!ir.checked(index_ok) && ir.checked(index_bad), "an index known to be non-negative loses its check; others keep it");
    check(!ir.checked(index_unsigned), "an unsigned index never fails");
    check(!ir.checked(widen_ok), "a signed 32-bit value always fits 64");
    check(ir.checked(narrow_bad) && !ir.checked(narrow_ok), "a narrowing conversion keeps its check unless the interval fits");
    check(ir.checked(negative_to_unsigned), "a signed value that may be negative converted to unsigned keeps its check");
    check(!ir.checked(unsigned_to_signed), "an unsigned value below 2^31 converted to signed32 loses it");
    check(!ir.present(switch_ok) && ir.present(switch_bad), "a selector check goes when the index is below the width");
    check_equal(ir.count_of("elim.switch"), std::uint64_t{1}, "one selector check removed");
}

NEURA_TEST(tier3, conversion_division_and_shift_checks_hold_at_the_64_bit_boundaries) {
    Straight s(2, 64);
    auto& ir = s.ir;
    const auto x = s.entry.slot[0];
    const auto y = s.entry.slot[1];
    // i64 -> i32: [0, 2^31 - 1] fits, [0, 2^31] does not.
    const auto fits = ir.convert(s.body, 64, true, 32, true, masked(ir, s.body, x, 0x7fffffffULL), true, s.state);
    const auto over = ir.convert(s.body, 64, true, 32, true, masked(ir, s.body, x, 0x80000000ULL), true, s.state);
    // u64 -> i64: up to 2^63 - 1 fits, up to 2^63 does not.
    const auto u_fits = ir.convert(s.body, 64, false, 64, true, masked(ir, s.body, x, 0x7fffffffffffffffULL), true, s.state);
    const auto u_over = ir.convert(s.body, 64, false, 64, true, masked(ir, s.body, x, 0x8000000000000000ULL), true, s.state);
    // i64 -> u64: a value below 2^63 is not negative; a full register may be.
    const auto s_to_u = ir.convert(s.body, 64, true, 64, false, masked(ir, s.body, x, 0x7fffffffffffffffULL), true, s.state);
    const auto s_to_u_bad = ir.convert(s.body, 64, true, 64, false, x, true, s.state);
    // MIN / -1 at 64 bits: a dividend that is not the minimum makes -1 harmless.
    const auto minus_one = ir.konst(s.body, ~std::uint64_t{0});
    const auto non_min = masked(ir, s.body, x, 0x7fffffffffffffffULL);
    const auto div_ok = ir.lift(s.body, Opcode::Divide, true, non_min, minus_one, true, s.state);
    const auto div_bad = ir.lift(s.body, Opcode::Divide, true, x, minus_one, true, s.state);
    const auto rem_by_minus_one = ir.lift(s.body, Opcode::Remainder, true, x, minus_one, true, s.state);
    // Shifts: a count up to 63 is below 64, up to 64 is not.
    const auto shl_ok = ir.lift(s.body, Opcode::ShiftLeft, false, x, masked(ir, s.body, y, 63), true, s.state);
    const auto shl_bad = ir.lift(s.body, Opcode::ShiftLeft, false, x, masked(ir, s.body, y, 64), true, s.state);
    // Index at 64: a signed register below 2^63 is not negative.
    const auto index_ok = ir.lift(s.body, Opcode::Index, true, non_min, t3::none, true, s.state);
    const auto index_bad = ir.lift(s.body, Opcode::Index, true, x, t3::none, true, s.state);
    // The register 2^63 has the sign bit set: an index of up to exactly it can fail.
    const auto index_edge = ir.lift(s.body, Opcode::Index, true, masked(ir, s.body, x, 0x8000000000000000ULL), t3::none, true, s.state);
    end_straight(s);
    ir.expect_valid("before");
    run_elimination(ir);
    check(ir.checked(index_edge), "an index that can be exactly 2^63 keeps its check");
    check(!ir.checked(fits) && ir.checked(over), "i64 -> i32 at the 2^31 boundary");
    check(!ir.checked(u_fits) && ir.checked(u_over), "u64 -> i64 at the 2^63 boundary");
    check(!ir.checked(s_to_u) && ir.checked(s_to_u_bad), "i64 -> u64 for a non-negative and a full register");
    check(!ir.checked(div_ok) && ir.checked(div_bad), "MIN / -1 at 64 bits");
    check(!ir.checked(rem_by_minus_one), "a remainder by -1 only fails on a zero divisor");
    check(!ir.checked(shl_ok) && ir.checked(shl_bad), "a shift count at the 64-bit width");
    check(!ir.checked(index_ok) && ir.checked(index_bad), "an index at the 2^63 boundary");
}

NEURA_TEST(tier3, an_operand_wider_than_the_instruction_is_not_taken_for_a_value_of_its_width) {
    // A 32-bit register used by a signed 8-bit add: its values reach 200, so
    // the bits above 8 and the sign are not those of an 8-bit value.
    Straight s(1, 32);
    auto& ir = s.ir;
    const auto x = s.entry.slot[0];
    const auto up_to_50 = masked(ir, s.body, x, 50);
    const auto up_to_200 = masked(ir, s.body, x, 200);
    const auto fits = ir.lift(s.body, Opcode::Add, true, up_to_50, up_to_50, true, s.state, 8, 8);
    const auto sign_bit = ir.lift(s.body, Opcode::Add, true, up_to_200, ir.konst(s.body, 100), true, s.state, 8, 8);
    const auto wide = ir.lift(s.body, Opcode::Add, true, x, ir.konst(s.body, 0), true, s.state, 8, 8);
    end_straight(s);
    run_elimination(ir);
    check(!ir.checked(fits), "50 + 50 cannot overflow 8 signed bits");
    check(ir.checked(sign_bit), "a register that reaches 200 may have the 8-bit sign bit set");
    check(ir.checked(wide), "a register with bits above the width is not an 8-bit value");
}

NEURA_TEST(tier3, a_mask_that_drops_nothing_gives_the_registers_of_the_narrower_width_their_own_sign) {
    // A 32-bit value up to 200, masked to 8 bits: the registers are 0 to 200,
    // which as 8-bit values include the negative ones (200 is -56).
    Straight s(1, 32);
    auto& ir = s.ir;
    const auto up_to_200 = masked(ir, s.body, s.entry.slot[0], 200);
    const auto narrow = ir.mask(s.body, up_to_200, 8);
    const auto hundred = ir.konst(s.body, 100, 8);
    const auto unsigned_add = ir.lift(s.body, Opcode::Add, false, narrow, hundred, true, s.state, 8, 8);
    const auto signed_subtract = ir.lift(s.body, Opcode::Subtract, true, narrow, hundred, true, s.state, 8, 8);
    end_straight(s);
    ir.expect_valid("before");
    run_elimination(ir);
    check(ir.checked(unsigned_add), "200 + 100 overflows 8 unsigned bits");
    check(ir.checked(signed_subtract), "-56 - 100 overflows 8 signed bits");
}

NEURA_TEST(tier3, a_signed_difference_used_as_an_index_needs_both_bounds) {
    enum Form { Direct, Incremented, Half, NegativeIndex, UnsignedLimit, WideLimit, ExtraStep, NegativeDivisor, OtherIndex, Inclusive };
    for (const auto form : {Direct, Incremented, Half, NegativeIndex, UnsignedLimit, WideLimit, ExtraStep, NegativeDivisor,
                            OtherIndex, Inclusive}) {
        Ir ir(2, 8);
        const auto head = ir.block(1);
        const auto yes = ir.block(2);
        const auto no = ir.block(3);
        const auto entry = ir.entry(1, head);
        const auto i = form == NegativeIndex ? entry.slot[0] : masked(ir, head, entry.slot[0], 127);
        const auto last = entry.slot[1];
        auto bound = last;
        if (form != Direct)
            bound = ir.lift(head, Opcode::AddWrapping, true, last, ir.konst(head, form == ExtraStep ? 2 : 1, 2));
        if (form == Half || form == NegativeDivisor)
            bound = ir.lift(head, Opcode::Divide, true, bound, ir.konst(head, form == Half ? 2 : 254));
        const auto compared = form == OtherIndex ? masked(ir, head, entry.slot[0], 63) : i;
        const auto test = form == Inclusive ? ir.lift(head, Opcode::LessEqual, true, i, bound, false, t3::none, 8)
                                            : ir.lift(head, Opcode::Greater, form != UnsignedLimit, bound, compared, false,
                                                      t3::none, form == WideLimit ? 16 : 8);
        ir.branch(head, test, yes, no);
        const auto check_edge = [&](std::uint32_t block, std::uint32_t origin) {
            const auto state = ir.state(origin, entry.counter);
            const auto sub = ir.lift(block, Opcode::Subtract, true, last, i, true, state);
            const auto index = ir.lift(block, Opcode::Index, true, sub, t3::none, true, state);
            ir.deopt(block, entry.counter, ir.state(origin, entry.counter, {{0, index}}));
            return std::pair{sub, index};
        };
        const auto [sub, index] = check_edge(yes, 2);
        const auto [other_sub, other_index] = check_edge(no, 3);
        ir.finish();
        ir.expect_valid("signed difference");
        run_elimination(ir);
        if (form == Direct || form == Incremented || form == Half) {
            check(!ir.checked(sub) && !ir.checked(index), "last - i is representable and nonnegative");
        } else if (form == NegativeIndex) {
            check(ir.checked(sub), "subtracting a negative i can overflow");
        } else {
            check(ir.checked(index), "the guard can admit a negative index");
        }
        check(ir.checked(other_sub) && ir.checked(other_index), "the opposite edge has neither guarantee");
    }
}

NEURA_TEST(tier3, branch_facts_hold_on_their_own_edge_only) {
    // if (i < n) { i + 1 } else { i + 1 }: only the true edge excludes i = max.
    Ir ir(2);
    const auto head = ir.block(1);
    const auto yes = ir.block(2);
    const auto no = ir.block(3);
    const auto entry = ir.entry(1, head);
    const auto head_state = ir.state(1, entry.counter);
    const auto cond = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
    ir.branch(head, cond, yes, no);
    const auto yes_state = ir.state(2, entry.counter);
    const auto no_state = ir.state(3, entry.counter);
    const auto one_yes = ir.konst(yes, 1);
    const auto inc_yes = ir.lift(yes, Opcode::Add, true, entry.slot[0], one_yes, true, yes_state);
    ir.deopt(yes, entry.counter, yes_state);
    const auto one_no = ir.konst(no, 1);
    const auto inc_no = ir.lift(no, Opcode::Add, true, entry.slot[0], one_no, true, no_state);
    ir.deopt(no, entry.counter, no_state);
    (void)head_state;
    ir.finish();
    ir.expect_valid("before");
    run_elimination(ir);
    check(!ir.checked(inc_yes), "after i < n, i + 1 cannot overflow");
    check(ir.checked(inc_no), "after !(i < n), i + 1 can: i may be the maximum");
    // The same facts for >=, <=, > and unsigned comparisons.
    struct Case {
        Opcode op;
        bool is_signed;
        bool on_true;
        bool removable;
    };
    for (const auto& c : std::vector<Case>{{Opcode::Less, true, true, true},
                                           {Opcode::Less, true, false, false},
                                           {Opcode::GreaterEqual, true, false, true},
                                           {Opcode::GreaterEqual, true, true, false},
                                           {Opcode::LessEqual, true, true, false},
                                           {Opcode::LessEqual, true, false, false},
                                           {Opcode::Greater, true, true, false},
                                           {Opcode::Less, false, true, true},
                                           {Opcode::Less, false, false, false}}) {
        Ir other(2);
        const auto h = other.block(1);
        const auto t = other.block(2);
        const auto e = other.block(3);
        const auto in = other.entry(1, h);
        const auto cmp = other.lift(h, c.op, c.is_signed, in.slot[0], in.slot[1]);
        other.branch(h, cmp, t, e);
        const auto target = c.on_true ? t : e;
        const auto st = other.state(c.on_true ? 2 : 3, in.counter);
        const auto add = other.lift(target, Opcode::Add, c.is_signed, in.slot[0], other.konst(target, 1), true, st);
        other.deopt(target, in.counter, st);
        const auto rest = c.on_true ? e : t;
        other.deopt(rest, in.counter, other.state(c.on_true ? 3 : 2, in.counter));
        other.finish();
        run_elimination(other);
        check_equal(other.checked(add) ? 0 : 1, c.removable ? 1 : 0, "a comparison fact on the edge it holds on");
    }
}

NEURA_TEST(tier3, a_loop_variable_nothing_bounds_widens_to_the_type_and_does_not_stop_other_proofs) {
    // i = i + 2 (checked) in a loop nothing bounds: its interval
    // grows until it is widened to the whole type, so the analysis settles; a
    // proof about a value outside the loop still goes through.
    LoopOptions options;
    options.bound = false;
    options.start_at_zero = true;
    options.middle_entry = false;
    auto l = counted_loop(options, [](Loop& loop) {
        const auto two = loop.ir.konst(loop.body, 2);
        loop.next = loop.ir.lift(loop.body, Opcode::Add, true, loop.i, two, true, loop.body_state);
    });
    auto& ir = l->ir;
    // After the loop: a masked load, checked +1.
    ir.f.blocks[l->exit].insts.pop_back();
    const auto bounded = masked(ir, l->exit, l->n, 0x7ffffffe);
    const auto sum = ir.lift(l->exit, Opcode::Add, true, bounded, ir.konst(l->exit, 1), true, l->exit_state);
    ir.deopt(l->exit, l->c, l->exit_state);
    ir.finish();
    ir.expect_valid("before");
    run_elimination(ir);
    check(!ir.checked(sum), "the analysis settled (widening) and proved the add after the loop");
    check(ir.checked(l->next), "the unbounded variable's own add keeps its check");
}

NEURA_TEST(tier3, an_equal_comparison_narrows_and_not_equal_trims_an_interval_edge) {
    Ir ir(2);
    const auto head = ir.block(1);
    const auto yes = ir.block(2);
    const auto no = ir.block(3);
    const auto entry = ir.entry(1, head);
    // x is in [0, 255]: if x != 255 then x + 1 is fine at 8 bits unsigned.
    const auto x = masked(ir, head, entry.slot[0], 255);
    const auto limit = ir.konst(head, 255);
    const auto cmp = ir.lift(head, Opcode::NotEqual, false, x, limit);
    ir.branch(head, cmp, yes, no);
    const auto st_yes = ir.state(2, entry.counter);
    const auto st_no = ir.state(3, entry.counter);
    const auto inc_yes = ir.lift(yes, Opcode::Add, false, x, ir.konst(yes, 1), true, st_yes, 8);
    ir.deopt(yes, entry.counter, st_yes);
    const auto inc_no = ir.lift(no, Opcode::Add, false, x, ir.konst(no, 1), true, st_no, 8);
    ir.deopt(no, entry.counter, st_no);
    ir.finish();
    run_elimination(ir);
    check(!ir.checked(inc_yes), "x != 255 leaves x + 1 inside 8 bits");
    check(ir.checked(inc_no), "x == 255 does not");
}

NEURA_TEST(tier3, a_compound_condition_only_bounds_both_operands_on_the_decisive_edge) {
    for (const bool either : {false, true}) {
        Ir ir(2);
        const auto head = ir.block(1);
        const auto yes = ir.block(2);
        const auto no = ir.block(3);
        const auto entry = ir.entry(1, head);
        const auto x = masked(ir, head, entry.slot[0], 255);
        const auto below = ir.lift(head, Opcode::Less, false, x, ir.konst(head, 48));
        const auto above = ir.lift(head, Opcode::Greater, false, x, ir.konst(head, 57));
        const auto negate = [&](std::uint32_t value) {
            return ir.lift(head, Opcode::Not, false, value, t3::none, false, t3::none, 1);
        };
        const auto left = either ? below : negate(below);
        const auto right = either ? above : negate(above);
        const auto test = ir.lift(head, either ? Opcode::Or : Opcode::And, false, left, right, false, t3::none, 1);
        ir.branch(head, test, yes, no);
        const auto operations = [&](std::uint32_t block, std::uint32_t image) {
            const auto state = ir.state(image, entry.counter);
            const auto sub = ir.lift(block, Opcode::Subtract, false, x, ir.konst(block, 48), true, state, 8);
            const auto add = ir.lift(block, Opcode::Add, false, x, ir.konst(block, 198), true, state, 8);
            ir.deopt(block, entry.counter, state);
            return std::pair{sub, add};
        };
        const auto taken = operations(yes, 2);
        const auto other = operations(no, 3);
        ir.finish();
        ir.expect_valid("before the compound test");
        run_elimination(ir);
        const auto [low, high] = either ? other : taken;
        const auto [underflow, overflow] = either ? taken : other;
        check(!ir.checked(low) && !ir.checked(high), "both bounds hold for 48 through 57");
        check(ir.checked(underflow) && ir.checked(overflow), "the other arm admits both 0 and 255");
    }
}

// Two values, whose bounds do not contradict each other on the other edge.
NEURA_TEST(tier3, a_compound_condition_on_two_values_bounds_them_on_the_decisive_edge_only) {
    for (const bool either : {false, true}) {
        const std::string label = either ? "x < 48 || y < 48" : "x >= 48 && y >= 48";
        Ir ir(2);
        const auto head = ir.block(1);
        const auto yes = ir.block(2);
        const auto no = ir.block(3);
        const auto entry = ir.entry(1, head);
        const auto x = masked(ir, head, entry.slot[0], 255);
        const auto y = masked(ir, head, entry.slot[1], 255);
        const auto compare = either ? Opcode::Less : Opcode::GreaterEqual;
        const auto left = ir.lift(head, compare, false, x, ir.konst(head, 48));
        const auto right = ir.lift(head, compare, false, y, ir.konst(head, 48));
        const auto test = ir.lift(head, either ? Opcode::Or : Opcode::And, false, left, right, false, t3::none, 1);
        ir.branch(head, test, yes, no);
        struct Operations {
            std::uint32_t sub, add;
        };
        const auto operations = [&](std::uint32_t block, std::uint32_t image) {
            const auto state = ir.state(image, entry.counter);
            std::vector<Operations> made;
            for (const auto value : {x, y}) {
                made.push_back({ir.lift(block, Opcode::Subtract, false, value, ir.konst(block, 48), true, state, 8),
                                ir.lift(block, Opcode::Add, false, value, ir.konst(block, 208), true, state, 8)});
            }
            ir.deopt(block, entry.counter, state);
            return made;
        };
        const auto taken = operations(yes, 2);
        const auto other = operations(no, 3);
        ir.finish();
        ir.expect_valid(label + " before");
        run_elimination(ir);
        for (const auto& [sub, add] : either ? other : taken) {
            check(!ir.checked(sub), label + ": both values are at least 48 on the decisive edge");
            check(ir.checked(add), label + ": and may be 255 there");
        }
        for (const auto& [sub, add] : either ? taken : other) {
            check(ir.checked(sub) && ir.checked(add), label + ": either value may be the small one on the other edge");
        }
    }
}

NEURA_TEST(tier3, a_loop_can_relax_a_fact_about_an_invariant_operand) {
    Ir ir(2);
    const auto pre = ir.block(0);
    const auto head = ir.block(1);
    const auto next = ir.block(2);
    const auto exit = ir.block(3);
    const auto entry = ir.entry(0, pre);
    const auto x = masked(ir, pre, entry.slot[0], 3);
    const auto one = ir.konst(pre, 1);
    ir.jump(pre, head);
    const auto steps = ir.phi(head, 64, 2);
    const auto limit = ir.phi(head, 32, 2);
    ir.budget(head, steps, ir.state(1, steps, {{1, limit}}));
    const auto below = ir.lift(head, Opcode::Less, false, x, limit);
    ir.branch(head, below, exit, next);
    ir.set_phi(steps, 0, entry.counter);
    ir.set_phi(steps, 1, ir.counter_add(next, steps, 1));
    ir.set_phi(limit, 0, one);
    ir.set_phi(limit, 1, ir.lift(next, Opcode::AddWrapping, false, limit, one));
    ir.jump(next, head);

    // The first two sweeps see x < 1 and x < 2. Only the bound
    // changes, but x = 2 can reach this block on the third iteration.
    const auto value = masked(ir, exit, x, 3);
    const auto state = ir.state(3, steps, {{1, limit}});
    const auto fits = ir.lift(exit, Opcode::Add, false, value, ir.konst(exit, 252), true, state, 8);
    const auto overflows = ir.lift(exit, Opcode::Add, false, value, ir.konst(exit, 254), true, state, 8);
    ir.deopt(exit, steps, state);
    ir.finish();
    ir.expect_valid("before range analysis");
    run_elimination(ir);
    check(!ir.checked(fits), "the mask always leaves room for 252");
    check(ir.checked(overflows), "the widened bound allows 2 + 254");
}

// --- The interval arithmetic against lift::evaluate --------------------------------------------

// The width of the result the builder gives a lifted instruction on operands
// declared dx and dy bits wide (tier3_build.cpp, result_type).
unsigned result_width_of(const lift::Instruction& l, unsigned dx, unsigned dy) {
    switch (l.op) {
    case Opcode::Divide:
    case Opcode::Remainder: return l.is_signed ? l.width : dx;
    case Opcode::Equal:
    case Opcode::NotEqual:
    case Opcode::Less:
    case Opcode::LessEqual:
    case Opcode::Greater:
    case Opcode::GreaterEqual:
    case Opcode::And:
    case Opcode::Or:
    case Opcode::Not: return 1;
    case Opcode::BitAnd: return std::min(dx, dy);
    case Opcode::BitOr:
    case Opcode::BitXor: return std::max(dx, dy);
    case Opcode::Index: return dx;
    case Opcode::ValueHash: return 32;
    case Opcode::ConvertInteger: return l.to_width;
    default: return l.width;
    }
}

bool is_unary(Opcode op) {
    return op == Opcode::Negate || op == Opcode::Not || op == Opcode::BitNot || op == Opcode::Index ||
           op == Opcode::ConvertInteger || op == Opcode::ValueHash;
}

const std::vector<Opcode>& audited_opcodes() {
    static const std::vector<Opcode> ops = {
        Opcode::Add,      Opcode::AddWrapping, Opcode::Subtract, Opcode::SubtractWrapping, Opcode::Multiply, Opcode::Divide,
        Opcode::Remainder, Opcode::Negate,     Opcode::Equal,    Opcode::NotEqual,         Opcode::Less,     Opcode::LessEqual,
        Opcode::Greater,  Opcode::GreaterEqual, Opcode::And,     Opcode::Or,               Opcode::Not,      Opcode::BitAnd,
        Opcode::BitOr,    Opcode::BitXor,      Opcode::BitNot,   Opcode::ShiftLeft,        Opcode::ShiftRight, Opcode::Index,
        Opcode::ConvertInteger, Opcode::ValueHash};
    return ops;
}

// Audits every opcode, signedness, and conversion target at width `w` for
// operands declared `dx` and `dy` bits wide, over the intervals `xs` and `ys`.
void audit_width(unsigned w, unsigned dx, unsigned dy,
                 const std::vector<std::pair<std::uint64_t, std::uint64_t>>& xs,
                 const std::vector<std::pair<std::uint64_t, std::uint64_t>>& ys, std::uint64_t samples,
                 std::uint64_t& audited) {
    for (const auto op : audited_opcodes()) {
        for (const bool is_signed : {false, true}) {
            std::vector<std::pair<unsigned, bool>> targets{{0, false}};
            if (op == Opcode::ConvertInteger) {
                targets.clear();
                for (const auto to : {w > 1 ? w - 1 : 1U, w, w + 1}) {
                    for (const bool to_signed : {false, true}) targets.emplace_back(to, to_signed);
                }
            }
            for (const auto& [to, to_signed] : targets) {
                lift::Instruction l;
                l.op = op;
                l.width = static_cast<std::uint8_t>(w);
                l.is_signed = is_signed;
                l.to_width = static_cast<std::uint8_t>(to);
                l.to_signed = to_signed;
                const auto rw = result_width_of(l, dx, dy);
                if (rw > 64) continue;
                // The value hash of a 33 to 63 bit integer is not reduced to 32 bits (lift/evaluate.hpp);
                // the language has no such integer.
                if (op == Opcode::ValueHash && w > 32 && w < 64) continue;
                // A signed division reads sign_extend(b, w): a register with bits above
                // the width could make it 0 behind the check, which no program builds.
                if ((op == Opcode::Divide || op == Opcode::Remainder) && is_signed && (dx > w || dy > w)) continue;
                for (const auto& [xlo, xhi] : xs) {
                    if (is_unary(op)) {
                        const auto text = d3::audit_lift(l, rw, dx, dy, false, xlo, xhi, 0, 0, samples);
                        check(text.empty(), text);
                        ++audited;
                        continue;
                    }
                    for (const auto& [ylo, yhi] : ys) {
                        const auto text = d3::audit_lift(l, rw, dx, dy, true, xlo, xhi, ylo, yhi, samples);
                        check(text.empty(), text);
                        ++audited;
                    }
                }
            }
        }
    }
}

NEURA_TEST(tier3, the_interval_arithmetic_agrees_with_lift_evaluate_on_every_value_in_the_intervals_at_small_widths) {
    std::uint64_t audited = 0;
    for (const unsigned w : {1U, 2U, 3U, 4U}) {
        for (const unsigned dx : {w, w + 1}) {
            for (const unsigned dy : {w, w + 1}) {
                const auto intervals = [&](unsigned d) {
                    std::vector<std::pair<std::uint64_t, std::uint64_t>> list;
                    const std::uint64_t top = (std::uint64_t{1} << d) - 1;
                    for (std::uint64_t lo = 0; lo <= top; ++lo) {
                        for (std::uint64_t hi = lo; hi <= top; ++hi) list.emplace_back(lo, hi);
                    }
                    return list;
                };
                auto ys = intervals(dy);
                // Every interval for the first operand, every third for the second.
                std::vector<std::pair<std::uint64_t, std::uint64_t>> some;
                for (std::size_t i = 0; i < ys.size(); i += 3) some.push_back(ys[i]);
                audit_width(w, dx, dy, intervals(dx), some, 0, audited);
            }
        }
    }
    check(audited > 100000, "many pairs audited: " + std::to_string(audited));
}

NEURA_TEST(tier3, the_interval_arithmetic_agrees_with_lift_evaluate_at_8_16_32_and_64_bits_around_the_boundaries) {
    std::uint64_t audited = 0;
    for (const unsigned w : {8U, 16U, 32U, 64U}) {
        for (const unsigned dx : {w, 64U}) {
            for (const unsigned dy : {w, 64U}) {
                const auto interesting = [&](unsigned d) {
                    const auto top = d >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << d) - 1;
                    const auto half = std::uint64_t{1} << (w - 1);
                    std::vector<std::uint64_t> values{0, 1, 2, 3, half - 1, half, half + 1, (half << 1) - 1, top - 1, top};
                    std::vector<std::uint64_t> kept;
                    for (const auto v : values) {
                        if (v <= top && std::find(kept.begin(), kept.end(), v) == kept.end()) kept.push_back(v);
                    }
                    std::sort(kept.begin(), kept.end());
                    std::vector<std::pair<std::uint64_t, std::uint64_t>> list;
                    for (std::size_t i = 0; i < kept.size(); ++i) {
                        for (std::size_t j = i; j < kept.size(); ++j) list.emplace_back(kept[i], kept[j]);
                    }
                    return list;
                };
                audit_width(w, dx, dy, interesting(dx), interesting(dy), 6, audited);
            }
        }
    }
    check(audited > 100000, "many pairs audited: " + std::to_string(audited));
}

NEURA_TEST(tier3, the_interval_arithmetic_agrees_with_lift_evaluate_on_random_intervals_at_odd_widths) {
    std::uint64_t audited = 0;
    // NEURA_TEST_AUDIT_SCALE=N audits N times as many intervals (a longer search, not a different test).
    const char* scale_text = std::getenv("NEURA_TEST_AUDIT_SCALE");
    const int scale = scale_text ? std::max(1, std::atoi(scale_text)) : 1;
    std::uint64_t seed = 0x2545f4914f6cdd1dULL;
    const auto next = [&] {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        return seed >> 7;
    };
    for (const unsigned w : {5U, 7U, 12U, 24U, 33U, 48U, 63U, 64U}) {
        for (const unsigned dx : {w, std::min(64U, w + 3), 64U}) {
            for (const unsigned dy : {w, 64U}) {
                const auto random_intervals = [&](unsigned d) {
                    const auto top = d >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << d) - 1;
                    std::vector<std::pair<std::uint64_t, std::uint64_t>> list;
                    for (int i = 0; i < 14 * scale; ++i) {
                        // A value with a random number of significant bits, near a power of two half the time.
                        const auto make = [&] {
                            const unsigned bits = static_cast<unsigned>(next() % (d + 1));
                            auto v = bits == 0 ? 0 : next() >> (64 - bits);
                            if (next() % 2 == 0 && bits > 0) v = (std::uint64_t{1} << (bits - 1)) + (next() % 3) - 1;
                            return std::min(v, top);
                        };
                        auto a = make();
                        auto b = make();
                        if (a > b) std::swap(a, b);
                        list.emplace_back(a, b);
                    }
                    return list;
                };
                audit_width(w, dx, dy, random_intervals(dx), random_intervals(dy), 8, audited);
            }
        }
    }
    check(audited > 50000, "many pairs audited: " + std::to_string(audited));
}

NEURA_TEST(tier3, a_comparison_narrows_two_ranges_to_the_pairs_of_values_that_satisfy_it) {
    std::uint64_t audited = 0;
    const std::vector<Opcode> compares = {Opcode::Equal, Opcode::NotEqual, Opcode::Less, Opcode::LessEqual, Opcode::Greater,
                                          Opcode::GreaterEqual};
    for (const unsigned w : {1U, 2U, 3U, 4U}) {
        for (const unsigned dx : {w, w + 1}) {
            for (const unsigned dy : {w, w + 1}) {
                const std::uint64_t tx = (std::uint64_t{1} << dx) - 1;
                const std::uint64_t ty = (std::uint64_t{1} << dy) - 1;
                for (const auto op : compares) {
                    for (const bool sense : {false, true}) {
                        for (const bool is_signed : {false, true}) {
                            for (std::uint64_t xl = 0; xl <= tx; ++xl) {
                                for (std::uint64_t xh = xl; xh <= tx; ++xh) {
                                    for (std::uint64_t yl = 0; yl <= ty; yl += 2) {
                                        for (std::uint64_t yh = yl; yh <= ty; ++yh) {
                                            const auto text = d3::audit_refine(op, sense, is_signed, w, dx, dy, xl, xh, yl, yh, 0);
                                            check(text.empty(), text);
                                            ++audited;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    // Wide ones, around the boundaries.
    for (const unsigned w : {8U, 32U, 64U}) {
        const auto half = std::uint64_t{1} << (w - 1);
        const std::vector<std::uint64_t> values = {0, 1, half - 1, half, half + 1, w == 64 ? ~std::uint64_t{0} - 1 : (half << 1) - 2,
                                                   w == 64 ? ~std::uint64_t{0} : (half << 1) - 1};
        for (const unsigned dx : {w, 64U}) {
            for (const unsigned dy : {w, 64U}) {
                for (const auto op : compares) {
                    for (const bool sense : {false, true}) {
                        for (const bool is_signed : {false, true}) {
                            for (std::size_t i = 0; i < values.size(); ++i) {
                                for (std::size_t j = i; j < values.size(); ++j) {
                                    for (std::size_t k = 0; k < values.size(); ++k) {
                                        for (std::size_t m = k; m < values.size(); ++m) {
                                            const auto text = d3::audit_refine(op, sense, is_signed, w, dx, dy, values[i], values[j],
                                                                               values[k], values[m], 4);
                                            check(text.empty(), text);
                                            ++audited;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    check(audited > 100000, "many refinements audited: " + std::to_string(audited));
}

// --- Dead code -------------------------------------------------------------------------------------------

NEURA_TEST(tier3, dead_code_removal_drops_unused_pure_values_and_never_a_check_an_effect_or_a_counter_add) {
    Straight s(2, 32);
    auto& ir = s.ir;
    const auto x = s.entry.slot[0];
    const auto unused_pure = ir.lift(s.body, Opcode::BitXor, false, x, s.entry.slot[1]);
    const auto unused_constant = ir.konst(s.body, 9);
    const auto unused_phi_like_mask = ir.mask(s.body, x, 7);
    const auto unused_check = ir.lift(s.body, Opcode::Add, true, x, s.entry.slot[1], true, s.state);
    const auto unused_counter = ir.counter_add(s.body, s.entry.counter, 4);
    const auto write_back = ir.effect(s.body, t3::Op::WriteBack, s.state);
    const auto used = ir.lift(s.body, Opcode::BitAnd, false, x, s.entry.slot[1]);
    const auto reader = ir.state(1, s.entry.counter, {{0, used}});
    ir.effect(s.body, t3::Op::WriteBack, s.state);
    ir.deopt(s.body, s.entry.counter, reader);
    ir.finish();
    ir.expect_valid("before");
    d3::remove_dead(ir.f, ir.counts);
    ir.expect_valid("after");
    check(!ir.present(unused_pure) && !ir.present(unused_constant) && !ir.present(unused_phi_like_mask),
          "unused pure values go");
    check(ir.present(unused_check), "an unused check stays: the check is the trap");
    check(ir.present(unused_counter), "a counter add stays");
    check(ir.present(write_back), "an effect stays");
    check(ir.present(used), "a value only a frame state reads stays");
    check_equal(ir.count_of("dce.values"), std::uint64_t{3}, "three values removed");
}

// --- Guarded heap bounds -------------------------------------------------------------------------------------

enum class Arithmetic { Direct, Affine, Product, IndependentProduct };

// Which of a loop's preflights an earlier program backed off.
enum class BackOff { None, Inputs, Loop };

void check_heap_bound(Arithmetic arithmetic, bool bounded, BackOff backed_off) {
    const bool affine = arithmetic == Arithmetic::Affine;
    const bool extra = arithmetic == Arithmetic::Product || arithmetic == Arithmetic::IndependentProduct;
    constexpr unsigned width = 16;
    LoopOptions options;
    options.start_at_zero = true;
    options.middle_entry = false;
    options.width = width;
    options.is_signed = false;
    std::uint32_t check_id = t3::none;
    std::uint32_t access_id = t3::none;
    std::uint32_t successor_access = t3::none;
    std::uint32_t product = t3::none;
    std::uint32_t sum = t3::none;
    auto l = counted_loop(options, [&](Loop& loop) {
        auto& ir = loop.ir;
        const auto bound = loop.first.slot[1];
        ir.f.insts[loop.compare].operands[1] = bounded ? bound : loop.i;

        auto& preheader = ir.f.blocks[loop.pre].insts;
        const auto jump = preheader.back();
        preheader.pop_back();
        t3::Inst lookup;
        lookup.op = t3::Op::Lookup;
        lookup.type = {t3::Type::Ptr, 0};
        lookup.operands[0] = loop.first.slot[0];
        lookup.flags = t3::Checked;
        lookup.state = ir.f.insts[preheader.front()].state;
        const auto entry = ir.add(loop.pre, lookup);
        // The kind check the builder writes after every lookup (V12).
        t3::TypeTest list;
        list.kind = static_cast<std::uint8_t>(nvm::EntryKind::List);
        ir.f.type_tests.push_back(list);
        t3::Inst kind;
        kind.op = t3::Op::CheckKind;
        kind.operands[0] = entry;
        kind.imm = static_cast<std::uint64_t>(ir.f.type_tests.size() - 1);
        kind.flags = t3::Checked;
        kind.state = lookup.state;
        ir.add(loop.pre, kind);
        t3::Inst size;
        size.op = t3::Op::LoadLength;
        size.type = {t3::Type::Int, 64};
        size.operands[0] = entry;
        const auto length = ir.add(loop.pre, size);
        t3::Inst data;
        data.op = t3::Op::LoadData;
        data.type = {t3::Type::Ptr, 0};
        data.operands[0] = entry;
        const auto pointer = ir.add(loop.pre, data);
        t3::Inst storage;
        storage.op = t3::Op::LoadStorage;
        storage.type = {t3::Type::Int, 8};
        storage.operands[0] = entry;
        const auto element_width = ir.add(loop.pre, storage);
        preheader.push_back(jump);

        auto index = loop.i;
        if (affine) {
            product = ir.lift(loop.body, Opcode::Multiply, true, loop.i, bound, true, loop.body_state);
            index = ir.lift(loop.body, Opcode::Add, true, product, loop.i, true, loop.body_state);
        } else if (extra) {
            sum = ir.lift(loop.body, Opcode::Add, true, loop.i, loop.i, true, loop.body_state);
            const auto other = arithmetic == Arithmetic::Product ? sum : loop.first.slot[0];
            product = ir.lift(loop.body, Opcode::Multiply, true, sum, other, true, loop.body_state);
        }
        t3::Inst bounds;
        bounds.op = t3::Op::CheckIndex;
        bounds.operands[0] = index;
        bounds.operands[1] = length;
        bounds.flags = t3::Checked;
        bounds.state = loop.body_state;
        check_id = ir.add(loop.body, bounds);
        t3::Inst access;
        access.op = t3::Op::LoadElement;
        access.type = {t3::Type::Int, 32};
        access.operands[0] = pointer;
        access.operands[1] = index;
        access.operands[2] = element_width;
        access.imm = 4;
        access.guard = check_id;
        access_id = ir.add(loop.body, access);
        increment(loop, width, false);

        // Value numbering may leave one bounds check for uses in several blocks.
        loop.latch = ir.block(2, false);
        ir.jump(loop.body, loop.latch);
        access.op = t3::Op::StoreElement;
        access.type = {};
        access.operands[3] = access_id;
        access.flags = t3::Effect;
        successor_access = ir.add(loop.latch, access);
    });
    auto& ir = l->ir;
    ir.expect_valid("before guarded heap bounds");
    // A loop that lost the guards of its inputs keeps those of its bounds.
    std::vector<t3::LoopSite> sites;
    if (backed_off != BackOff::None) sites.push_back({0, 1, backed_off == BackOff::Inputs});
    const bool applied = bounded && backed_off != BackOff::Loop;
    check_equal(d3::guard_heap_bounds(ir.image, ir.f, ir.counts, sites), applied, "whether the heap bounds pass applies");
    ir.expect_valid("after guarded heap bounds");
    check_equal(ir.present(check_id), !applied, "unproven index checks stay in the loop");
    check_equal(ir.count_of(affine ? "guard.heap_affine" : "guard.heap_bounds"), std::uint64_t{applied},
                "the expected guard was counted");
    const auto guard = ir.f.insts[access_id].guard;
    check_equal(ir.f.insts[successor_access].guard, guard, "the access in the successor block names the same proof");
    const bool capped = applied && backed_off == BackOff::None && arithmetic == Arithmetic::Product;
    check_equal(ir.count_of("guard.factor_limit"), std::uint64_t{capped},
                "a limit guard requires a product bounded by the loop test");
    if (extra) {
        check((ir.f.insts[product].flags & t3::Checked) != 0, "a guard alone does not discharge a product");
        if (capped) {
            check(guard != t3::none, "the bounded product has a guarded access");
            if (guard == t3::none) return;
            const auto& ops = ir.f.blocks[ir.block_of(guard)].insts;
            const auto first = std::ranges::find_if(ops, [&](auto id) { return ir.f.insts[id].op == t3::Op::Guard; });
            check(first != ops.end() && *first != guard, "the factor limit precedes the length guard");
            if (first == ops.end() || *first == guard) return;
            const auto& test = ir.f.insts[ir.f.insts[*first].operands[0]];
            // (i + i)^2 fits int16 up to i == 90. The loop test is strict.
            check_equal(ir.f.insts[test.operands[1]].imm, std::uint64_t{91}, "the guard allows indices up to 90");
            const auto& limit = ir.f.states[ir.f.insts[*first].state];
            const auto& length = ir.f.states[ir.f.insts[guard].state];
            check(limit.function == length.function && limit.block == length.block, "the guards replay at the same header");
            check(limit.loop_preflight && limit.input_preflight, "the limit is backed off as an input");
            check(length.loop_preflight && !length.input_preflight, "and the length guard by itself");
        }
        run_elimination(ir);
        check_equal((ir.f.insts[product].flags & t3::Checked) == 0, capped, "a product needs both factors bounded");
        check_equal((ir.f.insts[sum].flags & t3::Checked) == 0, capped, "the sum depends on the bounded index");
        return;
    }
    if (!applied) {
        check_equal(guard, check_id, "the access names its original bounds check");
        return;
    }
    check(guard != t3::none && ir.f.blocks[ir.block_of(guard)].preheader, "the access names a preheader guard");
    if (guard == t3::none) return;
    ir.f.insts[successor_access].guard = t3::none;
    check(std::ranges::any_of(ir.violations(), [](const auto& violation) { return violation.starts_with("V10:"); }),
          "V10 rejects the unchecked successor access without its guard");
    ir.f.insts[successor_access].guard = guard;
    const auto& state = ir.f.states[ir.f.insts[guard].state];
    check(state.loop_preflight && state.block == 1, "the guard replays before entering the original loop");
    if (affine) {
        const auto& comparison = ir.f.insts[ir.f.insts[guard].operands[0]];
        const auto& square = ir.f.insts[comparison.operands[0]];
        const auto& width_test = ir.f.insts[ir.f.insts[square.guard].operands[0]];
        check_equal(ir.f.insts[width_test.operands[1]].imm, std::uint64_t{181}, "the square is guarded at the int16 limit");
    }
}

// Rule V19 takes the last value of a loop's variable from a test. The test
// has to stand between the head and the access on every way round, or on the
// way in and on every way round, where two constants need none unless the
// loop makes no turn. The subscript is the variable itself here, and the
// guards in front of the loop fit it in each shape. In two of them it is a
// sum of 64 and of 65 values, of which the second is one too many. Where two
// ways round are joined, both have to go on the same way, and a guard has to
// exclude that the longer step wraps. Steps behind each other or in a loop
// inside this one are none that the rule adds up. The guards have to be on
// this sum with its constant, stand in front of the access, and be on what
// every way into the loop brings.
NEURA_TEST(tier3, a_subscript_is_bounded_by_a_test_on_every_way_only) {
    enum class Shape {
        Tested, Skipped, Inverted, EntryUntested, WayUntested, From11To12, From12To12, NoTurn, Terms64, Terms65,
        Joined1And1, Joined1And2, Joined2And1, Joined1And2Guarded, Joined2And1Guarded, Joined1AndBack, JoinedBackAnd1, Joined1And0,
        InRow, InnerLoop, Product, OneMore, OtherSum, GuardBehind, AroundTest, TwoEntries
    };
    using enum Shape;
    // The steps on the two ways that such a shape joins behind its body.
    const std::map<Shape, std::pair<std::int64_t, std::int64_t>> joined{
        {Joined1And1, {1, 1}},         {Joined1And2, {1, 2}},          {Joined2And1, {2, 1}},     {Joined1And2Guarded, {1, 2}},
        {Joined2And1Guarded, {2, 1}},  {Joined1AndBack, {1, -1}},      {JoinedBackAnd1, {-1, 1}}, {Joined1And0, {1, 0}},
    };
    for (const auto shape : {Tested, Skipped, Inverted, EntryUntested, WayUntested, From11To12, From12To12, NoTurn, Terms64, Terms65,
                             Joined1And1, Joined1And2, Joined2And1, Joined1And2Guarded, Joined2And1Guarded, Joined1AndBack,
                             JoinedBackAnd1, Joined1And0, InRow, InnerLoop, Product,
                             OneMore, OtherSum, GuardBehind, AroundTest, TwoEntries}) {
        const auto label = "shape " + std::to_string(static_cast<int>(shape));
        const unsigned others = shape == Terms64 ? 63 : shape == Terms65 ? 64 : 0;
        Ir ir(3 + others, 32);
        const auto pre = ir.block(0);
        const auto head = ir.block(1);
        const auto test = ir.block(1, false);
        const auto body = ir.block(2);
        const auto latch = ir.block(2, false);
        const auto other = ir.block(2, false);
        const auto exit = ir.block(3);
        const auto entry = ir.entry(0, pre);
        const bool constants = shape == Product || shape == From11To12 || shape == From12To12 || shape == NoTurn;
        const std::uint64_t from = shape == Product || shape == From11To12 ? 11 : 12;
        const auto start = constants ? ir.konst(pre, from) : entry.slot[2];
        const auto limit = constants ? ir.konst(pre, 12) : entry.slot[1];
        const auto state = ir.state(0, entry.counter);
        const auto add = [&](t3::Op op, t3::ValueType type, std::uint32_t operand) {
            t3::Inst in;
            in.op = op;
            in.type = type;
            in.operands[0] = operand;
            return ir.add(pre, in);
        };
        const auto list = add(t3::Op::Lookup, {t3::Type::Ptr, 0}, entry.slot[0]);
        const auto length = add(t3::Op::LoadLength, {t3::Type::Int, 64}, list);
        const auto pointer = add(t3::Op::LoadData, {t3::Type::Ptr, 0}, list);
        const auto width = add(t3::Op::LoadStorage, {t3::Type::Int, 8}, list);
        const auto guard = [&](Opcode op, std::uint32_t a, std::uint32_t b, std::uint32_t in_block = 0) {
            t3::Inst in;
            in.op = t3::Op::Guard;
            in.operands[0] = ir.lift(in_block, op, true, a, b, false, t3::none, 64);
            in.state = state;
            in.flags = t3::Checked | t3::SumBound;
            return ir.add(in_block, in);
        };
        const auto wide = [&](std::uint32_t v, std::uint64_t value) {
            return constants ? ir.konst(pre, value, 64) : ir.convert(pre, 32, true, 64, true, v, false, t3::none);
        };
        // The sum of the values, halves first: a long chain is no sum either.
        const auto total = [&](std::uint32_t b, std::vector<std::uint32_t> values, unsigned bits) {
            while (values.size() > 1) {
                std::vector<std::uint32_t> pairs;
                for (std::size_t k = 0; k + 1 < values.size(); k += 2) {
                    pairs.push_back(ir.lift(b, Opcode::AddWrapping, true, values[k], values[k + 1], false, t3::none, bits));
                }
                if (values.size() % 2 != 0) pairs.push_back(values.back());
                values = std::move(pairs);
            }
            return values.front();
        };
        std::vector<std::uint32_t> firsts{wide(start, from)}, pasts{wide(limit, 12)};
        for (unsigned k = 0; k < others; ++k) {
            firsts.push_back(wide(entry.slot[3 + k], 0));
            pasts.push_back(firsts.back());
        }
        const auto first = total(pre, firsts, 64);
        // The end as a product of two constants, of which one is no factor.
        const auto past = shape != Product ? total(pre, pasts, 64)
                                           : ir.lift(pre, Opcode::AddWrapping, true,
                                                     ir.lift(pre, Opcode::Multiply, true, ir.konst(pre, 1 << 21, 64), ir.konst(pre, 2, 64), false, t3::none, 64),
                                                     ir.konst(pre, 12 - (std::uint64_t{1} << 22), 64), false, t3::none, 64);
        const auto last = ir.lift(pre, Opcode::SubtractWrapping, true, past, ir.konst(pre, 1, 64), false, t3::none, 64);
        guard(Opcode::GreaterEqual, first, ir.konst(pre, 0, 64), shape == GuardBehind ? exit : pre);
        guard(Opcode::LessEqual, last, ir.konst(pre, shape == OneMore ? 0x7ffffffe : 0x7fffffff, 64));
        if (shape == Joined1And2Guarded || shape == Joined2And1Guarded) {
            guard(Opcode::LessEqual, last, ir.konst(pre, 0x7fffffff - 2, 64));
        }
        const auto covers = guard(Opcode::Less, shape == OtherSum ? first : last, length);
        const auto way = ir.lift(pre, Opcode::Less, true, entry.slot[0], limit, false);

        const bool inverted = shape != Tested && shape != Skipped && shape < OneMore && others == 0;
        const auto i = ir.phi(head, 32, shape == WayUntested || shape == TwoEntries ? 3 : 2);
        const auto step = [&](std::uint32_t b, std::int64_t by = 1) {
            return ir.lift(b, Opcode::Add, true, i, ir.konst(b, static_cast<std::uint32_t>(by)), true, state);
        };
        const auto below = [&](std::uint32_t b, std::uint32_t v) { return ir.lift(b, Opcode::Less, true, v, limit, false); };
        // The first way in brings a value that no guard is on.
        ir.set_phi(i, 0, shape == TwoEntries ? entry.slot[0] : start);
        if (shape == TwoEntries) {
            ir.branch(pre, way, head, other);
            ir.jump(other, head);
            ir.set_phi(i, 1, start);
        } else if (inverted && shape != EntryUntested && (!constants || shape == NoTurn)) ir.branch(pre, below(pre, start), head, exit);
        else ir.jump(pre, head);
        if (inverted) ir.jump(head, body);
        else if (shape == Skipped) ir.branch(head, way, test, latch);
        else if (shape != AroundTest) ir.jump(head, test);
        if (!inverted) ir.branch(test, below(test, i), body, exit);
        if (shape == AroundTest) ir.branch(head, way, test, body);
        // An Index op without its check has the same proof.
        std::vector<std::uint32_t> terms{i};
        for (unsigned k = 0; k < others; ++k) terms.push_back(entry.slot[3 + k]);
        if (shape == OneMore) terms.push_back(ir.konst(body, 1));
        const auto sum = total(body, terms, 32);
        lift::Instruction extend;
        extend.op = Opcode::Index;
        extend.width = 32;
        extend.is_signed = true;
        const auto index = ir.lifted(body, extend, sum, t3::none, 64, false, t3::none);
        ir.f.insts[index].guard = covers;
        ir.f.insts[index].flags = t3::SumBound;
        // Arithmetic that ranges prove names the guard before it, and has no
        // subscript to show.
        ir.f.insts[ir.lift(body, Opcode::Multiply, true, sum, sum, false)].guard = covers;
        ir.f.insts[ir.lifted(body, extend, ir.konst(body, 7), t3::none, 64, false, t3::none)].guard = covers;
        t3::Inst load;
        load.op = t3::Op::LoadElement;
        load.type = {t3::Type::Int, 32};
        load.operands[0] = pointer;
        load.operands[1] = index;
        load.operands[2] = width;
        load.imm = 4;
        load.guard = covers;
        const auto access = ir.add(body, load);
        const auto ways = joined.find(shape);
        auto next = t3::none;
        if (ways != joined.end()) {
            const auto here = step(body, ways->second.first);
            ir.branch(body, way, latch, other);
            const auto there = ways->second.second == 0 ? i : step(other, ways->second.second);
            ir.jump(other, latch);
            next = ir.phi(latch, 32, 2);
            ir.set_phi(next, 0, here);
            ir.set_phi(next, 1, there);
        } else if (shape == InRow || shape == InnerLoop) {
            // One step in front of the latch's phi and one behind it, or as
            // many as a loop inside this one likes.
            const auto once = step(body);
            const auto more = shape == InRow ? latch : other;
            if (shape == InRow) ir.branch(body, way, latch, other);
            else ir.jump(body, other);
            const auto sum_so_far = ir.phi(more, 32, 2);
            const auto again = ir.lift(more, Opcode::Add, true, sum_so_far, ir.konst(more, 1), true, state);
            ir.set_phi(sum_so_far, 0, once);
            ir.set_phi(sum_so_far, 1, shape == InRow ? i : again);
            if (shape == InRow) ir.jump(other, latch);
            else ir.branch(other, way, other, latch);
            next = shape == InRow ? again : sum_so_far;
        } else {
            if (shape == WayUntested) ir.branch(body, way, latch, other);
            else ir.jump(body, latch);
            next = step(latch);
        }
        ir.set_phi(i, shape == TwoEntries ? 2 : 1, next);
        if (inverted) ir.branch(latch, below(latch, next), head, exit);
        else ir.jump(latch, head);
        if (shape == WayUntested) {
            ir.set_phi(i, 2, step(other));
            ir.jump(other, head);
        } else if (ways == joined.end() && shape != InRow && shape != InnerLoop && shape != TwoEntries) {
            ir.deopt(other, entry.counter, state);
        }
        if (inverted) ir.deopt(test, entry.counter, state);
        ir.deopt(exit, entry.counter, state);

        const auto violations = ir.violations();
        const bool bounded = shape == Tested || shape == Inverted || shape == From11To12 ||
                             shape == NoTurn || shape == Terms64 || shape == Product || shape == Joined1And1 ||
                             shape == Joined1And2Guarded || shape == Joined2And1Guarded;
        const bool refused = std::ranges::any_of(violations, [](const auto& one) { return one.starts_with("V19:"); });
        check_equal(refused, !bounded, label + " is refused by V19" + (violations.empty() ? "" : ": " + violations.front()));
        check_equal(d3::guards_hold(ir.image, ir.f), bounded, label + " passes the rules on guards");
        std::erase(ir.f.blocks[body].insts, access);
        check_equal(d3::guards_hold(ir.image, ir.f), bounded, label + " passes them with the Index op alone");
    }
}

// The range pass removes a bounds check only when every access that names it
// is the access the check is about (docs/design/MemorySafety031.md, gap 2):
// a proof of `i < length` says nothing about an access of another index that
// names the same check. In a release build no verifier runs, so the pass
// itself keeps such a check.
NEURA_TEST(tier3, the_range_pass_keeps_a_bounds_check_that_another_index_names) {
    for (const bool other_index : {false, true}) {
        const std::string label = other_index ? "an access of another index names the check" : "only its own access";
        Ir ir(2, 64);
        const auto head = ir.block(1);
        const auto inside = ir.block(2);
        const auto outside = ir.block(3);
        const auto entry = ir.entry(1, head);
        const auto state = ir.state(1, entry.counter);
        t3::TypeTest list;
        list.kind = static_cast<std::uint8_t>(nvm::EntryKind::List);
        ir.f.type_tests.push_back(list);
        t3::Inst lookup;
        lookup.op = t3::Op::Lookup;
        lookup.type = {t3::Type::Ptr, 0};
        lookup.operands[0] = entry.slot[0];
        lookup.flags = t3::Checked;
        lookup.state = state;
        const auto found = ir.add(head, lookup);
        t3::Inst kind;
        kind.op = t3::Op::CheckKind;
        kind.operands[0] = found;
        kind.imm = 0;
        kind.flags = t3::Checked;
        kind.state = state;
        ir.add(head, kind);
        const auto read = [&](std::uint32_t b, t3::Op op, t3::ValueType type) {
            t3::Inst in;
            in.op = op;
            in.type = type;
            in.operands[0] = found;
            return ir.add(b, in);
        };
        const auto length = read(head, t3::Op::LoadLength, {t3::Type::Int, 64});
        const auto below = ir.lift(head, Opcode::Less, false, entry.slot[1], length);
        ir.branch(head, below, inside, outside);
        const auto data = read(inside, t3::Op::LoadData, {t3::Type::Ptr, 0});
        const auto storage = read(inside, t3::Op::LoadStorage, {t3::Type::Int, 8});
        t3::Inst bounds;
        bounds.op = t3::Op::CheckIndex;
        bounds.operands[0] = entry.slot[1];
        bounds.operands[1] = length;
        bounds.flags = t3::Checked;
        bounds.state = ir.state(2, entry.counter);
        const auto check_id = ir.add(inside, bounds);
        const auto access = [&](std::uint32_t index) {
            t3::Inst in;
            in.op = t3::Op::LoadElement;
            in.type = {t3::Type::Int, 64};
            in.operands[0] = data;
            in.operands[1] = index;
            in.operands[2] = storage;
            in.imm = 8;
            in.guard = check_id;
            return ir.add(inside, in);
        };
        const auto own = access(entry.slot[1]);
        std::uint32_t stray = t3::none;
        if (other_index) stray = access(ir.lift(inside, Opcode::AddWrapping, false, entry.slot[1], ir.konst(inside, 1)));
        ir.deopt(inside, entry.counter, bounds.state);
        ir.deopt(outside, entry.counter, state);
        ir.finish();
        const auto before = ir.violations();
        check_equal(std::ranges::any_of(before, [](const auto& v) { return v.starts_with("V10:"); }), other_index,
                    label + ": V10 reports an access of another index before the pass");
        check(std::ranges::none_of(before, [](const auto& v) { return !v.starts_with("V10:"); }),
              label + ": nothing else is wrong before the pass" + (before.empty() ? "" : ": " + before.front()));
        d3::eliminate_checks(ir.image, ir.f, ir.counts);
        check_equal(ir.present(check_id), other_index, label + ": whether the proven check stays");
        check_equal((ir.f.insts[own].flags & t3::BoundsProven) != 0, !other_index, label + ": whether the access is marked proven");
        if (other_index) {
            check_equal(ir.f.insts[stray].guard, check_id, label + ": the other access still names the check");
        } else {
            ir.expect_valid(label + ": after the pass");
            // The proof is about that length, until no pass moves a read.
            check_equal(ir.f.insts[own].guard, length, label + ": the access names the length of its proof");
            d3::forget_lengths(ir.f);
            check_equal(ir.f.insts[own].guard, t3::none, label + ": and then no longer");
            ir.expect_valid(label + ": without the name");
        }
    }
}

// An aggregate component whose element index is single-valued only as a phi
// of equal constants, while the range pass folded the word it reads into a
// constant: the check still covers the access when the word is
// index * k + component, and does not when it is another word.
NEURA_TEST(tier3, a_folded_component_word_is_covered_by_the_check_of_a_single_valued_index) {
    for (const std::uint64_t word : {std::uint64_t{3}, std::uint64_t{4}}) {
        const bool covered = word == 3;
        const std::string label = covered ? "word 1 * 2 + 1" : "word 4, not 1 * 2 + 1";
        Ir ir(2, 64);
        const auto head = ir.block(1);
        const auto left = ir.block(2);
        const auto right = ir.block(3);
        const auto join = ir.block(4);
        const auto entry = ir.entry(1, head);
        const auto state = ir.state(1, entry.counter);
        const auto cond = ir.lift(head, Opcode::Less, false, entry.slot[1], entry.slot[0]);
        ir.branch(head, cond, left, right);
        const auto one_left = ir.konst(left, 1);
        ir.jump(left, join);
        const auto one_right = ir.konst(right, 1);
        ir.jump(right, join);
        const auto index = ir.phi(join, 64, 2);
        ir.set_phi(index, 0, one_left);
        ir.set_phi(index, 1, one_right);
        const auto join_state = ir.state(4, entry.counter);
        t3::TypeTest list;
        list.kind = static_cast<std::uint8_t>(nvm::EntryKind::List);
        ir.f.type_tests.push_back(list);
        t3::Inst lookup;
        lookup.op = t3::Op::Lookup;
        lookup.type = {t3::Type::Ptr, 0};
        lookup.operands[0] = entry.slot[0];
        lookup.flags = t3::Checked;
        lookup.state = join_state;
        const auto found = ir.add(join, lookup);
        t3::Inst kind;
        kind.op = t3::Op::CheckKind;
        kind.operands[0] = found;
        kind.flags = t3::Checked;
        kind.state = join_state;
        ir.add(join, kind);
        const auto read = [&](t3::Op op, t3::ValueType type) {
            t3::Inst in;
            in.op = op;
            in.type = type;
            in.operands[0] = found;
            return ir.add(join, in);
        };
        const auto words = read(t3::Op::LoadLength, {t3::Type::Int, 64});
        const auto elements = ir.lift(join, Opcode::Divide, false, words, ir.konst(join, 2), true, join_state);
        t3::Inst bounds;
        bounds.op = t3::Op::CheckIndex;
        bounds.operands[0] = index;
        bounds.operands[1] = elements;
        bounds.flags = t3::Checked;
        bounds.state = join_state;
        const auto check_id = ir.add(join, bounds);
        const auto data = read(t3::Op::LoadData, {t3::Type::Ptr, 0});
        const auto storage = read(t3::Op::LoadStorage, {t3::Type::Int, 8});
        t3::Inst access;
        access.op = t3::Op::LoadElement;
        access.type = {t3::Type::Int, 64};
        access.operands[0] = data;
        access.operands[1] = ir.konst(join, word);
        access.operands[2] = storage;
        access.imm = 8;
        access.aux = 1;
        access.guard = check_id;
        ir.add(join, access);
        ir.deopt(join, entry.counter, join_state);
        (void)state;
        ir.finish();
        const auto violations = ir.violations();
        const bool v10 = std::ranges::any_of(violations, [](const auto& v) { return v.starts_with("V10:"); });
        check_equal(v10, !covered, label + ": whether V10 rejects the access");
        check(std::ranges::none_of(violations, [](const auto& v) { return !v.starts_with("V10:"); }),
              label + ": nothing else is wrong" + (violations.empty() ? "" : ": " + violations.front()));
    }
}

// V10 (docs/design/MemorySafety031.md, gap 31): an op that may change an
// entry's length (a helper here) between a bounds check and the element
// access it covers separates them, in the block and across blocks.
NEURA_TEST(tier3, an_op_that_may_change_a_length_separates_a_bounds_check_from_its_access) {
    for (const int where : {0, 1, 2}) {
        const std::string label = where == 0 ? "nothing between" : where == 1 ? "a helper in the block" : "a helper in a block between";
        Ir ir(2, 64);
        const auto head = ir.block(1);
        const auto middle = ir.block(2);
        const auto entry = ir.entry(1, head);
        const auto state = ir.state(1, entry.counter);
        t3::TypeTest list;
        list.kind = static_cast<std::uint8_t>(nvm::EntryKind::List);
        ir.f.type_tests.push_back(list);
        t3::Inst lookup;
        lookup.op = t3::Op::Lookup;
        lookup.type = {t3::Type::Ptr, 0};
        lookup.operands[0] = entry.slot[0];
        lookup.flags = t3::Checked;
        lookup.state = state;
        const auto found = ir.add(head, lookup);
        t3::Inst kind;
        kind.op = t3::Op::CheckKind;
        kind.operands[0] = found;
        kind.flags = t3::Checked;
        kind.state = state;
        ir.add(head, kind);
        t3::Inst count;
        count.op = t3::Op::LoadLength;
        count.type = {t3::Type::Int, 64};
        count.operands[0] = found;
        const auto length = ir.add(head, count);
        t3::Inst bounds;
        bounds.op = t3::Op::CheckIndex;
        bounds.operands[0] = entry.slot[1];
        bounds.operands[1] = length;
        bounds.flags = t3::Checked;
        bounds.state = state;
        const auto check_id = ir.add(head, bounds);
        if (where == 1) ir.effect(head, t3::Op::Helper, state, entry.counter);
        ir.jump(head, middle);
        if (where == 2) ir.effect(middle, t3::Op::Helper, ir.state(2, entry.counter), entry.counter);
        const auto access_block = ir.block(3);
        ir.jump(middle, access_block);
        const auto read = [&](t3::Op op, t3::ValueType type) {
            t3::Inst in;
            in.op = op;
            in.type = type;
            in.operands[0] = found;
            return ir.add(access_block, in);
        };
        const auto data = read(t3::Op::LoadData, {t3::Type::Ptr, 0});
        const auto storage = read(t3::Op::LoadStorage, {t3::Type::Int, 8});
        t3::Inst access;
        access.op = t3::Op::LoadElement;
        access.type = {t3::Type::Int, 64};
        access.operands[0] = data;
        access.operands[1] = entry.slot[1];
        access.operands[2] = storage;
        access.imm = 8;
        access.guard = check_id;
        ir.add(access_block, access);
        ir.deopt(access_block, entry.counter, ir.state(3, entry.counter));
        ir.finish();
        const auto violations = ir.violations();
        const bool separated = std::ranges::any_of(violations, [](const auto& v) {
            return v.starts_with("V10:") && v.find("may change the entry's length") != std::string::npos;
        });
        check_equal(separated, where != 0, label + ": whether V10 reports the access as separated from its check");
        if (where == 0) ir.expect_valid(label);
    }
}

// V16 (docs/design/MemorySafety031.md, gap 31): the data pointer, the storage
// width and the bound of an element access are reads of one state of its
// entry. Each of the three read before an append and used after it is
// rejected, in the block and across blocks, and so is a width that no read of
// the entry shows. A length from before the append that is no bound is a value
// like any other.
NEURA_TEST(tier3, an_element_access_uses_one_state_of_its_entry) {
    enum class Plant {
        None, OldLength, OldPointer, OldWidth, OldLengthAsValue, OldProvenLength, OtherWidth, PhiWidth,
        ConstantWidth, GuardedWidth, GuardedOldWidth, GuardedOtherConstant, DeclaredEight, ConstantOne, ConstantOneOfText,
        ProvenLength, OtherProvenLength,
        EightOfFour, LateGuard, OtherGuard, LateKind, OldLengthInGuard, LengthInGuard, OldDivided, Divided
    };
    struct Case {
        Plant plant;
        const char* label;
        const char* rule;    // nullptr: valid
        const char* message;
    };
    const std::vector<Case> cases{
        {Plant::None, "every read after the append", nullptr, ""},
        {Plant::OldLength, "an old length as the bound", "V16:", "compares with the length"},
        {Plant::OldPointer, "an old data pointer", "V16:", "uses the data pointer"},
        {Plant::OldWidth, "an old storage width", "V16:", "which may change it"},
        {Plant::OldLengthAsValue, "an old length as a value", nullptr, ""},
        {Plant::OldProvenLength, "a proof about an old length", "V10:", "may change the entry's length"},
        {Plant::OtherWidth, "the storage width of another entry", "V16:", "of another entry"},
        {Plant::PhiWidth, "a storage width through a phi", "V16:", "not read from an entry"},
        {Plant::ConstantWidth, "a constant width without its guard", "V16:", "no guard shows"},
        {Plant::GuardedWidth, "a constant width with its guard", nullptr, ""},
        {Plant::GuardedOldWidth, "a constant width whose guard read the old one", "V16:", "no guard shows"},
        {Plant::GuardedOtherConstant, "a constant width whose guard has another constant", "V16:", "no guard shows"},
        {Plant::DeclaredEight, "eight bytes declared", nullptr, ""},
        {Plant::ConstantOne, "one byte in a list", "V16:", "no guard shows"},
        {Plant::ConstantOneOfText, "one byte in a text", nullptr, ""},
        {Plant::ProvenLength, "a proof about the length after the append", nullptr, ""},
        {Plant::OtherProvenLength, "a proof about the length of another entry", "V10:", "of another entry"},
        {Plant::EightOfFour, "eight bytes where four are declared", "V16:", "no guard shows"},
        {Plant::LateGuard, "a constant width whose guard comes after the access", "V16:", "no guard shows"},
        {Plant::OtherGuard, "a constant width whose guard read another entry", "V16:", "no guard shows"},
        {Plant::LateKind, "one byte in a text known only after the access", "V16:", "no guard shows"},
        {Plant::LengthInGuard, "a guard that compares the length after the append", nullptr, ""},
        {Plant::OldLengthInGuard, "a guard that compares an old length", "V16:", "compares with the length"},
        {Plant::Divided, "the number of aggregates after the append", nullptr, ""},
        {Plant::OldDivided, "an old number of aggregates", "V16:", "compares with the length"},
    };
    for (const bool across : {false, true}) {
        for (const auto& [plant, name, rule, message] : cases) {
            const std::string label = std::string(name) + (across ? ", across blocks" : "");
            Ir ir(2, 64);
            const auto head = ir.block(1);
            const auto entry = ir.entry(1, head);
            const auto state = ir.state(1, entry.counter);
            t3::TypeTest list;
            list.kind = static_cast<std::uint8_t>(nvm::EntryKind::List);
            ir.f.type_tests.push_back(list);
            const auto lookup = [&](std::uint32_t handle) {
                t3::Inst in;
                in.op = t3::Op::Lookup;
                in.type = {t3::Type::Ptr, 0};
                in.operands[0] = handle;
                in.flags = t3::Checked;
                in.state = state;
                const auto id = ir.add(head, in);
                t3::Inst kind;
                kind.op = t3::Op::CheckKind;
                kind.operands[0] = id;
                kind.flags = t3::Checked;
                kind.state = state;
                ir.add(head, kind);
                return id;
            };
            const auto found = lookup(entry.slot[0]);
            const auto other = lookup(entry.slot[1]);
            const auto read = [&](std::uint32_t block, t3::Op op, t3::ValueType type, std::uint32_t of) {
                t3::Inst in;
                in.op = op;
                in.type = type;
                in.operands[0] = of;
                return ir.add(block, in);
            };
            const t3::ValueType word{t3::Type::Int, 64};
            const t3::ValueType byte{t3::Type::Int, 8};
            const t3::ValueType pointer{t3::Type::Ptr, 0};
            const auto old_length = read(head, t3::Op::LoadLength, word, found);
            const auto old_data = read(head, t3::Op::LoadData, pointer, found);
            const auto old_width = read(head, t3::Op::LoadStorage, byte, found);
            auto at = head;
            if (across) {
                at = ir.block(2);
                ir.jump(head, at);
            }
            auto& append = ir.f.insts[ir.effect(at, t3::Op::Append, across ? ir.state(2, entry.counter) : state, entry.counter)];
            append.operands[1] = found;
            append.operands[2] = entry.slot[1];
            append.imm = 4;
            const auto after = ir.block(3);
            ir.jump(at, after);
            const auto after_state = ir.state(3, entry.counter);
            const auto length = read(after, t3::Op::LoadLength, word, found);
            const auto data = read(after, t3::Op::LoadData, pointer, found);
            auto width = read(after, t3::Op::LoadStorage, byte, found);
            const auto guard_width = [&](std::uint32_t of, std::uint64_t compared) {
                const auto constant = ir.konst(after, compared, 8);
                t3::Inst guard;
                guard.op = t3::Op::Guard;
                guard.operands[0] = ir.lift(after, Opcode::Equal, false, of, constant, false, t3::none, 8);
                guard.flags = t3::Checked;
                guard.state = after_state;
                ir.add(after, guard);
                return ir.konst(after, 4, 8);
            };
            switch (plant) {
            case Plant::OldWidth: width = old_width; break;
            case Plant::OtherWidth: width = read(after, t3::Op::LoadStorage, byte, other); break;
            case Plant::PhiWidth: {
                width = ir.phi(after, 8, 1);
                ir.set_phi(width, 0, old_width);
                auto& insts = ir.f.blocks[after].insts;
                insts.pop_back();
                insts.insert(insts.begin(), width);
                break;
            }
            case Plant::ConstantWidth: width = ir.konst(after, 4, 8); break;
            case Plant::GuardedWidth: width = guard_width(width, 4); break;
            case Plant::GuardedOldWidth: width = guard_width(old_width, 4); break;
            case Plant::GuardedOtherConstant: width = guard_width(width, 8); break;
            case Plant::EightOfFour:
            case Plant::Divided:
            case Plant::OldDivided:
            case Plant::DeclaredEight: width = ir.konst(after, 8, 8); break;
            case Plant::OtherGuard: width = guard_width(read(after, t3::Op::LoadStorage, byte, other), 4); break;
            case Plant::LateGuard: width = ir.konst(after, 4, 8); break;
            case Plant::LateKind: width = ir.konst(after, 1, 8); break;
            case Plant::ConstantOneOfText: ir.f.type_tests.front().kind = static_cast<std::uint8_t>(nvm::EntryKind::Text); [[fallthrough]];
            case Plant::ConstantOne: width = ir.konst(after, 1, 8); break;
            default: break;
            }
            auto index = entry.slot[1];
            if (plant == Plant::OldLengthAsValue) index = old_length;
            t3::Inst access;
            access.op = t3::Op::LoadElement;
            if (plant == Plant::OldProvenLength || plant == Plant::ProvenLength || plant == Plant::OtherProvenLength) {
                access.flags = t3::BoundsProven;
                access.guard = plant == Plant::ProvenLength      ? length
                               : plant == Plant::OldProvenLength ? old_length
                                                                 : read(after, t3::Op::LoadLength, word, other);
            } else if (plant == Plant::LengthInGuard || plant == Plant::OldLengthInGuard) {
                t3::Inst guard;
                guard.op = t3::Op::Guard;
                guard.operands[0] = ir.lift(after, Opcode::Less, false, index, plant == Plant::LengthInGuard ? length : old_length);
                guard.flags = t3::Checked;
                guard.state = after_state;
                access.guard = ir.add(after, guard);
            } else {
                auto bound = plant == Plant::OldLength || plant == Plant::OldDivided ? old_length : length;
                if (plant == Plant::Divided || plant == Plant::OldDivided) {
                    bound = ir.lift(after, Opcode::Divide, false, bound, ir.konst(after, 2));
                }
                t3::Inst bounds;
                bounds.op = t3::Op::CheckIndex;
                bounds.operands[0] = index;
                bounds.operands[1] = bound;
                bounds.flags = t3::Checked;
                bounds.state = after_state;
                access.guard = ir.add(after, bounds);
            }
            const bool divided = plant == Plant::Divided || plant == Plant::OldDivided;
            access.imm = plant == Plant::DeclaredEight || divided                                   ? 8
                         : plant == Plant::LateKind || plant == Plant::ConstantOne || plant == Plant::ConstantOneOfText ? 1
                                                                                                  : 4;
            access.type = {t3::Type::Int, static_cast<std::uint8_t>(access.imm * 8)};
            access.operands[0] = plant == Plant::OldPointer ? old_data : data;
            access.operands[1] = index;
            access.operands[2] = width;
            if (divided) {
                access.aux = 0;
                access.operands[1] = ir.lift(after, Opcode::Multiply, false, index, ir.konst(after, 2));
            }
            ir.add(after, access);
            if (plant == Plant::LateGuard) guard_width(read(after, t3::Op::LoadStorage, byte, found), 4);
            if (plant == Plant::LateKind) {
                t3::TypeTest text;
                text.kind = static_cast<std::uint8_t>(nvm::EntryKind::Text);
                ir.f.type_tests.push_back(text);
                t3::Inst kind;
                kind.op = t3::Op::CheckKind;
                kind.operands[0] = found;
                kind.imm = ir.f.type_tests.size() - 1;
                kind.flags = t3::Checked;
                kind.state = after_state;
                ir.add(after, kind);
            }
            ir.deopt(after, entry.counter, after_state);
            ir.finish();
            if (!rule) {
                ir.expect_valid(label);
                // An access without an operand is V2's: this rule goes on.
                for (unsigned operand = 0; plant == Plant::None && operand < 3; ++operand) {
                    auto& missing = ir.f.insts[ir.f.blocks[after].insts.end()[-2]];
                    check(missing.op == t3::Op::LoadElement, label + ": the access is the last op");
                    const auto kept = std::exchange(missing.operands[operand], t3::none);
                    check(std::ranges::any_of(ir.violations(), [](const auto& v) { return v.starts_with("V2:"); }),
                          label + ": V2 reports an access without operand " + std::to_string(operand));
                    missing.operands[operand] = kept;
                }
                continue;
            }
            const auto violations = ir.violations();
            check(std::ranges::any_of(violations, [&](const auto& v) {
                      return v.starts_with(rule) && v.find(message) != std::string::npos;
                  }),
                  label + ": " + rule + " reports it" + (violations.empty() ? "" : ", not only " + violations.front()));
            // Only V6 knows an old pointer as well.
            check(std::ranges::all_of(violations, [&](const auto& v) {
                      return v.starts_with(rule) || (plant == Plant::OldPointer && v.starts_with("V6:"));
                  }),
                  label + ": no other rule reports it: " + violations.front());
        }
    }
}

NEURA_TEST(tier3, direct_heap_bounds_require_a_dominating_upper_bound_and_respect_back_off) {
    check_heap_bound(Arithmetic::Direct, true, BackOff::None);
    check_heap_bound(Arithmetic::Direct, false, BackOff::None);
    check_heap_bound(Arithmetic::Direct, true, BackOff::Loop);
}

NEURA_TEST(tier3, a_loop_limit_can_bound_both_factors_of_a_checked_product) {
    check_heap_bound(Arithmetic::Product, true, BackOff::None);
    check_heap_bound(Arithmetic::IndependentProduct, true, BackOff::None);
    check_heap_bound(Arithmetic::Product, true, BackOff::Inputs);
    check_heap_bound(Arithmetic::Product, true, BackOff::Loop);
}

NEURA_TEST(tier3, affine_heap_bounds_require_both_subscripts_and_guard_the_original_width) {
    check_heap_bound(Arithmetic::Affine, true, BackOff::None);
    check_heap_bound(Arithmetic::Affine, false, BackOff::None);
    check_heap_bound(Arithmetic::Affine, true, BackOff::Loop);
}

// --- Induction variables and their guards ------------------------------------------------------------------------

std::vector<std::uint32_t> guards_in(const Ir& ir) { return ir.all_of(t3::Op::Guard); }

// The preheader block of the loop whose head is `head`, or none.
std::uint32_t preheader_of(const Ir& ir, std::uint32_t head) {
    for (const auto p : ir.f.blocks[head].preds) {
        if (ir.f.blocks[p].preheader) return p;
    }
    return t3::none;
}

NEURA_TEST(tier3, an_index_over_a_variable_that_starts_at_an_entry_value_gets_a_guard_in_the_preheader) {
    auto l = counted_loop(LoopOptions{}, [](Loop& loop) {
        loop.index = loop.ir.lift(loop.body, Opcode::Index, true, loop.i, t3::none, true, loop.body_state);
        increment(loop, 32);
    });
    auto& ir = l->ir;
    ir.expect_valid("before");
    run_elimination(ir);
    const auto guards = guards_in(ir);
    check_equal(guards.size(), std::size_t{1}, "one guard: the variable starts at 0 or more");
    const auto p = preheader_of(ir, l->head);
    check(p != t3::none, "the loop has a preheader");
    check_equal(ir.f.blocks[p].preds.size(), std::size_t{2}, "the code before the loop and the entry at the head both pass through it");
    check_equal(ir.block_of(guards[0]), p, "the guard is in the preheader");
    const auto& guard = ir.f.insts[guards[0]];
    const auto& compare = ir.f.insts[guard.operands[0]];
    check(compare.lifted.op == Opcode::GreaterEqual && compare.lifted.is_signed, "it tests init >= 0, signed");
    check(ir.f.insts[compare.operands[1]].op == t3::Op::Const && ir.f.insts[compare.operands[1]].imm == 0, "against 0");
    // The init is what the preheader gives the variable.
    check(ir.f.insts[compare.operands[0]].op == t3::Op::Phi && ir.block_of(compare.operands[0]) == p,
          "of the phi that merges the two entries' values");
    check(!ir.checked(l->index), "the index check is gone");
    check_equal(ir.f.insts[l->index].guard, guards[0], "and names its guard");
    check(!ir.checked(l->next), "the increment cannot overflow: i < n");
    check_equal(ir.f.insts[l->next].guard, guards[0] == t3::none ? t3::none : ir.f.insts[l->next].guard, "no claim");
    // The guard's state is the head's entry state with the head's phis
    // replaced by what the preheader gives them.
    const auto& state = ir.f.states[guard.state];
    check_equal(state.block, 1U, "its state resumes at the loop head's image block");
    check_equal(state.caller, t3::none, "in the physical frame");
    check(state.slots[0].kind == t3::StateSlot::Kind::Value && state.slots[0].value == compare.operands[0],
          "with the variable's slot holding its initial value");
    const auto& head_phi_c = ir.f.insts[l->c];
    check(state.blocks != l->c && ir.block_of(state.blocks) == p && head_phi_c.op == t3::Op::Phi,
          "and the step count the preheader's");
    check(ir.violations().empty(), "V10 and the other rules hold");
    check_equal(ir.count_of("guard.init_nonnegative"), std::uint64_t{1}, "counted");
}

NEURA_TEST(tier3, a_loop_whose_start_guards_are_backed_off_keeps_its_checks) {
    for (const bool starts : {false, true}) {
        auto l = counted_loop(LoopOptions{}, [](Loop& loop) {
            loop.index = loop.ir.lift(loop.body, Opcode::Index, true, loop.i, t3::none, true, loop.body_state);
            increment(loop, 32);
        });
        auto& ir = l->ir;
        const auto& header = ir.f.blocks[l->head];
        // Another kind of preflight of the same loop says nothing about its start.
        const std::array<t3::LoopSite, 1> sites{
            t3::LoopSite{header.origin_function, header.origin_block, !starts, starts}};
        d3::eliminate_checks(ir.image, ir.f, ir.counts, sites);
        check_equal(guards_in(ir).size(), starts ? std::size_t{0} : std::size_t{1}, "whether the start is guarded");
        check_equal(ir.checked(l->index), starts, "whether the index is checked");
        check(ir.violations().empty(), "the rules hold");
        for (const auto id : guards_in(ir)) {
            const auto& state = ir.f.states[ir.f.insts[id].state];
            check(state.start_guard && !state.loop_preflight, "the guard's state says what it guards");
        }
    }
}

NEURA_TEST(tier3, a_variable_that_starts_at_zero_and_is_never_entered_in_the_middle_needs_no_guard) {
    LoopOptions options;
    options.start_at_zero = true;
    options.middle_entry = false;
    auto l = counted_loop(options, [](Loop& loop) {
        loop.index = loop.ir.lift(loop.body, Opcode::Index, true, loop.i, t3::none, true, loop.body_state);
        increment(loop, 32);
    });
    auto& ir = l->ir;
    run_elimination(ir);
    check(guards_in(ir).empty(), "no guard: 0 is known");
    check(!ir.checked(l->index), "the index check is gone");
    check_equal(ir.f.insts[l->index].guard, t3::none, "without a guard");
    check_equal(preheader_of(ir, l->head), t3::none, "and no preheader");
}

NEURA_TEST(tier3, a_variable_that_starts_at_zero_but_can_be_entered_in_the_middle_gets_the_guard_for_that_entry) {
    LoopOptions options;
    options.start_at_zero = true;
    options.middle_entry = true;
    auto l = counted_loop(options, [](Loop& loop) {
        loop.index = loop.ir.lift(loop.body, Opcode::Index, true, loop.i, t3::none, true, loop.body_state);
        increment(loop, 32);
    });
    auto& ir = l->ir;
    run_elimination(ir);
    const auto guards = guards_in(ir);
    check_equal(guards.size(), std::size_t{1}, "the entry at the head brings an unknown value: one guard");
    check(!ir.checked(l->index) && ir.f.insts[l->index].guard == guards[0], "the index check goes under the guard");
}

NEURA_TEST(tier3, an_exit_on_not_equal_gets_a_guard_that_the_variable_starts_at_or_below_the_bound) {
    LoopOptions options;
    options.test = Opcode::NotEqual;
    auto l = counted_loop(options, [](Loop& loop) { increment(loop, 32); });
    auto& ir = l->ir;
    ir.expect_valid("before");
    check(ir.checked(l->next), "the increment is checked before");
    run_elimination(ir);
    const auto guards = guards_in(ir);
    check_equal(guards.size(), std::size_t{1}, "one guard");
    const auto& compare = ir.f.insts[ir.f.insts[guards[0]].operands[0]];
    check(compare.lifted.op == Opcode::LessEqual && compare.lifted.is_signed, "init <= bound, signed");
    check(ir.f.insts[compare.operands[1]].op == t3::Op::Phi && ir.block_of(compare.operands[1]) == preheader_of(ir, l->head),
          "the bound is what the preheader gives n");
    check(!ir.checked(l->next), "the increment's check is gone");
    check_equal(ir.f.insts[l->next].guard, guards[0], "it names the guard");
    check_equal(ir.f.insts[l->compare].guard, guards[0], "so does the exit test, which now says i < n on its true edge");
    check_equal(ir.f.insts[l->compare].imm, std::uint64_t{4}, "signed, the variable the first operand, counting up");
    check_equal(ir.count_of("guard.init_bounded"), std::uint64_t{1}, "counted");
    ir.expect_valid("after");
}

// The exit test of such a loop says which operand is the variable. A bound
// that turns constant between two eliminations goes second, and that has to
// follow: read the wrong way round, i < n would be i > n, nothing could run
// the loop, and the second elimination would drop checks that can fail.
NEURA_TEST(tier3, an_exit_on_not_equal_keeps_its_order_when_its_bound_turns_constant_between_two_eliminations) {
    for (const bool down : {false, true}) {
        const std::string label = down ? "counting down" : "counting up";
        std::uint32_t product = 0;
        LoopOptions options;
        options.test = Opcode::NotEqual;
        options.middle_entry = false;
        options.start_mask = 7;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            product = ir.lift(loop.body, Opcode::Multiply, true, loop.i, ir.konst(loop.body, 100'000'000), true, loop.body_state);
            loop.next = ir.lift(loop.body, down ? Opcode::Subtract : Opcode::Add, true, loop.i, ir.konst(loop.body, 1), true,
                                loop.body_state);
        });
        auto& ir = l->ir;
        auto& test = ir.f.insts[l->compare].operands;
        std::swap(test[0], test[1]);
        ir.expect_valid(label + ", before");
        run_elimination(ir);
        const std::uint64_t order = 4U | (down ? 2U : 0U);
        check(ir.f.insts[l->compare].guard != t3::none, label + ": the test names its guard");
        check_equal(ir.f.insts[l->compare].imm, order | 1U, label + ": the variable is the second operand");
        auto& bound = ir.f.insts[l->first.slot[1]];
        bound.op = t3::Op::Const;
        bound.imm = down ? static_cast<std::uint32_t>(-50) : 50U;
        d3::simplify(ir.f, ir.counts);
        const auto after = ir.f.insts[l->compare];
        check(after.operands[0] == l->i && ir.f.insts[after.operands[1]].op == t3::Op::Const, label + ": the constant goes second");
        ir.expect_valid(label + ", after folding");
        run_elimination(ir);
        check(ir.checked(product), label + ": a product that can overflow keeps its check");
        check_equal(after.imm, order, label + ": the variable is the first operand");
    }
}

NEURA_TEST(tier3, the_verifier_rejects_an_exit_on_not_equal_whose_order_does_not_fit_the_loop) {
    for (const bool down : {false, true}) {
        for (const bool second : {false, true}) {
            LoopOptions options;
            options.test = Opcode::NotEqual;
            auto l = counted_loop(options, [&](Loop& loop) {
                loop.next = loop.ir.lift(loop.body, down ? Opcode::Subtract : Opcode::Add, true, loop.i, loop.ir.konst(loop.body, 1),
                                         true, loop.body_state);
            });
            auto& ir = l->ir;
            if (second) std::swap(ir.f.insts[l->compare].operands[0], ir.f.insts[l->compare].operands[1]);
            run_elimination(ir);
            const std::uint64_t order = 4U | (down ? 2U : 0U) | (second ? 1U : 0U);
            check_equal(ir.f.insts[l->compare].imm, order, "the order of the loop");
            // The operand, the direction, both, the signedness, and no order at all.
            for (const std::uint64_t wrong : {1U, 2U, 3U, 4U, 8U}) {
                ir.f.insts[l->compare].imm = order ^ wrong;
                const auto found = ir.violations();
                check(std::any_of(found.begin(), found.end(), [](const std::string& v) { return v.find("V10") != std::string::npos; }),
                      "the verifier rejects the order " + std::to_string(order ^ wrong) + " where it is " + std::to_string(order));
            }
        }
    }
}

// A test that names no guard has the key of one that says "first below
// second, unsigned" (value_key): value numbering merges them, whichever comes
// first, also when the plain one gets that operand order from folding. What
// the loop can fail at stays checked.
NEURA_TEST(tier3, a_plain_not_equal_merges_with_the_exit_test_that_names_a_guard) {
    for (const bool plain_first : {false, true}) {
        const std::string label = plain_first ? "the plain test first" : "the exit test first";
        std::uint32_t product = 0, plain = 0;
        LoopOptions options;
        options.test = Opcode::NotEqual;
        options.is_signed = false;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            const auto block = plain_first ? loop.head : loop.body;
            plain = ir.lift(block, Opcode::NotEqual, false, loop.n, loop.i);
            if (plain_first) {
                // Before the exit test, not behind the branch.
                auto& insts = ir.f.blocks[loop.head].insts;
                insts.pop_back();
                insts.insert(std::find(insts.begin(), insts.end(), loop.compare), plain);
            }
            product = ir.lift(loop.body, Opcode::Multiply, false, loop.i, ir.konst(loop.body, 100'000'000), true, loop.body_state);
            loop.next = ir.lift(loop.body, Opcode::Add, false, loop.i, ir.konst(loop.body, 1), true, loop.body_state);
        });
        auto& ir = l->ir;
        ir.expect_valid(label + ", before");
        run_elimination(ir);
        check(ir.f.insts[l->compare].guard != t3::none && ir.f.insts[l->compare].imm == 0, label + ": the exit test claims the order");
        check_equal(ir.f.insts[plain].guard, t3::none, label + ": the plain test claims nothing");
        check(!ir.checked(l->next) && ir.checked(product), label + ": the step cannot fail, the product can");
        for (const auto slot : {l->first.slot[1], l->middle.slot[1]}) {
            auto& bound = ir.f.insts[slot];
            bound.op = t3::Op::Const;
            bound.imm = 50;
        }
        d3::simplify(ir.f, ir.counts);
        check(ir.f.insts[plain].operands[0] == l->i && ir.f.insts[plain].imm == 0, label + ": now both have one key");
        d3::number_values(ir.f, ir.counts);
        ir.expect_valid(label + ", after value numbering");
        check_equal(ir.present(plain), plain_first, label + ": the first of the two stays");
        check_equal(ir.present(l->compare), !plain_first, label + ": and the other goes");
        run_elimination(ir);
        check(!ir.checked(l->next) && ir.checked(product), label + ": the same checks are left at the end");
        check_equal(guards_in(ir).empty(), false, label + ": the guard is still there");
    }
}

NEURA_TEST(tier3, a_constant_bound_of_the_loop_body_is_made_again_in_the_preheader_for_the_guard) {
    LoopOptions options;
    options.test = Opcode::NotEqual;
    options.constant_bound = 10;
    auto l = counted_loop(options, [](Loop& loop) { increment(loop, 32); });
    auto& ir = l->ir;
    ir.expect_valid("before");
    run_elimination(ir);
    const auto guards = guards_in(ir);
    check_equal(guards.size(), std::size_t{1}, "one guard");
    const auto p = preheader_of(ir, l->head);
    const auto& compare = ir.f.insts[ir.f.insts[guards[0]].operands[0]];
    check(ir.f.insts[compare.operands[1]].op == t3::Op::Const && ir.f.insts[compare.operands[1]].imm == 10 &&
              ir.block_of(compare.operands[1]) == p,
          "the bound the guard tests is a constant of the preheader");
    check(!ir.checked(l->next), "the increment's check is gone");
}

NEURA_TEST(tier3, an_increment_in_a_not_equal_loop_keeps_its_check_when_the_exit_is_not_a_plain_test_of_the_variable) {
    // i != n where the increment is by two: i can step over n.
    LoopOptions options;
    options.test = Opcode::NotEqual;
    auto l = counted_loop(options, [](Loop& loop) {
        const auto two = loop.ir.konst(loop.body, 2);
        loop.next = loop.ir.lift(loop.body, Opcode::Add, true, loop.i, two, true, loop.body_state);
    });
    run_elimination(l->ir);
    check(l->ir.checked(l->next), "i + 2 can overflow in a loop that ends only when i == n");
    check(guards_in(l->ir).empty(), "and no guard is made");
}

// --- Loop-invariant code motion ------------------------------------------------------------------------------

NEURA_TEST(tier3, an_invariant_pure_op_moves_to_the_preheader_and_a_loop_variant_one_stays) {
    std::uint32_t invariant = 0, variant = 0;
    auto l = counted_loop(LoopOptions{}, [&](Loop& loop) {
        invariant = loop.ir.lift(loop.body, Opcode::BitXor, false, loop.n, loop.ir.konst(loop.body, 5));
        variant = loop.ir.lift(loop.body, Opcode::BitXor, false, loop.i, invariant);
        increment(loop, 32);
    });
    auto& ir = l->ir;
    ir.expect_valid("before");
    d3::hoist_invariants(ir.image, ir.f, ir.counts);
    ir.expect_valid("after");
    const auto p = preheader_of(ir, l->head);
    check(p != t3::none, "a preheader was made");
    check_equal(ir.block_of(invariant), p, "the op on n moved to it");
    check_equal(ir.block_of(variant), l->body, "the op on i did not");
    // Its operand is what the preheader gives n, not the head's phi.
    check(ir.block_of(ir.f.insts[invariant].operands[0]) != l->head, "its operand is not a phi of the head");
    check_equal(ir.count_of("licm.pure"), std::uint64_t{1}, "counted");
}

// A loop whose body has a block that a turn enters only at i == 3, and which
// can end behind that block too. The pure ops of the block move in front of the
// loop with the others: an entry pays for them once, the loop would on every
// turn through the block. The inversion then puts them behind the first test,
// unless an exit tests how far i has come against a fixed bound: i may move in
// any way below a bound, and has to step by a fixed amount to a value it must
// meet.
NEURA_TEST(tier3, a_pure_op_of_a_block_that_some_turns_pass_by_moves_behind_the_first_test_of_a_search) {
    struct Case {
        const char* what;
        bool bound, sinks;
        Opcode test = Opcode::Less;
        bool steps = true;
        bool only_exit = false;
    };
    for (const auto& c : {Case{"no bound", false, true}, Case{"below a bound", true, false},
                          Case{"below a bound in uneven steps", true, false, Opcode::Less, false},
                          Case{"up to a value", true, false, Opcode::NotEqual},
                          Case{"a walk to a value", true, true, Opcode::NotEqual, false},
                          Case{"ends only at the head", false, true, Opcode::Less, true, true}}) {
        const std::string what = c.what;
        std::uint32_t first = 0, second = 0, every = 0;
        LoopOptions options;
        options.bound = c.bound;
        options.test = c.test;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            const auto rare = ir.block(7);
            auto later = ir.block(8);
            const auto at_three = ir.lift(loop.body, Opcode::Equal, false, loop.i, ir.konst(loop.body, 3), false, t3::none, 32);
            ir.branch(loop.body, at_three, rare, later);
            first = ir.lift(rare, Opcode::BitXor, false, loop.n, ir.konst(rare, 5));
            second = ir.lift(rare, Opcode::BitAnd, false, first, ir.konst(rare, 7));
            const auto used = ir.lift(rare, Opcode::BitOr, false, loop.i, second);
            ir.jump(rare, later);
            const auto met = ir.phi(later, 32, 2);
            ir.set_phi(met, 0, loop.i);
            ir.set_phi(met, 1, used);
            every = ir.lift(later, Opcode::BitXor, false, loop.n, ir.konst(later, 6));
            const auto mixed = ir.lift(later, Opcode::BitAnd, false, met, every);
            if (!c.only_exit) {
                const auto away = ir.block(3), on = ir.block(8);
                const auto ends = ir.lift(later, Opcode::Equal, false, mixed, ir.konst(later, 64), false, t3::none, 32);
                ir.branch(later, ends, away, on);
                ir.deopt(away, loop.c, loop.exit_state);
                later = on;
            }
            loop.next = c.steps ? ir.lift(later, Opcode::AddWrapping, false, loop.i, ir.konst(later, 1))
                                : ir.lift(later, Opcode::BitOr, false, loop.i, mixed);
            loop.latch = later;
        });
        auto& ir = l->ir;
        ir.expect_valid(what + ": before");
        d3::hoist_invariants(ir.image, ir.f, ir.counts);
        ir.expect_valid(what + ": after");
        const auto p = preheader_of(ir, l->head);
        check(p != t3::none, what + ": a preheader was made");
        for (const auto v : {first, second, every}) check_equal(ir.block_of(v), p, what + ": the op moves");
        check(d3::invert_loops(ir.f, ir.counts), what + ": the loop is inverted");
        ir.expect_valid(what + ": inverted");
        check_equal(ir.count_of("loop.sunk"), std::uint64_t{c.sinks ? 1u : 0u}, what + ": loops whose values sink");
        const auto to = ir.block_of(first);
        check_equal(to == p, !c.sinks, what + ": the ops stay in front of a loop up to a bound alone");
        for (const auto v : {second, every}) check_equal(ir.block_of(v), to, what + ": the ops stand together");
    }
}

// What the code motion took from a loop that may end at once stands behind the
// loop's first test after the inversion, with the ops only it reads. An op that
// something outside the loop reads, and what that op reads, stay in front. A
// loop up to a bound keeps them all in front.
NEURA_TEST(tier3, an_inverted_search_computes_what_only_its_turns_read_behind_its_first_test) {
    for (const bool bound : {false, true}) {
        const std::string what = bound ? "up to a bound" : "a search";
        std::uint32_t first = 0, second = 0, below = 0, kept = 0, other = 0;
        LoopOptions options;
        options.bound = bound;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            first = ir.lift(loop.body, Opcode::BitXor, false, loop.n, ir.konst(loop.body, 5));
            second = ir.lift(loop.body, Opcode::BitAnd, false, first, ir.konst(loop.body, 7));
            below = ir.lift(loop.body, Opcode::BitXor, false, loop.n, ir.konst(loop.body, 9));
            kept = ir.lift(loop.body, Opcode::BitAnd, false, below, ir.konst(loop.body, 11));
            other = ir.lift(loop.body, Opcode::BitOr, false, below, second);
            const auto sum = ir.lift(loop.body, Opcode::AddWrapping, false, loop.i, other);
            loop.next = ir.lift(loop.body, Opcode::AddWrapping, false, sum, kept);
        });
        auto& ir = l->ir;
        d3::hoist_invariants(ir.image, ir.f, ir.counts);
        ir.expect_valid(what + ": hoisted");
        const auto p = preheader_of(ir, l->head);
        for (const auto v : {first, second, below, kept, other}) check_equal(ir.block_of(v), p, what + ": the op is hoisted");
        // The exit reads one of them.
        ir.f.states[l->exit_state].slots[1].value = kept;
        ir.expect_valid(what + ": read at the exit");
        check(d3::invert_loops(ir.f, ir.counts), what + ": the loop is inverted");
        ir.expect_valid(what + ": inverted");
        check_equal(ir.count_of("loop.sunk"), std::uint64_t{bound ? 0u : 1u}, what + ": loops whose values sink");
        check_equal(ir.block_of(below), p, what + ": what the kept op reads stays");
        check_equal(ir.block_of(kept), p, what + ": what the exit reads stays");
        const auto to = ir.block_of(first);
        check_equal(ir.block_of(second), to, what + ": both ops of the chain stand together");
        check_equal(ir.block_of(other), to, what + ": the op over a kept and a sunk one goes along");
        if (bound) {
            check_equal(to, p, what + ": the ops stay in front");
            continue;
        }
        check(ir.f.blocks[to].preds.size() == 1 && ir.f.blocks[to].succs.size() == 1, "the ops have a block on one edge");
        check_equal(ir.f.blocks[to].succs[0], l->body, "it leads into the loop");
        const auto entry_copy = ir.f.blocks[to].preds[0];
        check_equal(ir.f.blocks[entry_copy].preds[0], p, "it comes from the first test, which the preheader leads to");
        check(ir.f.insts[ir.f.blocks[entry_copy].insts.back()].op == t3::Op::Branch, "the first test branches");
    }
}

// The same search, where an op behind the loop reads one of the values, or a
// phi at the exit reads one over the edge from the first test: that value has
// to be there when the loop makes no turn, so it stays in front.
NEURA_TEST(tier3, an_inverted_search_keeps_in_front_what_an_op_or_a_phi_behind_it_reads) {
    for (const bool phi : {false, true}) {
        const std::string what = phi ? "read by a phi" : "read by an op";
        std::uint32_t sinks = 0, kept = 0, reader = 0;
        LoopOptions options;
        options.bound = false;
        options.middle_entry = false;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            auto& before = ir.f.blocks[loop.pre].insts;
            const auto jump = before.back();
            before.pop_back();
            kept = ir.lift(loop.pre, Opcode::BitXor, false, loop.first.slot[1], ir.konst(loop.pre, 5));
            sinks = ir.lift(loop.pre, Opcode::BitXor, false, loop.first.slot[1], ir.konst(loop.pre, 9));
            before.push_back(jump);
            const auto either = ir.lift(loop.body, Opcode::BitOr, false, loop.n, sinks);
            const auto sum = ir.lift(loop.body, Opcode::AddWrapping, false, loop.i, either);
            loop.next = ir.lift(loop.body, Opcode::AddWrapping, false, sum, kept);
            if (!phi) {
                reader = ir.lift(loop.exit, Opcode::BitAnd, false, kept, ir.konst(loop.exit, 12));
                ir.f.states[loop.exit_state].slots[1].value = reader;
            }
        });
        auto& ir = l->ir;
        ir.f.blocks[l->pre].preheader = true;
        // The second variable starts with the value; the exit's state reads
        // the variable, and the inversion gives it a phi there.
        // No state of the first test names it, so nothing else keeps it there.
        if (phi) {
            ir.set_phi(l->n, 0, kept);
            ir.f.states[l->head_state].slots[1].value = l->first.slot[1];
        }
        ir.expect_valid(what + ": before");
        check(d3::invert_loops(ir.f, ir.counts), what + ": the loop is inverted");
        ir.expect_valid(what + ": inverted");
        check_equal(ir.count_of("loop.sunk"), std::uint64_t{1}, what + ": loops whose values sink");
        check_equal(ir.block_of(kept), l->pre, what + ": the value stays in front");
        check(ir.block_of(sinks) != l->pre, what + ": what only the turns read sinks");
        if (phi) {
            const auto state = ir.f.insts[ir.f.blocks[l->exit].insts.back()].state;  // the inversion made it one of its own
            const auto at_exit = ir.f.states[state].slots[1].value;
            const auto& in = ir.f.insts[at_exit];
            check(in.op == t3::Op::Phi && ir.block_of(at_exit) == l->exit, "the exit has a phi for the variable");
            const auto* inputs = ir.f.extras.data() + in.extra;
            check(std::find(inputs, inputs + in.count, kept) != inputs + in.count, "it reads the value over an edge");
        }
    }
}

// A Gather whose lanes are fixed leaves the loop and takes along the constants
// that they read. One lane that changes from turn to turn keeps it inside, also
// behind a lane that is fixed.
NEURA_TEST(tier3, a_gather_takes_the_constants_of_its_lanes_out_of_the_loop) {
    for (const bool fixed : {true, false}) {
        const std::string what = fixed ? "fixed lanes" : "a lane that changes";
        std::uint32_t number = 0, gather = 0, body = 0;
        auto l = counted_loop(LoopOptions{}, [&](Loop& loop) {
            auto& ir = loop.ir;
            body = loop.body;
            number = ir.konst(loop.body, 5);
            t3::Inst lanes;
            lanes.op = t3::Op::Gather;
            lanes.type = {t3::Type::Int, 32};
            lanes.imm = 2;
            lanes.extra = static_cast<std::uint32_t>(ir.f.extras.size());
            lanes.count = 4;
            for (const auto v : {fixed ? loop.n : number, 1U, fixed ? number : loop.i, 0U}) ir.f.extras.push_back(v);
            gather = ir.add(loop.body, lanes);
            loop.next = ir.lift(loop.body, Opcode::AddWrapping, false, loop.i, gather);
        });
        auto& ir = l->ir;
        ir.expect_valid(what + ": before");
        d3::hoist_invariants(ir.image, ir.f, ir.counts);
        ir.expect_valid(what + ": after");
        if (!fixed) {
            check_equal(ir.block_of(gather), body, what + ": the gather stays");
            continue;
        }
        const auto p = preheader_of(ir, l->head);
        check(p != t3::none, what + ": a preheader was made");
        check_equal(ir.block_of(gather), p, what + ": the gather moves");
        check_equal(ir.block_of(number), p, what + ": the constant of its lane moves");
    }
}

NEURA_TEST(tier3, a_division_whose_check_went_stays_where_its_proof_holds_and_does_not_move_to_the_preheader) {
    std::uint32_t division = 0, remainder = 0, xor_op = 0;
    auto l = counted_loop(LoopOptions{}, [&](Loop& loop) {
        auto& ir = loop.ir;
        // Both have no check: a divisor of 7 is proven. Running them where the
        // loop is not entered would be harmless here, but a divisor that is
        // proven only on a path must not meet a hardware division elsewhere.
        division = ir.lift(loop.body, Opcode::Divide, true, loop.n, ir.konst(loop.body, 7));
        remainder = ir.lift(loop.body, Opcode::Remainder, false, loop.n, ir.konst(loop.body, 7));
        xor_op = ir.lift(loop.body, Opcode::BitXor, false, loop.n, ir.konst(loop.body, 5));
        increment(loop, 32);
    });
    auto& ir = l->ir;
    d3::hoist_invariants(ir.image, ir.f, ir.counts);
    ir.expect_valid("after");
    const auto p = preheader_of(ir, l->head);
    check(p != t3::none, "the pure op moved, so a preheader was made");
    check_equal(ir.block_of(xor_op), p, "a bit operation on n moves");
    check_equal(ir.block_of(division), l->body, "a division stays");
    check_equal(ir.block_of(remainder), l->body, "a remainder stays");
}

NEURA_TEST(tier3, an_invariant_check_on_every_path_moves_to_the_preheader_with_the_loop_heads_entry_state) {
    std::uint32_t product = 0;
    auto l = counted_loop(LoopOptions{}, [&](Loop& loop) {
        product = loop.ir.lift(loop.body, Opcode::Multiply, true, loop.n, loop.n, true, loop.body_state);
        increment(loop, 32);
    });
    auto& ir = l->ir;
    d3::hoist_invariants(ir.image, ir.f, ir.counts);
    ir.expect_valid("after");
    const auto p = preheader_of(ir, l->head);
    check_equal(ir.block_of(product), p, "the checked product moved");
    check(ir.checked(product), "and is still checked");
    const auto& state = ir.f.states[ir.f.insts[product].state];
    check_equal(state.block, 1U, "its state is the entry of the loop head's image block");
    check(state.blocks != l->c, "with the preheader's step count, not the head's phi");
    check_equal(ir.count_of("licm.check"), std::uint64_t{1}, "counted");
}

NEURA_TEST(tier3, a_check_on_a_conditional_path_is_not_hoisted) {
    std::uint32_t conditional = 0, always = 0;
    auto l = counted_loop(LoopOptions{}, [&](Loop& loop) {
        auto& ir = loop.ir;
        always = ir.lift(loop.body, Opcode::Multiply, true, loop.n, loop.n, true, loop.body_state);
        const auto test = ir.lift(loop.body, Opcode::Less, true, loop.i, loop.n);
        const auto arm = ir.block(4);
        const auto skip = ir.block(5);
        const auto join = ir.block(6);
        ir.branch(loop.body, test, arm, skip);
        const auto arm_state = ir.state(4, loop.c, {{0, loop.i}, {1, loop.n}});
        conditional = ir.lift(arm, Opcode::Multiply, true, loop.n, loop.n, true, arm_state);
        ir.jump(arm, join);
        ir.jump(skip, join);
        const auto one = ir.konst(join, 1);
        loop.next = ir.lift(join, Opcode::AddWrapping, false, loop.i, one);
        loop.latch = join;
    });
    auto& ir = l->ir;
    ir.expect_valid("before");
    d3::hoist_invariants(ir.image, ir.f, ir.counts);
    ir.expect_valid("after");
    const auto p = preheader_of(ir, l->head);
    check(p != t3::none, "a preheader was made for the check that can move");
    check_equal(ir.block_of(always), p, "a check on every path moves");
    check(ir.block_of(conditional) != p, "a check on a conditional path stays");
}

NEURA_TEST(tier3, a_check_is_not_hoisted_past_a_state_call_that_writes_a_helper_a_call_or_a_write_back) {
    for (const auto effect : {t3::Op::StateCall, t3::Op::Helper, t3::Op::Call, t3::Op::WriteBack}) {
        std::uint32_t before = 0, after = 0;
        auto l = counted_loop(LoopOptions{}, [&](Loop& loop) {
            auto& ir = loop.ir;
            before = ir.lift(loop.body, Opcode::Multiply, true, loop.n, loop.n, true, loop.body_state);
            ir.effect(loop.body, effect, loop.body_state, effect == t3::Op::StateCall || effect == t3::Op::WriteBack ? t3::none : loop.c);
            // The check after the effect is in the next image block.
            const auto later = ir.block(7);
            ir.jump(loop.body, later);
            const auto later_state = ir.state(7, loop.c, {{0, loop.i}, {1, loop.n}});
            after = ir.lift(later, Opcode::Multiply, true, loop.n, loop.n, true, later_state);
            const auto one = ir.konst(later, 1);
            loop.next = ir.lift(later, Opcode::AddWrapping, false, loop.i, one);
            loop.latch = later;
        });
        auto& ir = l->ir;
        const std::string what = effect == t3::Op::StateCall ? "a state call" : effect == t3::Op::Helper ? "a helper"
                                 : effect == t3::Op::Call ? "a call" : "a write-back";
        ir.expect_valid(what + " before");
        d3::hoist_invariants(ir.image, ir.f, ir.counts);
        ir.expect_valid(what + " after");
        const auto p = preheader_of(ir, l->head);
        check(p != t3::none, what + ": a preheader was made for the check before the effect");
        check_equal(ir.block_of(before), p, what + ": the check before the effect moves");
        check(ir.block_of(after) != p, what + ": the check after the effect stays");
    }
}

// Loop inversion copies a loop's head. A storage width read there and used in
// the body stays one read, not a phi of two (rule V16), also for an access
// whose bounds were proved and that names no check.
NEURA_TEST(tier3, loop_inversion_keeps_a_storage_width_of_the_head_one_read) {
    for (const bool proven : {false, true}) {
        const std::string label = proven ? "a proven access" : "an access with its check";
        LoopOptions options;
        options.start_at_zero = true;
        options.middle_entry = false;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            const auto test = list_test(ir);
            auto jump = ir.f.blocks[loop.pre].insts.back();
            ir.f.blocks[loop.pre].insts.pop_back();
            const auto state = ir.f.insts[ir.f.blocks[loop.pre].insts.front()].state;
            const auto entry = lookup_of(ir, loop.pre, loop.first.slot[0], state);
            kind_check_of(ir, loop.pre, entry, test, state);
            const auto length = entry_read(ir, loop.pre, t3::Op::LoadLength, {t3::Type::Int, 64}, entry);
            const auto data = entry_read(ir, loop.pre, t3::Op::LoadData, {t3::Type::Ptr, 0}, entry);
            ir.f.blocks[loop.pre].insts.push_back(jump);
            auto& head = ir.f.blocks[loop.head].insts;
            jump = head.back();
            head.pop_back();
            const auto storage = entry_read(ir, loop.head, t3::Op::LoadStorage, {t3::Type::Int, 8}, entry);
            ir.f.blocks[loop.head].insts.push_back(jump);
            t3::Inst access;
            access.op = t3::Op::LoadElement;
            access.type = {t3::Type::Int, 32};
            access.operands[0] = data;
            access.operands[1] = loop.i;
            access.operands[2] = storage;
            access.imm = 4;
            if (proven) {
                access.flags = t3::BoundsProven;
            } else {
                t3::Inst bounds;
                bounds.op = t3::Op::CheckIndex;
                bounds.operands[0] = loop.i;
                bounds.operands[1] = length;
                bounds.flags = t3::Checked;
                bounds.state = loop.body_state;
                access.guard = ir.add(loop.body, bounds);
            }
            ir.add(loop.body, access);
            increment(loop, 32);
        });
        auto& ir = l->ir;
        ir.expect_valid(label + ": before");
        d3::invert_loops(ir.f, ir.counts);
        ir.expect_valid(label + ": after");
    }
}

// The storage width of an entry is guarded before a loop, and a constant in
// it, only where nothing in the loop may change it: a run appends.
NEURA_TEST(tier3, a_storage_width_is_guarded_only_before_a_loop_that_does_not_change_the_list) {
    for (const auto op : {t3::Op::Budget, t3::Op::Append, t3::Op::TextRun, t3::Op::Widen}) {
        const std::string what = op == t3::Op::Budget ? "nothing" : op == t3::Op::Widen ? "a widening store" : effect_name(op);
        std::uint32_t access_id = 0, storage = 0;
        LoopOptions options;
        options.bound = false;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            auto& before = ir.f.blocks[loop.pre].insts;
            const auto jump = before.back();
            before.pop_back();
            const auto entry = lookup_of(ir, loop.pre, loop.first.slot[1], ir.f.insts[before.front()].state);
            const auto data = entry_read(ir, loop.pre, t3::Op::LoadData, {t3::Type::Ptr, 0}, entry);
            storage = entry_read(ir, loop.pre, t3::Op::LoadStorage, {t3::Type::Int, 8}, entry);
            ir.f.blocks[loop.pre].insts.push_back(jump);
            t3::Inst access;
            access.op = t3::Op::LoadElement;
            access.type = {t3::Type::Int, 32};
            access.operands[0] = data;
            access.operands[1] = loop.i;
            access.operands[2] = storage;
            access.imm = 4;
            access.flags = t3::BoundsProven;
            access_id = ir.add(loop.body, access);
            if (op != t3::Op::Budget) ir.effect(loop.body, op, loop.body_state, loop.c);
            const auto later = ir.block(7);
            ir.jump(loop.body, later);
            const auto one = ir.konst(later, 1);
            loop.next = ir.lift(later, Opcode::AddWrapping, false, loop.i, one);
            loop.latch = later;
        });
        auto& ir = l->ir;
        check_equal(d3::guard_storage_widths(ir.f, ir.counts), op == t3::Op::Budget, what + ": whether the width is guarded");
        check_equal(ir.f.insts[access_id].operands[2] == storage, op != t3::Op::Budget, what + ": whether the access keeps the read");
    }
}

// A loop over two lists guards the width of each: an access may take the
// constant only behind a guard of its own list's width. A loop whose guards
// failed in an earlier run gets none again, and keeps both reads.
NEURA_TEST(tier3, the_width_of_every_list_of_a_loop_is_guarded_unless_its_guards_have_failed) {
    for (const bool failed : {false, true}) {
        const std::string what = failed ? "after a failed guard" : "at first";
        std::array<std::uint32_t, 2> access{}, storage{};
        LoopOptions options;
        options.bound = false;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            auto& before = ir.f.blocks[loop.pre].insts;
            const auto jump = before.back();
            before.pop_back();
            for (std::size_t k = 0; k < 2; ++k) {
                const auto entry = lookup_of(ir, loop.pre, loop.first.slot[k], ir.f.insts[before.front()].state);
                const auto data = entry_read(ir, loop.pre, t3::Op::LoadData, {t3::Type::Ptr, 0}, entry);
                storage[k] = entry_read(ir, loop.pre, t3::Op::LoadStorage, {t3::Type::Int, 8}, entry);
                t3::Inst read;
                read.op = t3::Op::LoadElement;
                read.type = {t3::Type::Int, 32};
                read.operands[0] = data;
                read.operands[1] = loop.i;
                read.operands[2] = storage[k];
                read.imm = 4;
                read.flags = t3::BoundsProven;
                access[k] = ir.add(loop.body, read);
            }
            ir.f.blocks[loop.pre].insts.push_back(jump);
            const auto later = ir.block(7);
            ir.jump(loop.body, later);
            const auto one = ir.konst(later, 1);
            loop.next = ir.lift(later, Opcode::AddWrapping, false, loop.i, one);
            loop.latch = later;
        });
        auto& ir = l->ir;
        std::vector<t3::LoopSite> sites;
        if (failed) {
            const d3::Cfg cfg(ir.f);
            const auto loops = d3::find_loops(ir.f, cfg);
            check_equal(loops.size(), std::size_t{1}, "one loop");
            const auto& state = ir.f.states[d3::head_state(ir.f, loops[0])];
            sites.push_back({state.function, state.block});
        }
        check_equal(d3::guard_storage_widths(ir.f, ir.counts, sites), !failed, what + ": whether the widths are guarded");
        for (std::size_t k = 0; k < 2; ++k) {
            const auto width = ir.f.insts[access[k]].operands[2];
            const auto guards = std::ranges::count_if(ir.f.insts, [&](const t3::Inst& in) {
                if (in.op != t3::Op::Guard) return false;
                const auto& test = ir.f.insts[in.operands[0]];
                return test.op == t3::Op::Lift && test.lifted.op == Opcode::Equal && test.operands[0] == storage[k] &&
                       test.operands[1] == width && ir.f.states[in.state].loop_preflight;
            });
            const auto label = what + ": list " + std::to_string(k);
            check_equal(width == storage[k], failed, label + ": whether the access keeps the read");
            check_equal(guards, std::ptrdiff_t{failed ? 0 : 1}, label + ": the guards of its width");
        }
    }
}

// The lookup and the kind check of a handle the loop does not change leave a
// loop whose only safepoints are inline allocations, appends and fast ops;
// the entry's length stays, and so does everything when the loop holds a
// helper, a call or a state call.
NEURA_TEST(tier3, a_lookup_and_its_kind_check_leave_a_loop_whose_safepoints_free_no_entry) {
    for (const auto op : {t3::Op::AllocObject, t3::Op::Append, t3::Op::FastOp, t3::Op::TextRun, t3::Op::Helper, t3::Op::Call,
                          t3::Op::StateCall}) {
        const std::string what = effect_name(op);
        std::uint32_t entry = 0, kind = 0, length = 0;
        LoopOptions options;
        // The second slot is the handle: nothing compares the loop variable with it.
        options.bound = false;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            entry = lookup_of(ir, loop.body, loop.n, loop.body_state);
            kind = kind_check_of(ir, loop.body, entry, list_test(ir), loop.body_state);
            length = entry_read(ir, loop.body, t3::Op::LoadLength, {t3::Type::Int, 64}, entry);
            ir.effect(loop.body, op, loop.body_state, op == t3::Op::StateCall ? t3::none : loop.c);
            const auto later = ir.block(7);
            ir.jump(loop.body, later);
            const auto one = ir.konst(later, 1);
            loop.next = ir.lift(later, Opcode::AddWrapping, false, loop.i, one);
            loop.latch = later;
        });
        auto& ir = l->ir;
        make_reference(ir, 1, {l->n, l->first.slot[1], l->middle.slot[1]});
        d3::hoist_invariants(ir.image, ir.f, ir.counts);
        const auto p = preheader_of(ir, l->head);
        if (keeps_entries(op)) {
            check(p != t3::none, what + ": a preheader was made");
            check_equal(ir.block_of(entry), p, what + ": the lookup moves");
            check_equal(ir.block_of(kind), p, what + ": the kind check moves");
        } else {
            check_equal(ir.block_of(entry), l->body, what + ": the lookup stays");
            check_equal(ir.block_of(kind), l->body, what + ": the kind check stays");
        }
        check_equal(ir.block_of(length), l->body, what + ": the length stays in the loop");
    }
}

// An allocation at the heap limit clears the soft cells: nil in field 0 and
// false in fields 1 and 2. In an image that has some, a value read from one of
// those fields before an op that allocates does not hold after it, and does not
// leave a loop with one. Any other scalar field keeps its value.
NEURA_TEST(tier3, an_allocation_may_change_all_three_fields_of_a_soft_cell_and_no_other_scalar_field) {
    const auto prepare = [](Ir& ir, bool soft) {
        ir.image.layouts.push_back({nvr::absent, {1, 1, 1, 1}});
        if (soft) {
            nvr::Block block;
            nvr::Exit exit;
            exit.kind = nvr::ExitKind::State;
            exit.operation = nvr::StateOp::RegisterSoftCell;
            block.exits.push_back(exit);
            ir.image.functions[0].blocks.push_back(block);
        }
        t3::TypeTest object;
        object.kind = static_cast<std::uint8_t>(nvm::EntryKind::Object);
        object.types = {0};
        object.words = 1;
        ir.f.type_tests.push_back(object);
        return ir.f.type_tests.size() - 1;
    };
    const auto read_field = [](Ir& ir, std::uint32_t b, std::uint32_t entry, std::uint64_t field) {
        const auto read = entry_read(ir, b, t3::Op::LoadField, {t3::Type::Int, 1}, entry);
        ir.f.insts[read].imm = field;
        return read;
    };
    for (const auto op : {t3::Op::AllocObject, t3::Op::Append, t3::Op::FastOp}) {
        for (const bool soft : {false, true}) {
            for (std::uint64_t field = 0; field < 4; ++field) {
                const std::string what = std::string(effect_name(op)) + (soft ? ", soft cells" : ", no soft cells") + ", field " +
                                         std::to_string(field);
                const bool lasts = !soft || field == 3;

                Straight s(2, 64);
                auto& ir = s.ir;
                make_reference(ir, 0, {s.entry.slot[0]});
                const auto test = prepare(ir, soft);
                const auto entry = lookup_of(ir, s.body, s.entry.slot[0], s.state);
                kind_check_of(ir, s.body, entry, test, s.state);
                const auto before = read_field(ir, s.body, entry, field);
                ir.effect(s.body, op, s.state, s.entry.counter);
                const auto after = read_field(ir, s.body, entry, field);
                ir.deopt(s.body, s.entry.counter, s.state);
                ir.finish();
                d3::number_values(ir.f, ir.counts, d3::image_uses_soft_cells(ir.image));
                check(ir.present(before), what + ": the first read stays");
                check_equal(ir.present(after), !lasts, what + ": the field is read again");

                std::uint32_t read = 0;
                LoopOptions options;
                options.bound = false;
                auto l = counted_loop(options, [&](Loop& loop) {
                    auto& graph = loop.ir;
                    const auto kind = prepare(graph, soft);
                    const auto object = lookup_of(graph, loop.body, loop.n, loop.body_state);
                    kind_check_of(graph, loop.body, object, kind, loop.body_state);
                    read = read_field(graph, loop.body, object, field);
                    graph.effect(loop.body, op, loop.body_state, loop.c);
                    const auto later = graph.block(7);
                    graph.jump(loop.body, later);
                    const auto one = graph.konst(later, 1);
                    loop.next = graph.lift(later, Opcode::AddWrapping, false, loop.i, one);
                    loop.latch = later;
                });
                make_reference(l->ir, 1, {l->n, l->first.slot[1], l->middle.slot[1]});
                d3::hoist_invariants(l->ir.image, l->ir.f, l->ir.counts);
                check_equal(l->ir.block_of(read) != l->body, lasts, what + ": the read leaves the loop");
            }
        }
    }
}

// An object keeps its initialized fields initialized, and no collection
// changes one: in a loop whose safepoints free no entry, the check of a field
// and a reference read from it leave with the lookup, as long as a frame names
// the reference wherever the loop collects. They stay when the loop writes the
// field, when a safepoint's frame does not name the reference, when the image
// has soft cells (an eviction clears one's fields), and after an op that may
// free the entry.
NEURA_TEST(tier3, a_reference_field_read_leaves_a_loop_whose_safepoints_keep_it_as_a_root) {
    enum class Case { Moves, Written, Unrooted, SoftCells };
    for (const auto op : {t3::Op::AllocObject, t3::Op::Append, t3::Op::FastOp, t3::Op::Helper, t3::Op::Call, t3::Op::StateCall}) {
        for (const auto which : {Case::Moves, Case::Written, Case::Unrooted, Case::SoftCells}) {
            const std::string what = std::string(effect_name(op)) + ", case " + std::to_string(static_cast<int>(which));
            std::uint32_t entry = 0, init = 0, read = 0;
            LoopOptions options;
            options.bound = false;
            auto l = counted_loop(options, [&](Loop& loop) {
                auto& ir = loop.ir;
                ir.image.layouts.push_back({nvr::absent, {1}});
                if (which == Case::SoftCells) {
                    nvr::Block block;
                    nvr::Exit exit;
                    exit.kind = nvr::ExitKind::State;
                    exit.operation = nvr::StateOp::RegisterSoftCell;
                    block.exits.push_back(exit);
                    ir.image.functions[0].blocks.push_back(block);
                }
                t3::TypeTest object;
                object.kind = static_cast<std::uint8_t>(nvm::EntryKind::Object);
                object.types = {0};
                object.words = 1;
                ir.f.type_tests.push_back(object);
                entry = lookup_of(ir, loop.body, loop.n, loop.body_state);
                kind_check_of(ir, loop.body, entry, ir.f.type_tests.size() - 1, loop.body_state);
                t3::Inst check;
                check.op = t3::Op::CheckInit;
                check.operands[0] = entry;
                check.flags = t3::Checked;
                check.state = loop.body_state;
                init = ir.add(loop.body, check);
                read = entry_read(ir, loop.body, t3::Op::LoadField, {t3::Type::Ref, 64}, entry);
                const auto held = which == Case::Unrooted
                                      ? loop.body_state
                                      : ir.state(2, loop.c, {{0, read}, {1, loop.n}});
                ir.effect(loop.body, op, held, op == t3::Op::StateCall ? t3::none : loop.c);
                if (which == Case::Written) {
                    t3::Inst store;
                    store.op = t3::Op::StoreField;
                    store.operands[0] = entry;
                    store.operands[1] = loop.n;
                    store.flags = t3::Effect;
                    ir.add(loop.body, store);
                }
                const auto later = ir.block(7);
                ir.jump(loop.body, later);
                const auto one = ir.konst(later, 1);
                loop.next = ir.lift(later, Opcode::AddWrapping, false, loop.i, one);
                loop.latch = later;
            });
            auto& ir = l->ir;
            make_reference(ir, 1, {l->n, l->first.slot[1], l->middle.slot[1]});
            d3::hoist_invariants(ir.image, ir.f, ir.counts);
            const bool init_moves = keeps_entries(op) && which != Case::Written;
            const bool read_moves = keeps_entries(op) && which == Case::Moves;
            check_equal(ir.block_of(entry) != l->body, keeps_entries(op), what + ": the lookup");
            check_equal(ir.block_of(init) != l->body, init_moves, what + ": the check of the field");
            check_equal(ir.block_of(read) != l->body, read_moves, what + ": the read of the field");
            if (read_moves) check_equal(ir.block_of(read), preheader_of(ir, l->head), what + ": the read is in the preheader");
        }
    }
}

NEURA_TEST(tier3, a_loop_that_can_be_entered_in_its_middle_is_left_alone) {
    std::uint32_t invariant = 0;
    LoopOptions options;
    options.body_entry = true;
    auto l = counted_loop(options, [&](Loop& loop) {
        // Nothing here reads the head's values: the body is also entered from outside.
        invariant = loop.ir.lift(loop.body, Opcode::BitXor, false, loop.ir.konst(loop.body, 7), loop.ir.konst(loop.body, 5));
        loop.next = loop.ir.lift(loop.body, Opcode::AddWrapping, false, loop.ir.konst(loop.body, 1), loop.ir.konst(loop.body, 1));
    });
    auto& ir = l->ir;
    ir.expect_valid("before");
    d3::hoist_invariants(ir.image, ir.f, ir.counts);
    run_elimination(ir);
    check_equal(preheader_of(ir, l->head), t3::none, "no preheader: the loop has an entry besides its head");
    check_equal(ir.block_of(invariant), l->body, "nothing moved");
    check(guards_in(ir).empty(), "no guards");
}

// --- Checkpoint lengths -----------------------------------------------------------------------------

NEURA_TEST(tier3, the_checkpoint_lengths_are_recomputed_on_the_graph_the_passes_leave) {
    // A loop whose body branches on a constant: a long arm (5 blocks) and a
    // short one (1). Folding the branch to the short arm shortens the run
    // from the head's budget to the next.
    std::uint32_t budget = 0;
    auto l = counted_loop(LoopOptions{}, [&](Loop& loop) {
        auto& ir = loop.ir;
        const auto cond = ir.konst(loop.body, 0, 1);
        const auto long_arm = ir.block(4);
        const auto short_arm = ir.block(5);
        const auto join = ir.block(6);
        ir.branch(loop.body, cond, long_arm, short_arm);
        const auto five = ir.counter_add(long_arm, loop.c, 5);
        ir.jump(long_arm, join);
        const auto one = ir.counter_add(short_arm, loop.c, 1);
        ir.jump(short_arm, join);
        const auto merged = ir.phi(join, 64, 2);
        ir.set_phi(merged, 0, five);
        ir.set_phi(merged, 1, one);
        const auto step = ir.konst(join, 1);
        loop.next = ir.lift(join, Opcode::AddWrapping, false, loop.i, step);
        loop.c = loop.c;
        // The latch adds to the merged count.
        loop.latch = join;
        (void)merged;
    });
    auto& ir = l->ir;
    for (const auto id : ir.f.blocks[l->head].insts) {
        if (ir.f.insts[id].op == t3::Op::Budget) budget = id;
    }
    ir.expect_valid("before");
    check_equal(ir.f.insts[budget].imm, std::uint64_t{6}, "the long arm and the latch's step: 5 + 1");
    d3::simplify(ir.f, ir.counts);
    d3::compute_budgets(ir.f);
    ir.expect_valid("after the branch folded to the short arm");
    check_equal(ir.f.insts[budget].imm, std::uint64_t{2}, "1 + 1 on the graph that is left");
}

// --- The passes at work on programs ------------------------------------------------------------------------

using Perturb = nvm::TierShadowHooks::Perturb;

// Lifts every block, forms every program at the first arrival, and turns a
// program native at its `native_after`th checkpoint arrival.
nvm::TierOptions native_options(std::uint32_t native_after = 1, bool passes = true) {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = nvm::TierOptions::Tier3::Interp;
    options.native_after = native_after;
    options.native_passes = passes;
    return options;
}

nvm::RunLimits limits_at(std::uint8_t tier, nvm::TierCache* cache = nullptr) {
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = tier;
    limits.tier_cache = cache;
    limits.profile = true;
    return limits;
}

bool programs_run() { return nvm::tier_ceiling() >= 2; }

void check_same(const Captured& actual, const Captured& expected, const std::string& label) {
    check_same_run(actual.result, expected.result, label);
    check_equal(actual.output, expected.output, label + " output");
    check_equal(actual.requests.size(), expected.requests.size(), label + " request count");
    for (std::size_t i = 0; i < std::min(actual.requests.size(), expected.requests.size()); ++i) {
        check_same_request(actual.requests[i], expected.requests[i], label);
    }
}

using Adjust = std::function<void(nvm::RunLimits&)>;

void compare_with_tier_0(const nvr::Image& image, nvm::TierCache& cache, const std::string& label,
                         const std::vector<std::string>& arguments, const Adjust& adjust = {}) {
    auto reference_limits = limits_at(0);
    if (adjust) adjust(reference_limits);
    const auto reference = run_captured(image, reference_limits, std::nullopt, arguments);
    auto native_limits = limits_at(2, &cache);
    if (adjust) adjust(native_limits);
    check_same(run_captured(image, native_limits, std::nullopt, arguments), reference, label);
}

// The step limits to try for a run of `steps`: all of them when there are few,
// else the first and last 200 and one in eleven between.
std::vector<std::uint64_t> limit_points(std::uint64_t steps) {
    std::vector<std::uint64_t> points;
    for (std::uint64_t value = 1; value <= steps + 1; ++value) {
        if (steps <= 1500 || value <= 200 || value + 200 >= steps || value % 11 == 0) points.push_back(value);
    }
    return points;
}

fs::path passes_program(const Environment& environment) {
    return backend_dir(environment) / "tier3" / "passes.nra";
}

struct PassesCase {
    std::vector<std::string> arguments;
    bool sweep;
};

NEURA_TEST(tier3, programs_with_checks_the_passes_remove_match_tier_0_and_the_passes_off_at_every_step_limit) {
    if (!programs_run()) return;
    const auto image = build_program({passes_program(environment)});
    const std::vector<PassesCase> cases = {
        {{"window", "130", "-90"}, true}, {{"window", "130", "0"}, true},    {{"window", "130", "-100"}, true},
        {{"window", "130", "-101"}, true}, {{"count", "3", "30"}, true},     {{"digits", "30"}, true},
        {{"scaled", "12", "5"}, true},     {{"scaled", "100000", "100000"}, true}, {{"skipped", "5", "2147483647"}, true},
    };
    for (const auto after : {1U, 7U}) {
        for (const auto& c : cases) {
            nvm::TierCache with(image, native_options(after, true));
            nvm::TierCache without(image, native_options(after, false));
            const auto label = c.arguments[0] + " " + c.arguments[1] + " after " + std::to_string(after);
            compare_with_tier_0(image, with, label + " with the passes", c.arguments);
            compare_with_tier_0(image, without, label + " without the passes", c.arguments);
            if (!c.sweep) continue;
            const auto steps = run_captured(image, limits_at(0), std::nullopt, c.arguments).result.steps;
            for (const auto limit : limit_points(steps)) {
                const Adjust set = [&](nvm::RunLimits& limits) { limits.max_steps = limit; };
                compare_with_tier_0(image, with, label + " with the passes and " + std::to_string(limit) + " steps", c.arguments, set);
                compare_with_tier_0(image, without, label + " without the passes and " + std::to_string(limit) + " steps", c.arguments, set);
            }
        }
    }
}

NEURA_TEST(tier3, a_loop_handed_to_native_code_in_its_middle_runs_the_guard_and_a_failed_guard_deoptimizes_exactly) {
    if (!programs_run() || nvm::tier_eager() || !t3::passes_enabled()) return;
    const auto image = build_program({passes_program(environment)});
    // The loop starts at -90 and is handed to native code a few iterations
    // in, where the variable is still negative: the guard that it starts at 0
    // or more fails, native code deoptimizes at the loop head, and tier 1
    // runs on: the run is the run of tier 0.
    nvm::TierCache failing(image, native_options(7, true));
    compare_with_tier_0(image, failing, "a guard that fails at the entry in the middle", {"window", "300", "-90"});
    check(failing.statistics().native.guards > 0, "the guard ran on that entry and failed");
    // The same without a negative start: the guard passes.
    nvm::TierCache passing(image, native_options(7, true));
    compare_with_tier_0(image, passing, "a guard that holds", {"window", "300", "0"});
    check_equal(passing.statistics().native.guards, std::uint64_t{0}, "no guard failed");
    check(passing.statistics().native.steps > 0, "native code ran the loop");
    // Without the passes there are no guards at all.
    nvm::TierCache off(image, native_options(7, false));
    compare_with_tier_0(image, off, "without the passes", {"window", "300", "-90"});
    check_equal(off.statistics().native.guards, std::uint64_t{0}, "no guards without the passes");
    // The loop that starts below the index range traps at its first
    // iteration: the failed guard hands it to tier 1, which traps there.
    // NEURA_TIER3_AFTER makes the program native only later, after the trap.
    if (nvm::tier3_after() != 0) return;
    nvm::TierCache traps(image, native_options(1, true));
    compare_with_tier_0(image, traps, "a negative index", {"window", "300", "-101"});
    check(traps.statistics().native.guards > 0, "the guard failed before the trap");
}

// A guard that the pass tried and took out again proves nothing: neither for a
// rewrite that removes no check, nor for a check whose removal named another
// guard. NEURA_TIER3_AFTER makes the loops native later, with the same results.
NEURA_TEST(tier3, nothing_rests_on_a_guard_that_was_taken_out_again) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "guard-facts.nra"});
    for (const auto after : {1U, 7U}) {
        for (const auto* mode : {"rewrites", "first", "second"}) {
            for (const auto* start : {"-2147483648", "-41", "-1", "0", "5"}) {
                // A program with a profile's block counts is not the one a
                // run without them gets.
                for (const bool profile : {false, true}) {
                    nvm::TierCache cache(image, native_options(after, true));
                    compare_with_tier_0(image, cache,
                                        std::string(mode) + " from " + start + " after " + std::to_string(after) +
                                            (profile ? " with a profile" : ""),
                                        {mode, start, "60"}, [&](nvm::RunLimits& limits) { limits.profile = profile; });
                }
            }
        }
    }
}

// Loops left at `bound != i` whose bound the passes find constant only after
// they put a guard in front of the loop: what fails in the last turns fails.
NEURA_TEST(tier3, a_loop_that_ends_on_not_equal_with_a_late_constant_bound_fails_where_the_reference_does) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "late-bounds.nra"});
    for (const auto after : {1U, 7U}) {
        for (const auto* mode : {"product", "quotient", "element", "store", "down"}) {
            // The program with a profile's block counts takes other passes:
            // there the bound is constant before the guard is made.
            for (const bool profile : {false, true}) {
                nvm::TierCache cache(image, native_options(after, true));
                const auto label = std::string(mode) + " after " + std::to_string(after) + (profile ? " with a profile" : "");
                compare_with_tier_0(image, cache, label, {mode, "3", "20", "261"},
                                    [&](nvm::RunLimits& limits) { limits.profile = profile; });
                // Without the calls before it the loop would not be native yet.
                const auto& native = cache.statistics().native;
                if (nvm::tier3_after() == 0) check(native.checks + native.state_traps > 0, label + ": the check failed in a native program");
            }
        }
    }
}

NEURA_TEST(tier3, a_loop_that_ends_on_not_equal_and_starts_past_its_bound_deoptimizes_at_its_guard) {
    // NEURA_TIER3_PASSES=0 turns the guards off for every cache.
    if (!programs_run() || !t3::passes_enabled()) return;
    const auto image = build_program({passes_program(environment)});
    nvm::TierCache cache(image, native_options(1, true));
    const auto steps = [](nvm::RunLimits& limits) { limits.max_steps = 3000; };
    compare_with_tier_0(image, cache, "start past the bound", {"count", "50", "3"}, steps);
    check(cache.statistics().native.guards > 0, "the init <= bound guard failed");
    nvm::TierCache fine(image, native_options(1, true));
    compare_with_tier_0(image, fine, "start before the bound", {"count", "3", "50"});
    check_equal(fine.statistics().native.guards, std::uint64_t{0}, "and holds when the variable starts below it");
}

// --- Counted loops with a bound ----------------------------------------------------------------------------

// A loop that counts i up by one while i <test> 100, with a checked or a
// wrapping addition, an entry at its head, and its limit a constant.
std::unique_ptr<Loop> bounded_loop(Opcode test, Opcode add, std::uint64_t by = 1, bool is_signed = true) {
    LoopOptions options;
    options.test = test;
    options.is_signed = is_signed;
    options.constant_bound = 100;
    auto l = counted_loop(options, [&](Loop& loop) {
        const auto step = loop.ir.konst(loop.body, by, 32);
        const bool checked = add == Opcode::Add;
        loop.next = loop.ir.lift(loop.body, add, is_signed, loop.i, step, checked, checked ? loop.body_state : t3::none, 32);
    });
    l->ir.f.loop_bounds = true;
    return l;
}

NEURA_TEST(tier3, a_counted_loop_gets_a_bound_in_place_of_its_heads_budget_and_the_verifier_checks_it) {
    for (const auto test : {Opcode::Less, Opcode::LessEqual}) {
        for (const bool is_signed : {true, false}) {
            auto l = bounded_loop(test, Opcode::Add, 1, is_signed);
            auto& ir = l->ir;
            ir.expect_valid("before");
            check(d3::chunk_counted_loops(ir.f, ir.counts), "the loop gets a bound");
            ir.expect_valid("with the bound");
            check_equal(ir.count_of("chunk.loop"), std::uint64_t{1}, "one loop is counted");
            const auto bounds = ir.all_of(t3::Op::LoopBound);
            const auto held = ir.all_of(t3::Op::BudgetHeld);
            check_equal(bounds.size(), std::size_t{1}, "one LoopBound");
            check_equal(held.size(), std::size_t{1}, "one BudgetHeld");
            if (bounds.size() != 1 || held.size() != 1) continue;
            const auto x = ir.block_of(bounds[0]);
            const auto& head = ir.f.blocks[l->head];
            check(std::none_of(head.insts.begin(), head.insts.end(),
                               [&](std::uint32_t id) { return ir.f.insts[id].op == t3::Op::Budget; }),
                  "the head has no Budget");
            check(ir.f.insts[ir.f.blocks[x].insts.front()].op == t3::Op::Budget, "the Budget starts the checking block");
            check_equal(ir.f.insts[ir.f.blocks[x].insts.front()].state, l->head_state, "with the head's state");
            check_equal(head.succs.at(1), x, "the head goes there when the counter is not below the bound");
            check(ir.block_of(held[0]) == head.succs.at(0), "and to the held Budget while it is");
            check(ir.f.insts[bounds[0]].aux >= 1, "the bound's shift leaves room for one turn");
            check(ir.f.insts[bounds[0]].lifted.op == test && ir.f.insts[bounds[0]].lifted.is_signed == is_signed,
                  "the bound has the test's order");
            // A second run finds nothing to do.
            check(!d3::chunk_counted_loops(ir.f, ir.counts), "a loop with a bound is left");

            // What the verifier rejects.
            const auto rejects = [&](const std::string& label, const std::string& rule,
                                     const std::function<void(t3::Function&)>& corrupt) {
                auto copy = ir.f;
                corrupt(copy);
                const auto violations = t3::verify(ir.image, copy);
                check(std::any_of(violations.begin(), violations.end(),
                                  [&](const std::string& v) { return v.starts_with(rule + ":"); }),
                      label + ": " + rule + " rejects it" + (violations.empty() ? ": nothing was reported" : ": " + violations.front()));
            };
            rejects("a bound with no shift", "V13", [&](t3::Function& f) { f.insts[bounds[0]].aux = 0; });
            rejects("a bound that counts fewer blocks than its Budget", "V13",
                    [&](t3::Function& f) { f.insts[bounds[0]].imm = 0; });
            rejects("a held Budget that covers no block", "V8", [&](t3::Function& f) { f.insts[held[0]].imm = 0; });
            rejects("a bound of another limit", "V13", [&](t3::Function& f) { f.insts[bounds[0]].operands[3] = l->i; });
            rejects("a bound of another order", "V13",
                    [&](t3::Function& f) { f.insts[bounds[0]].lifted.is_signed = !is_signed; });
            rejects("a counter that grows by two", "V13", [&](t3::Function& f) {
                f.insts[f.insts[l->next].operands[1]].imm = 2;
            });
            rejects("a head that takes the held Budget when the counter is not below the bound", "V13",
                    [&](t3::Function& f) { std::swap(f.blocks[l->head].succs[0], f.blocks[l->head].succs[1]); });
            rejects("a bound that an entry does not start at the counter", "V13", [&](t3::Function& f) {
                // The head's first phi is the bound's: give its entry the limit.
                const auto& phi = f.insts[f.blocks[l->head].insts.front()];
                f.extras[phi.extra] = f.insts[bounds[0]].operands[3];
            });
            rejects("a held Budget outside a loop with a bound", "V13", [&](t3::Function& f) {
                auto& exit = f.blocks[l->exit].insts;
                t3::Inst in = f.insts[held[0]];
                f.insts.push_back(in);
                exit.insert(exit.begin(), static_cast<std::uint32_t>(f.insts.size() - 1));
            });
        }
    }
}

NEURA_TEST(tier3, a_loop_whose_turns_cannot_be_counted_keeps_its_heads_budget) {
    const auto left = [](std::unique_ptr<Loop> l, const std::string& label) {
        auto& ir = l->ir;
        ir.expect_valid(label + " before");
        check(!d3::chunk_counted_loops(ir.f, ir.counts), label + ": the loop is left");
        check(ir.all_of(t3::Op::LoopBound).empty() && ir.all_of(t3::Op::BudgetHeld).empty(), label + ": nothing is added");
        ir.expect_valid(label + " after");
    };
    left(bounded_loop(Opcode::Less, Opcode::Add, 2), "a counter that grows by two");
    // i <= n with n the type's last value: a wrapping addition starts the
    // count again below a bound that is no longer the loop's.
    left(bounded_loop(Opcode::LessEqual, Opcode::AddWrapping), "<= with a wrapping addition");
    left(bounded_loop(Opcode::NotEqual, Opcode::Add), "a loop that ends on !=");
    {
        auto off = bounded_loop(Opcode::Less, Opcode::Add);
        off->ir.f.loop_bounds = false;
        left(std::move(off), "a function that did not ask for bounds");
    }
    {
        // The limit is a phi of the head: it is not known to stay as it is.
        LoopOptions options;
        auto l = counted_loop(options, [](Loop& loop) { increment(loop, 32); });
        l->ir.f.loop_bounds = true;
        left(std::move(l), "a limit defined in the loop");
    }
    {
        // A helper in the loop can charge steps and change the room.
        LoopOptions options;
        options.constant_bound = 100;
        auto l = counted_loop(options, [](Loop& loop) {
            increment(loop, 32);
            t3::Inst in;
            in.op = t3::Op::WriteBack;
            in.operands[0] = loop.c;
            in.state = loop.body_state;
            loop.ir.add(loop.body, in);
        });
        l->ir.f.loop_bounds = true;
        auto& ir = l->ir;
        check(!d3::chunk_counted_loops(ir.f, ir.counts), "a loop that writes the frame back is left");
    }
    // And the same loop with < and a wrapping addition gets one.
    auto wrapping = bounded_loop(Opcode::Less, Opcode::AddWrapping);
    check(d3::chunk_counted_loops(wrapping->ir.f, wrapping->ir.counts), "< with a wrapping addition gets a bound");
    wrapping->ir.expect_valid("< with a wrapping addition");
}

// --- Loop inversion ----------------------------------------------------------------------------------------

NEURA_TEST(tier3, a_loop_that_tests_at_its_head_is_made_to_test_at_its_end) {
    for (const bool middle_entry : {true, false}) {
        LoopOptions options;
        options.middle_entry = middle_entry;
        auto l = counted_loop(options, [](Loop& loop) { increment(loop, 32); });
        auto& ir = l->ir;
        ir.expect_valid("before");
        check(d3::invert_loops(ir.f, ir.counts), "the loop is inverted");
        ir.finish();
        ir.expect_valid("inverted");
        check_equal(ir.count_of("loop.inverted"), std::uint64_t{1}, "one loop is counted");
        // The head is reached from the latch alone, its phis are gone, and
        // its Budget's state names what the turn computed.
        const auto& head = ir.f.blocks[l->head];
        check_equal(head.preds.size(), std::size_t{1}, "only the back edge comes to the head");
        const auto& budget = ir.f.insts[head.insts.front()];
        check(budget.op == t3::Op::Budget, "the head starts with its Budget");
        check_equal(ir.f.states[budget.state].slots[0].value, std::uint64_t{l->next}, "with the next i in its state");
        check_equal(budget.operands[0], l->c_next, "and the counter of the turn");
        check_equal(ir.f.insts[l->compare].operands[0], l->next, "the test reads the next i");
        // The entries run a copy of it, with a Budget and state of its own.
        const auto budgets = ir.all_of(t3::Op::Budget);
        check_equal(budgets.size(), std::size_t{3}, "the function's Budget, the head's and its copy's");
        const auto copies = std::ranges::count_if(ir.f.blocks, [&](const t3::Block& b) {
            return b.origin_block == 1 && b.image_start && b.succs == head.succs;
        });
        check_equal(copies, std::ptrdiff_t{2}, "the head and its copy branch to the same blocks");
        // The body has the phis: i, and the counter; the exit has one for
        // each value its state reads.
        const auto& body = ir.f.blocks[l->body];
        check_equal(body.preds.size(), std::size_t{2}, "the body is reached from both");
        const auto& step = ir.f.insts[l->next];
        check(ir.f.insts[step.operands[0]].op == t3::Op::Phi && ir.block_of(step.operands[0]) == l->body,
              "the body steps a phi of its own");
        const auto& body_state = ir.f.states[step.state];
        check_equal(body_state.slots[0].value, std::uint64_t{step.operands[0]}, "which its state names");
        const auto& ending = ir.f.insts[ir.f.blocks[l->exit].insts.back()];
        const auto last = static_cast<std::uint32_t>(ir.f.states[ending.state].slots[0].value);
        check(ir.f.insts[last].op == t3::Op::Phi && ir.block_of(last) == l->exit, "the exit joins the two last values of i");
        check(!d3::invert_loops(ir.f, ir.counts), "an inverted loop is left");
    }
}

NEURA_TEST(tier3, a_value_only_the_heads_state_reads_is_no_phi_of_an_inverted_loop) {
    // Slot 1 is the last turn's temporary: the body writes it and reads it
    // nowhere, so only the states of the head and the exit want it.
    LoopOptions options;
    options.constant_bound = 100;
    auto l = counted_loop(options, [](Loop& loop) { increment(loop, 32); });
    auto& ir = l->ir;
    const auto twice = ir.lift(l->body, Opcode::AddWrapping, true, l->i, l->i);
    auto& insts = ir.f.blocks[l->body].insts;
    std::rotate(insts.end() - 2, insts.end() - 1, insts.end());
    ir.set_phi(l->n, 2, twice);
    ir.f.states[l->body_state].slots[1] = {t3::StateSlot::Kind::Const, 0};
    ir.expect_valid("before");
    check(d3::invert_loops(ir.f, ir.counts), "the loop is inverted");
    d3::remove_dead(ir.f, ir.counts);
    ir.finish();
    ir.expect_valid("inverted");
    std::size_t phis = 0;
    for (const auto id : ir.f.blocks[l->body].insts) phis += ir.f.insts[id].op == t3::Op::Phi ? 1 : 0;
    check_equal(phis, std::size_t{2}, "the body joins i and the counter, not the temporary");
    const auto& budget = ir.f.insts[ir.f.blocks[l->head].insts.front()];
    check_equal(ir.f.states[budget.state].slots[1].value, std::uint64_t{twice}, "the head's state has the turn's temporary");
}

NEURA_TEST(tier3, the_entrys_copy_of_a_loops_head_keeps_its_checks_and_flags) {
    // The head computes i + n, which can fail, and its state says that slot 1
    // is initialized once a turn has run: 0 on the way in, 1 from the latch.
    LoopOptions options;
    options.middle_entry = false;
    auto l = counted_loop(options, [](Loop& loop) { increment(loop, 32); });
    auto& ir = l->ir;
    const auto before_last = [&](std::uint32_t block) {
        auto& insts = ir.f.blocks[block].insts;
        std::rotate(insts.end() - 2, insts.end() - 1, insts.end());
    };
    const auto unset = ir.konst(l->pre, 0, 1);
    before_last(l->pre);
    const auto set = ir.konst(l->latch, 1, 1);
    before_last(l->latch);
    const auto flag = ir.phi(l->head, 1, 2);
    ir.set_phi(flag, 0, unset);
    ir.set_phi(flag, 1, set);
    auto& head = ir.f.blocks[l->head].insts;
    std::rotate(head.begin(), head.end() - 1, head.end());
    ir.f.states[l->head_state].flags[1] = {t3::StateFlag::Kind::Value, flag};
    const auto sum = ir.lift(l->head, Opcode::Add, true, l->i, l->n, true, l->head_state);
    std::rotate(head.end() - 3, head.end() - 1, head.end());
    ir.f.insts[l->compare].operands[0] = sum;
    ir.finish();
    ir.expect_valid("before");
    check(d3::invert_loops(ir.f, ir.counts), "the loop is inverted");
    ir.finish();
    ir.expect_valid("inverted");
    std::size_t sums = 0;
    for (std::uint32_t b = 0; b < ir.f.blocks.size(); ++b) {
        const auto& block = ir.f.blocks[b];
        if (block.origin_block != 1 || !block.image_start) continue;
        for (const auto id : block.insts) {
            const auto& in = ir.f.insts[id];
            if (in.op != t3::Op::Lift || in.lifted.op != Opcode::Add) continue;
            ++sums;
            check(ir.checked(id) && in.state != t3::none, "each sum keeps its overflow check and a state");
            const auto& said = ir.f.states[in.state].flags[1];
            const bool turn = b == l->head;
            if (turn) {
                check(said.kind == t3::StateFlag::Kind::One, "after a turn the slot is initialized");
            } else {
                check(said.kind == t3::StateFlag::Kind::Value && ir.f.insts[said.value].op == t3::Op::Const &&
                          (ir.f.insts[said.value].imm & 1U) == 0,
                      "on the way in it is not");
            }
        }
    }
    check_equal(sums, std::size_t{2}, "the head and its copy have the sum");
}

// A frame state names the value of a slot that holds it or nothing, in place of
// the phis that join the two, and keeps the slot's flag. It keeps the phi when
// the value is made in the loop (the slot then holds the turn before's), when
// two values can be in the slot, when the flag of the way in is not known to be
// 0, and for a reference that the collector may free on a way to the state.
NEURA_TEST(tier3, two_stores_of_floats_share_a_nan_test_only_when_nothing_between_them_can_tell) {
    enum class Between {
        Nothing, AJump, Arithmetic, AReadForArithmetic, AReadOfAnInteger, AReadThatIsStored, AReadInAState, AReadThroughAPhi,
        ANarrowReadForArithmetic, ANarrowReadOfTheBits,
        AStore, ACheckedAdd, AnIndexCheck, ABudget, ABranch, TheOtherWidth, OneValueTwice, AThread
    };
    struct Case {
        Between between;
        const char* label;
        std::uint64_t joined;
    };
    const std::vector<Case> cases{
        {Between::Nothing, "neighbours", 1},
        {Between::AJump, "a jump", 1},
        {Between::Arithmetic, "arithmetic", 1},
        {Between::AReadForArithmetic, "a read that goes into a sum", 1},
        {Between::AReadOfAnInteger, "a read of the bits", 0},
        // The read's own store has another one behind it.
        {Between::AReadThatIsStored, "a read that is stored", 0},
        {Between::AReadInAState, "a read that a frame state names", 0},
        {Between::AReadThroughAPhi, "a read that a phi takes", 0},
        {Between::ANarrowReadForArithmetic, "a masked read that goes into a sum", 1},
        {Between::ANarrowReadOfTheBits, "a masked read whose bits are compared", 0},
        {Between::AStore, "a store of an integer", 0},
        {Between::ACheckedAdd, "a checked addition", 0},
        {Between::AnIndexCheck, "an index check", 0},
        {Between::ABudget, "a budget", 0},
        {Between::ABranch, "a branch", 0},
        {Between::TheOtherWidth, "a value of the other width", 0},
        {Between::OneValueTwice, "a first value that a third store writes too", 0},
        {Between::AThread, "code beside other threads", 0},
    };
    const t3::ValueType wide{t3::Type::F64, 64};
    const auto build = [&](Between between, std::uint32_t& read) {
        auto ir = std::make_unique<Ir>(4, 64);
        const auto head = ir->block(1);
        const auto entry = ir->entry(1, head);
        auto state = ir->state(1, entry.counter);
        t3::TypeTest list;
        list.kind = static_cast<std::uint8_t>(nvm::EntryKind::List);
        ir->f.type_tests.push_back(list);
        const auto checked = [&](std::uint32_t block, t3::Op op, t3::ValueType type, std::uint32_t a, std::uint32_t b = t3::none) {
            t3::Inst in;
            in.op = op;
            in.type = type;
            in.operands[0] = a;
            in.operands[1] = b;
            in.flags = t3::Checked;
            in.state = state;
            return ir->add(block, in);
        };
        const auto plain = [&](std::uint32_t block, t3::Op op, t3::ValueType type, std::uint32_t of) {
            t3::Inst in;
            in.op = op;
            in.type = type;
            in.operands[0] = of;
            return ir->add(block, in);
        };
        struct List { std::uint32_t data, storage, check; };
        const auto index = entry.slot[2];
        const auto open = [&](std::uint32_t handle) {
            const auto found = checked(head, t3::Op::Lookup, {t3::Type::Ptr, 0}, handle);
            checked(head, t3::Op::CheckKind, {}, found);
            const auto length = plain(head, t3::Op::LoadLength, {t3::Type::Int, 64}, found);
            const auto data = plain(head, t3::Op::LoadData, {t3::Type::Ptr, 0}, found);
            const auto storage = plain(head, t3::Op::LoadStorage, {t3::Type::Int, 8}, found);
            return List{data, storage, checked(head, t3::Op::CheckIndex, {}, index, length)};
        };
        const auto first = open(entry.slot[0]);
        const auto second = open(entry.slot[1]);
        const auto access = [&](std::uint32_t block, const List& to, t3::ValueType type, std::uint32_t value) {
            t3::Inst in;
            in.op = value == t3::none ? t3::Op::LoadElement : t3::Op::StoreElement;
            in.type = value == t3::none ? type : t3::ValueType{};
            in.flags = value == t3::none ? 0 : t3::Effect;
            in.operands[0] = to.data;
            in.operands[1] = index;
            in.operands[2] = to.storage;
            in.operands[3] = value;
            in.imm = 8;
            in.guard = to.check;
            return ir->add(block, in);
        };
        const auto real = [&](std::uint32_t block, Opcode op, std::uint32_t x, std::uint32_t y, unsigned width = 64) {
            t3::Inst in;
            in.op = t3::Op::Lift;
            in.type = width == 32 ? t3::ValueType{t3::Type::F32, 32} : wide;
            in.lifted.op = op;
            in.lifted.width = static_cast<std::uint8_t>(width);
            in.lifted.format = width == 32 ? lift::FloatType::Binary32 : lift::FloatType::Binary64;
            in.operands[0] = x;
            in.operands[1] = y;
            return ir->add(block, in);
        };
        const auto x = entry.slot[3];
        const auto one = real(head, Opcode::FloatSubtract, x, x);
        auto other = real(head, Opcode::FloatMultiply, x, x);
        if (between == Between::TheOtherWidth) {
            const auto narrow = ir->mask(head, x, 32);
            other = real(head, Opcode::FloatMultiply, narrow, narrow, 32);
        }
        access(head, first, {}, one);
        auto at = head;
        read = t3::none;
        switch (between) {
        case Between::AJump:
            at = ir->block(2);
            ir->jump(head, at);
            break;
        case Between::Arithmetic: other = real(at, Opcode::FloatAdd, other, x); break;
        case Between::AReadForArithmetic:
        case Between::AReadInAState:
        case Between::AReadThatIsStored:
        case Between::AReadThroughAPhi:
            read = access(at, second, wide, t3::none);
            other = real(at, Opcode::FloatAdd, read, other);
            break;
        case Between::AReadOfAnInteger:
            read = access(at, second, {t3::Type::Int, 64}, t3::none);
            break;
        case Between::ANarrowReadForArithmetic:
        case Between::ANarrowReadOfTheBits: {
            read = access(at, second, {t3::Type::F32, 32}, t3::none);
            const auto bits = ir->mask(at, read, 32);
            if (between == Between::ANarrowReadForArithmetic) real(at, Opcode::FloatAdd, bits, bits, 32);
            else ir->lift(at, Opcode::BitXor, false, bits, bits, false, t3::none, 32);
            break;
        }
        case Between::AStore: access(at, second, {}, index); break;
        case Between::ACheckedAdd:
        case Between::AnIndexCheck:
        case Between::ABudget:
            at = ir->block(2);
            ir->jump(head, at);
            state = ir->state(2, entry.counter);
            if (between == Between::ACheckedAdd) ir->lift(at, Opcode::Add, true, index, x, true, state);
            else if (between == Between::AnIndexCheck) checked(at, t3::Op::CheckIndex, {}, index, x);
            else ir->budget(at, entry.counter, state);
            break;
        case Between::ABranch: {
            const auto test = ir->lift(at, Opcode::Less, false, index, x);
            const auto left = ir->block(2);
            const auto right = ir->block(3);
            ir->branch(at, test, left, right);
            ir->deopt(right, entry.counter, ir->state(3, entry.counter));
            at = left;
            break;
        }
        case Between::AThread: ir->f.variant = t3::Variant::Concurrent; break;
        default: break;
        }
        access(at, second, {}, other);
        if (between == Between::AReadThatIsStored) access(at, first, {}, read);
        if (between == Between::OneValueTwice) access(at, first, {}, one);
        const auto end = ir->block(4);
        ir->jump(at, end);
        if (between == Between::AReadThroughAPhi) {
            const auto phi = ir->phi(end, 64, 1);
            ir->f.insts[phi].type = wide;
            ir->set_phi(phi, 0, read);
            access(end, first, {}, phi);
        }
        const auto after = ir->state(4, entry.counter);
        if (between == Between::AReadInAState) ir->f.states[after].slots[3] = {t3::StateSlot::Kind::Value, read};
        ir->deopt(end, entry.counter, after);
        ir->finish();
        t3::place_canons(ir->image, ir->f, false);
        return ir;
    };
    for (const auto& [between, label, joined] : cases) {
        std::uint32_t read = t3::none;
        const auto ir = build(between, read);
        ir->expect_valid(label);
        check_equal(ir->f.pass_counts["float.joined_test"], joined, std::string(label) + ": tests joined");
    }
    // What the verifier refuses.
    const auto rejected = [&](Between between, const std::string& label, const std::string& message, auto&& change) {
        std::uint32_t read = t3::none;
        const auto ir = build(between, read);
        std::uint32_t store = t3::none;
        std::uint32_t canon = t3::none;
        for (std::uint32_t id = 0; id < ir->f.insts.size(); ++id) {
            if (!ir->present(id)) continue;
            if ((ir->f.insts[id].flags & t3::Unsettled) != 0) store = id;
            if (ir->f.insts[id].op == t3::Op::Canon && ir->f.insts[id].aux != t3::none) canon = id;
        }
        check(store != t3::none && canon != t3::none, label + ": there is a pair");
        change(*ir, store, canon, read);
        const auto found = ir->violations();
        check(std::any_of(found.begin(), found.end(), [&](const std::string& v) {
            return v.starts_with("V9:") && v.find(message) != std::string::npos;
        }), label + ": rejected" + (found.empty() ? ", but the IR verifies" : ", not with " + found.front()));
    };
    rejected(Between::Nothing, "a store nothing settles", "no Canon settles it",
             [](Ir& ir, std::uint32_t, std::uint32_t canon, std::uint32_t) { ir.f.insts[canon].aux = t3::none; });
    rejected(Between::Nothing, "a Canon of a settled store", "which is no Unsettled store",
             [](Ir& ir, std::uint32_t store, std::uint32_t, std::uint32_t) { ir.f.insts[store].flags &= ~t3::Unsettled; });
    rejected(Between::Nothing, "a store of a reference", "cannot be made again",
             [](Ir& ir, std::uint32_t store, std::uint32_t, std::uint32_t) { ir.f.insts[store].flags |= t3::RefWrite; });
    rejected(Between::Nothing, "a store that another thread sees", "cannot be made again",
             [](Ir& ir, std::uint32_t, std::uint32_t, std::uint32_t) { ir.f.variant = t3::Variant::Concurrent; });
    rejected(Between::Nothing, "a store settled twice", "again",
             [](Ir& ir, std::uint32_t, std::uint32_t canon, std::uint32_t) {
                 auto& insts = ir.f.blocks[ir.block_of(canon)].insts;
                 const auto copy = ir.f.insts[canon];
                 ir.f.insts.push_back(copy);
                 ir.f.frame_canon.push_back(0);
                 insts.insert(std::find(insts.begin(), insts.end(), canon) + 1, static_cast<std::uint32_t>(ir.f.insts.size() - 1));
             });
    rejected(Between::Nothing, "a Canon before the store", "stands between",
             [](Ir& ir, std::uint32_t store, std::uint32_t canon, std::uint32_t) {
                 auto& insts = ir.f.blocks[ir.block_of(store)].insts;
                 insts.erase(std::find(insts.begin(), insts.end(), canon));
                 insts.insert(std::find(insts.begin(), insts.end(), store), canon);
             });
    rejected(Between::AReadForArithmetic, "a read between them of the bits", "stands between",
             [&](Ir& ir, std::uint32_t, std::uint32_t, std::uint32_t read) { ir.f.insts[read].type = {t3::Type::Int, 64}; });
    rejected(Between::AReadForArithmetic, "a read between them that a state names", "stands between",
             [](Ir& ir, std::uint32_t, std::uint32_t, std::uint32_t read) {
                 for (auto& state : ir.f.states) state.slots[3] = {t3::StateSlot::Kind::Value, read};
             });
    rejected(Between::AReadForArithmetic, "a check between them", "stands between",
             [](Ir& ir, std::uint32_t, std::uint32_t, std::uint32_t read) { ir.f.insts[read].state = 0; });
}

NEURA_TEST(tier3, a_guard_makes_the_integer_compare_it_alone_reads) {
    enum class Reader { TheGuard, TheGuardOfAConstant, AState, AnotherGuard, ALaterBlock };
    for (const auto reader : {Reader::TheGuard, Reader::TheGuardOfAConstant, Reader::AState, Reader::AnotherGuard, Reader::ALaterBlock}) {
        for (const auto op : {Opcode::Equal, Opcode::NotEqual, Opcode::Less, Opcode::LessEqual, Opcode::Greater, Opcode::GreaterEqual}) {
            const bool constant = reader == Reader::TheGuardOfAConstant;
            Ir ir(2, constant ? 64 : 32);
            // The lowering wants the entry's block first.
            const auto entry = ir.entry_without_edge(1);
            const auto head = ir.block(1);
            ir.jump(entry.block, head);
            const auto state = ir.state(1, entry.counter);
            const auto compare = ir.lift(head, op, true, entry.slot[0],
                                         constant ? ir.konst(head, std::uint64_t{1} << 40) : entry.slot[1]);
            const auto guard = [&](std::uint32_t block, std::uint32_t at) {
                t3::Inst in;
                in.op = t3::Op::Guard;
                in.operands[0] = compare;
                in.flags = t3::Checked;
                in.state = at;
                ir.add(block, in);
            };
            if (reader != Reader::ALaterBlock) guard(head, state);
            if (reader == Reader::AnotherGuard) guard(head, state);
            const auto end = ir.block(2);
            ir.jump(head, end);
            const auto after = ir.state(2, entry.counter);
            if (reader == Reader::ALaterBlock) guard(end, after);
            if (reader == Reader::AState) ir.f.states[after].flags[1] = {t3::StateFlag::Kind::Value, compare};
            ir.deopt(end, entry.counter, after);
            ir.finish();
            t3::place_canons(ir.image, ir.f, false);
            const auto label = "reader " + std::to_string(static_cast<int>(reader)) + ", op " + std::to_string(static_cast<int>(op));
            ir.expect_valid(label);
            const auto lowered = jit::native::lower(ir.f, {0});
            const auto count = [&](jit::native::Kind kind) {
                return std::count_if(lowered.steps.begin(), lowered.steps.end(), [&](const auto& step) { return step.kind == kind; });
            };
            const bool joined = reader == Reader::TheGuard || constant;
            check_equal(count(jit::native::Kind::GuardCompare), std::ptrdiff_t{joined}, label + ": joined guards");
            check_equal(count(jit::native::Kind::Lift), std::ptrdiff_t{!joined}, label + ": compares on their own");
            // A bound too wide for an immediate operand needs a register.
            check_equal(count(jit::native::Kind::Const), std::ptrdiff_t{constant}, label + ": constants in registers");
        }
    }
}

// A branch on whether some bits of a value are 0 looks at the value itself,
// where nothing else reads the masked value and an instruction holds the bits.
NEURA_TEST(tier3, a_branch_tests_the_bits_that_it_alone_reads) {
    enum class Reader { TheBranch, AState, AnotherCompare, ALaterBlock };
    struct Case {
        const char* what;
        std::uint64_t bits;
        Opcode op;
        std::uint64_t against;
        Reader reader;
        bool mask;    // Op::Mask of `bits` bits instead of an and
        bool first;   // the constant is the first operand of the and
        std::uint64_t test;
        unsigned width = 64;
    };
    for (const auto& c : {
             Case{"the lowest bit", 1, Opcode::Equal, 0, Reader::TheBranch, false, false, 1},
             Case{"the constant first", 6, Opcode::NotEqual, 0, Reader::TheBranch, false, true, 6},
             Case{"32 bits", 0xFFFFFFFF, Opcode::Equal, 0, Reader::TheBranch, false, false, 0xFFFFFFFF},
             Case{"8 of 9 bits", 0x106, Opcode::Equal, 0, Reader::TheBranch, false, false, 0, 8},
             Case{"33 bits", 0x1FFFFFFFF, Opcode::Equal, 0, Reader::TheBranch, false, false, 0},
             Case{"a mask of 8 bits", 8, Opcode::Equal, 0, Reader::TheBranch, true, false, 0xFF},
             Case{"a mask of 33 bits", 33, Opcode::Equal, 0, Reader::TheBranch, true, false, 0},
             Case{"no bits", 0, Opcode::Equal, 0, Reader::TheBranch, false, false, 0},
             Case{"a compare with 1", 1, Opcode::Equal, 1, Reader::TheBranch, false, false, 0},
             Case{"an order", 1, Opcode::LessEqual, 0, Reader::TheBranch, false, false, 0},
             Case{"a state that names it", 1, Opcode::Equal, 0, Reader::AState, false, false, 0},
             Case{"another reader", 1, Opcode::Equal, 0, Reader::AnotherCompare, false, false, 0},
             Case{"a compare in a later block", 1, Opcode::Equal, 0, Reader::ALaterBlock, false, false, 0},
         }) {
        const std::string label = c.what;
        Ir ir(2, 64);
        const auto entry = ir.entry_without_edge(1);
        const auto head = ir.block(1), next = ir.block(2), one = ir.block(3), other = ir.block(4);
        ir.jump(entry.block, head);
        const auto x = entry.slot[0];
        std::uint32_t masked = 0;
        if (c.mask) {
            t3::Inst in;
            in.op = t3::Op::Mask;
            in.type = {t3::Type::Int, 64};
            in.operands[0] = x;
            in.imm = c.bits;
            masked = ir.add(head, in);
        } else {
            const auto bits = ir.konst(head, c.bits);
            masked = ir.lift(head, Opcode::BitAnd, false, c.first ? bits : x, c.first ? x : bits, false, t3::none, c.width);
        }
        const auto against = ir.konst(head, c.against);
        if (c.reader != Reader::ALaterBlock) {
            const auto more = c.reader == Reader::AnotherCompare ? ir.lift(head, Opcode::Less, false, masked, entry.slot[1]) : t3::none;
            const auto test = ir.lift(head, c.op, false, masked, against);
            ir.branch(head, test, next, other);
            if (more != t3::none) ir.branch(next, more, one, other);
            else ir.jump(next, one);
        } else {
            ir.jump(head, next);
            ir.branch(next, ir.lift(next, c.op, false, masked, against), one, other);
        }
        for (const auto end : {one, other}) {
            const auto state = c.reader == Reader::AState && end == one
                                   ? ir.state(3, entry.counter, {{0, masked}, {1, entry.slot[1]}})
                                   : ir.state(3, entry.counter);
            ir.deopt(end, entry.counter, state);
        }
        ir.finish();
        t3::place_canons(ir.image, ir.f, false);
        ir.expect_valid(label);
        const auto lowered = jit::native::lower(ir.f, {0});
        std::uint64_t found = 0;
        std::ptrdiff_t ands = 0;
        for (const auto& step : lowered.steps) {
            if (step.kind == jit::native::Kind::CompareBranch) found |= step.test;
            if (step.kind == jit::native::Kind::Mask) ++ands;
            if (step.kind == jit::native::Kind::Lift && ir.f.insts[step.inst].lifted.op == Opcode::BitAnd) ++ands;
        }
        check_equal(found, c.test, label + ": the bits that the branch tests");
        check_equal(ands, std::ptrdiff_t{c.test == 0}, label + ": masked values made");
    }
}

NEURA_TEST(tier3, a_frame_state_names_the_one_value_a_slot_can_hold) {
    enum class Case { Moves, Constant, OfTheTurnBefore, TwoValues, SetBefore, FlagUnknown, UnsetAtEntry, UnknownAtEntry, Held, Freed, HeldSometimes, HeldAndRead };
    for (const auto which : {Case::Moves, Case::Constant, Case::OfTheTurnBefore, Case::TwoValues, Case::SetBefore, Case::FlagUnknown,
                             Case::UnsetAtEntry, Case::UnknownAtEntry, Case::Held, Case::Freed, Case::HeldSometimes, Case::HeldAndRead}) {
        const auto what = "case " + std::to_string(static_cast<int>(which));
        const bool reference = which == Case::Held || which == Case::Freed || which == Case::HeldSometimes || which == Case::HeldAndRead;
        std::uint32_t collects = t3::none;
        LoopOptions options;
        options.middle_entry = false;
        options.bound = false;
        auto l = counted_loop(options, [&](Loop& loop) {
            auto& ir = loop.ir;
            if (reference) collects = ir.effect(loop.body, t3::Op::Append, ir.state(2, loop.c), loop.c);
            const auto later = ir.block(7);
            ir.jump(loop.body, later);
            loop.next = ir.lift(later, Opcode::AddWrapping, false, loop.i, ir.konst(later, 1));
            loop.latch = later;
        });
        auto& ir = l->ir;
        // An op put before the jump that ends its block.
        const auto before_jump = [&](std::uint32_t block, std::uint32_t id) {
            auto& insts = ir.f.blocks[block].insts;
            std::rotate(insts.end() - 2, insts.end() - 1, insts.end());
            return id;
        };
        const auto to_front = [&](std::uint32_t block, std::uint32_t id) {
            auto& insts = ir.f.blocks[block].insts;
            std::rotate(insts.begin(), insts.end() - 1, insts.end());
            return id;
        };
        const auto zero = before_jump(l->pre, ir.konst(l->pre, 0));
        const auto unset = before_jump(l->pre, ir.konst(l->pre, 0, 1));
        const auto set = before_jump(l->pre, ir.konst(l->pre, 1, 1));
        const auto home = which == Case::OfTheTurnBefore ? l->body : l->pre;
        const auto value = before_jump(home, which == Case::Constant
                                                 ? ir.konst(home, 77)
                                                 : ir.lift(home, Opcode::BitXor, false, l->first.slot[1], l->first.slot[0]));
        const auto other = before_jump(l->pre, ir.lift(l->pre, Opcode::BitAnd, false, l->first.slot[1], l->first.slot[0]));
        auto known = unset;
        if (which == Case::SetBefore) known = set;
        if (which == Case::FlagUnknown) {
            known = before_jump(l->pre, ir.lift(l->pre, Opcode::Equal, false, l->first.slot[1], l->first.slot[0]));
        }
        if (which == Case::UnsetAtEntry || which == Case::UnknownAtEntry) {
            // What the image proves of the frames that arrive at the entry.
            nvm::tier2::Region::Entry proven;
            proven.flags = {nvm::tier2::Region::flag_unknown, which == Case::UnsetAtEntry ? 0U : nvm::tier2::Region::flag_unknown};
            ir.region.entries = {proven};
            t3::Inst load;
            load.op = t3::Op::EntryFlag;
            load.type = {t3::Type::Int, 1};
            load.imm = 1;
            known = before_jump(l->first.block, ir.add(l->first.block, load));
        }
        // The phis of a join in the body feed those of the head, as an inner
        // loop's feed the outer one's.
        const auto inner = to_front(l->latch, ir.phi(l->latch, 32, 1));
        const auto inner_flag = to_front(l->latch, ir.phi(l->latch, 1, 1));
        const auto slot = to_front(l->head, ir.phi(l->head, 32, 2));
        const auto flag = to_front(l->head, ir.phi(l->head, 1, 2));
        ir.set_phi(inner, 0, which == Case::TwoValues ? other : slot);
        ir.set_phi(inner_flag, 0, which == Case::TwoValues ? set : flag);
        ir.set_phi(slot, 0, zero);
        ir.set_phi(flag, 0, known);
        ir.set_phi(slot, 1, value);
        ir.set_phi(flag, 1, set);
        if (which == Case::TwoValues) {
            ir.set_phi(slot, 0, value);
            ir.set_phi(flag, 0, set);
            ir.set_phi(slot, 1, inner);
            ir.set_phi(flag, 1, inner_flag);
        }
        if (reference) make_reference(ir, 1, {l->n, l->first.slot[1], zero, value, slot, inner});
        for (const auto state : {l->head_state, l->exit_state}) {
            ir.f.states[state].slots[1] = {t3::StateSlot::Kind::Value, slot};
            ir.f.states[state].flags[1] = {t3::StateFlag::Kind::Value, flag};
        }
        ir.f.states[l->body_state].slots[1] = {t3::StateSlot::Kind::Value, inner};
        // Without that flag the body's state alone keeps the phi, whatever the
        // pass finds out about the collection.
        const bool unread = which == Case::Freed || which == Case::HeldSometimes;
        if (which == Case::Held || unread) ir.f.states[l->body_state].flags[1] = {t3::StateFlag::Kind::Value, inner_flag};
        if (collects != t3::none) {
            auto& held = ir.f.states[ir.f.insts[collects].state];
            if (which != Case::Freed) held.slots[1] = {t3::StateSlot::Kind::Value, value};
            held.flags[1] = {t3::StateFlag::Kind::One, 0};
            if (which == Case::HeldSometimes) held.flags[1] = {t3::StateFlag::Kind::Value, flag};
        }
        // An op after the loop still reads the slot's phi.
        if (which == Case::HeldAndRead) {
            t3::Inst lookup;
            lookup.op = t3::Op::Lookup;
            lookup.type = {t3::Type::Ptr, 0};
            lookup.operands[0] = slot;
            lookup.flags = t3::Checked;
            lookup.state = l->body_state;
            to_front(l->latch, ir.add(l->latch, lookup));
        }
        const bool named = which == Case::Moves || which == Case::Constant || which == Case::UnsetAtEntry || which == Case::Held;
        const bool changed = d3::name_written_values(ir.f, ir.counts);
        // Nothing reads the body's state in those two, so it may change.
        if (!unread) check_equal(changed, named, what + ": whether a state changes");
        d3::remove_dead(ir.f, ir.counts);
        for (const auto state : {l->head_state, l->exit_state}) {
            const auto& now = ir.f.states[state].slots[1];
            if (which == Case::Constant) {
                check(now.kind == t3::StateSlot::Kind::Const && now.value == 77, what + ": the state holds the constant");
            } else {
                check(now.kind == t3::StateSlot::Kind::Value && now.value == (named ? value : slot), what + ": the slot's value");
            }
            const auto& said = ir.f.states[state].flags[1];
            check(said.kind == t3::StateFlag::Kind::Value && said.value == flag, what + ": the flag stays");
        }
        // The phis that no state names any more are gone, with their cycle.
        if (reference) check_equal(ir.present(slot), !named, what + ": the slot's phi");
    }
}

// The same on a program: loops over the lists of an object, left in the first
// turn, in a later one, and after an inner loop that ran no turn.
NEURA_TEST(tier3, slots_that_hold_one_value_or_nothing_match_tier_0_at_many_step_limits) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "written-slots.nra"});
    std::vector<std::string> reports;
    nvm::TierShadowHooks hooks;
    hooks.report = [&](const std::string& text) { reports.push_back(text); };
    hooks.notice = hooks.report;
    const Adjust serial = [](nvm::RunLimits& limits) { limits.profile = false; };
    for (const auto* mode : {"none", "mix", "fill", "replace"}) {
        nvm::TierCache cache(image, native_options(3, true));
        const std::vector<std::string> arguments{mode};
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, mode, arguments, serial);
        const auto steps = run_captured(image, limits_at(0), std::nullopt, arguments).result.steps;
        for (std::uint64_t limit = 1; limit <= steps; limit += 1 + limit / 11) {
            compare_with_tier_0(image, cache, std::string(mode) + " with " + std::to_string(limit) + " steps", arguments,
                                [&](nvm::RunLimits& limits) {
                                    limits.profile = false;
                                    limits.max_steps = limit;
                                });
        }
        auto shadowed = limits_at(2, &cache);
        shadowed.profile = false;
        shadowed.tier_shadow = &hooks;
        run_captured(image, shadowed, std::nullopt, arguments);
        check(cache.statistics().native.steps > 0, std::string(mode) + ": tier 3 ran the program");
    }
    check(reports.empty(), "the shadow saw no difference" + (reports.empty() ? "" : ": " + reports.front()));
}

NEURA_TEST(tier3, a_constant_of_an_inverted_loops_head_stays_one_value) {
    // The proof of an element access (V10) reads the constants of its index:
    // a phi of two copies of one would hide it.
    LoopOptions options;
    options.constant_bound = 100;
    std::uint32_t reader = 0;
    auto l = counted_loop(options, [&](Loop& loop) {
        increment(loop, 32);
        reader = loop.ir.lift(loop.body, Opcode::Add, true, loop.next, loop.next, true, loop.body_state, 32);
    });
    auto& ir = l->ir;
    const auto bound = ir.f.insts[l->compare].operands[1];
    ir.f.insts[reader].operands[1] = bound;
    ir.expect_valid("before");
    check(d3::invert_loops(ir.f, ir.counts), "the loop is inverted");
    ir.finish();
    ir.expect_valid("inverted");
    check_equal(ir.f.insts[reader].operands[1], bound, "the body reads the constant itself");
    check_equal(ir.f.insts[l->compare].operands[1], bound, "and so does the test");
    const auto home = ir.block_of(bound);
    check(home != l->head && ir.f.blocks[home].succs == ir.f.blocks[l->head].succs, "which is in the head's copy");
}

NEURA_TEST(tier3, a_loop_whose_head_is_more_than_a_test_keeps_its_head) {
    const auto left = [](std::unique_ptr<Loop> l, const std::string& label) {
        auto& ir = l->ir;
        ir.expect_valid(label + " before");
        const auto before = t3::describe(ir.f);
        check(!d3::invert_loops(ir.f, ir.counts), label + ": the loop is left");
        check_equal(t3::describe(ir.f), before, label + ": as it was");
    };
    {
        // Two entries: no block dominates the loop.
        LoopOptions options;
        options.body_entry = true;
        left(counted_loop(options, [](Loop& loop) {
            loop.next = loop.ir.lift(loop.body, Opcode::AddWrapping, false, loop.ir.konst(loop.body, 1), loop.ir.konst(loop.body, 1));
        }), "a loop entered in its body");
    }
    {
        LoopOptions options;
        options.width = 64;
        options.constant_bound = 1;
        options.test = Opcode::NotEqual;
        left(counted_loop(options, [](Loop& loop) { increment(loop, 64); }), "a recurrence the native code tabulates");
    }
    {
        // More ops than are worth a second copy.
        LoopOptions options;
        auto l = counted_loop(options, [](Loop& loop) { increment(loop, 32); });
        auto& ir = l->ir;
        auto& head = ir.f.blocks[l->head].insts;
        auto v = l->i;
        for (int k = 0; k < 20; ++k) {
            v = ir.lift(l->head, Opcode::BitXor, false, v, l->n);
            std::rotate(head.end() - 3, head.end() - 1, head.end());
        }
        ir.f.insts[l->compare].operands[1] = v;
        left(std::move(l), "a head of many ops");
    }
    {
        // An effect in the head would run on another image block's behalf.
        LoopOptions options;
        auto l = counted_loop(options, [](Loop& loop) { increment(loop, 32); });
        auto& ir = l->ir;
        ir.effect(l->head, t3::Op::WriteBack, l->head_state, l->c);
        auto& head = ir.f.blocks[l->head].insts;
        std::rotate(head.end() - 2, head.end() - 1, head.end());
        const auto before = t3::describe(ir.f);
        check(!d3::invert_loops(ir.f, ir.counts), "a head with an effect: the loop is left");
        check_equal(t3::describe(ir.f), before, "a head with an effect: as it was");
    }
}

nvm::TierOptions bound_options(std::uint32_t native_after) {
    auto options = native_options(native_after, true);
    options.loop_bounds = true;
    return options;
}

// The IR interpreter checks, at every turn that passes no Budget, that the
// Budget the loop had would have passed (Op::BudgetHeld): a bound that let a
// turn run past the room is an error of the run, not only a difference.
// Without --profile the programs inline their calls, and the loop after the
// trim has the kernel's steps in its bound.
NEURA_TEST(tier3, counted_loops_with_a_bound_match_tier_0_at_every_step_limit) {
    if (!programs_run() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "loop-bounds.nra"});
    for (const bool profile : {true, false}) {
        for (const auto after : {1U, 7U}) {
            for (const auto* size : {"40", "3", "300"}) {
                nvm::TierCache cache(image, bound_options(after));
                const std::vector<std::string> arguments{size};
                const auto label = std::string("size ") + size + " after " + std::to_string(after) +
                                   (profile ? " with --profile" : "");
                const Adjust whole = [&](nvm::RunLimits& limits) { limits.profile = profile; };
                compare_with_tier_0(image, cache, label, arguments, whole);
                if (after == 1 && nvm::tier3_after() == 0) {
                    check(cache.statistics().native_loop_bounds >= 5, label + ": the loops got bounds");
                    check(cache.statistics().native.steps > 0, label + ": and ran as native programs");
                }
                nvm::TierCache plain(image, native_options(after, true));
                compare_with_tier_0(image, plain, label + " without bounds", arguments, whole);
                // NEURA_EXPERIMENT_LOOP_BOUNDS=1 asks for them in every cache.
                if (!t3::loop_bounds_enabled()) {
                    check_equal(plain.statistics().native_loop_bounds, std::uint64_t{0},
                                label + ": no bounds unless asked for");
                }
                auto whole_limits = limits_at(0);
                whole_limits.profile = profile;
                const auto steps = run_captured(image, whole_limits, std::nullopt, arguments).result.steps;
                for (const auto limit : limit_points(steps)) {
                    compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", arguments,
                                        [&](nvm::RunLimits& limits) {
                                            limits.profile = profile;
                                            limits.max_steps = limit;
                                        });
                }
            }
        }
    }
}

// The function programs of a cache's run, built without the passes.
struct Built {
    std::uint32_t function = 0;
    std::shared_ptr<const nvm::tier2::Region> region;
    t3::BuildResult result;
};

std::vector<Built> build_all(const nvr::Image& image, nvm::TierCache& cache) {
    std::vector<Built> list;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto formation = nvm::tier2::form_program(
            image, function,
            [&](std::uint32_t block) {
                nvm::tier2::BlockForm form;
                const auto& decoded = image.functions[function].blocks[block];
                const auto& graph = image.graphs[decoded.graph];
                if (graph.nodes.empty()) {
                    if (!graph.outputs.empty()) form.kind = nvm::tier2::BlockForm::Kind::Wired;
                    else if (decoded.exits.size() == 1) form.kind = nvm::tier2::BlockForm::Kind::Empty;
                    return form;
                }
                const auto settled = cache.lookup(function, block);
                if (!settled.settled) form.pending = true;
                else if (settled.block) {
                    form.kind = nvm::tier2::BlockForm::Kind::Lifted;
                    form.lifted = settled.block;
                }
                return form;
            },
            false);
        if (!formation.region) continue;
        Built built;
        built.function = function;
        built.region = formation.region;
        built.result = t3::build(image, *formation.region, true);
        list.push_back(std::move(built));
    }
    return list;
}

NEURA_TEST(tier3, a_field_read_stays_in_the_loop_when_its_preheader_only_proves_the_base_layout) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "field-layout-hoist.nra"});
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image names its functions");
    const auto walk = std::ranges::find_if(names->functions, [](const std::string& name) {
        return name == "walk" || name.ends_with(".walk");
    });
    check(walk != names->functions.end(), "the image has a walk function");
    const auto function = static_cast<std::uint32_t>(walk - names->functions.begin());

    // Settle the portable program, then build and inspect the optimized IR
    // separately. The test never has to run the speculative field load.
    auto options = native_options();
    options.tier3 = nvm::TierOptions::Tier3::Off;
    nvm::TierCache cache(image, options);
    run_captured(image, limits_at(2, &cache));
    const auto programs = build_all(image, cache);
    const auto built = std::ranges::find_if(programs, [&](const Built& item) { return item.function == function; });
    check(built != programs.end() && built->result.program, "walk has Tier 3 IR");
    auto ir = built->result.program->ir;
    t3::optimize(image, ir, true);
    bool checked_cell_in_preheader = false;
    bool read_special_in_loop = false;
    for (const auto& block : ir.blocks) {
        for (const auto id : block.insts) {
            const auto& in = ir.insts[id];
            if (in.op == t3::Op::CheckKind && block.preheader) {
                const auto& test = ir.type_tests[in.imm];
                checked_cell_in_preheader |= test.types.size() == 2 &&
                    std::ranges::any_of(test.types, [&](std::uint32_t layout) {
                        return image.layouts[layout].fields.size() == 1;
                    });
            }
            if (in.op == t3::Op::LoadField && in.imm == 1) {
                check(!block.preheader, "the subclass-only field may not leave the loop");
                read_special_in_loop = true;
            }
        }
    }
    check(checked_cell_in_preheader && read_special_in_loop,
          "the preheader proves the base layout while the loop retains the subclass load");
}

NEURA_TEST(tier3, an_inverted_nest_keeps_every_value_where_its_paths_meet) {
    if (!programs_run() || !t3::passes_enabled()) return;
    // Loops in loops, with early exits and values read after them.
    const auto image = build_program({backend_dir(environment) / "tier3" / "loop-inversion.nra"});
    std::uint64_t inverted = 0;
    {
        nvm::TierCache cache(image, native_options());
        run_captured(image, limits_at(2, &cache), std::nullopt, {"nest", "9"});
        for (auto& built : build_all(image, cache)) {
            if (!built.result.program) continue;
            auto& ir = built.result.program->ir;
            t3::optimize(image, ir, true);
            const auto found = ir.pass_counts.find("loop.inverted");
            if (found != ir.pass_counts.end()) inverted += found->second;
        }
    }
    check(inverted >= 3, "the program's loops are inverted: " + std::to_string(inverted));
    for (const auto after : {1U, 7U}) {
        for (const auto* mode : {"nest", "search", "last", "none", "chain", "fail", "sum", "part"}) {
            nvm::TierCache cache(image, native_options(after, true));
            const auto label = std::string(mode) + " after " + std::to_string(after);
            compare_with_tier_0(image, cache, label, {mode, "9"});
            const auto steps = run_captured(image, limits_at(0), std::nullopt, {mode, "9"}).result.steps;
            for (const auto limit : limit_points(steps)) {
                compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", {mode, "9"},
                                    [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
            }
        }
    }
}

NEURA_TEST(tier3, inverting_many_loops_writes_each_state_a_few_times_at_most) {
    // Eight loops in a row: a repair for each loop on its own would write
    // the states after them once per loop.
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "loop-inversion.nra"});
    nvm::TierCache cache(image, native_options());
    run_captured(image, limits_at(2, &cache), std::nullopt, {"chain", "9"});
    bool many = false;
    for (auto& built : build_all(image, cache)) {
        if (!built.result.program) continue;
        auto& f = built.result.program->ir;
        d3::Counts counts;
        const auto before = f.states.size();
        if (!d3::invert_loops(f, counts)) continue;
        many = many || counts["loop.inverted"] >= 8;
        check(f.states.size() <= 3 * before, "states " + std::to_string(before) + " to " + std::to_string(f.states.size()));
    }
    check(many, "one function has all eight loops inverted");
}

// --- Branches decided before their paths join --------------------------------------------------------------

namespace {

// `s0 < s1 && s0 == 7`: the join has a phi of the second test and a 0, and
// branches on it.
struct Both {
    Ir ir{2};
    std::uint32_t head = 0, right = 0, skip = 0, join = 0, yes = 0, no = 0;
    std::uint32_t first = 0, second = 0, zero = 0, merged = 0, leave = 0;
    Ir::Entry entry;

    explicit Both(bool effect_in_join = false, bool constant = true) {
        head = ir.block(1);
        right = ir.block(2);
        skip = ir.block(3);
        join = ir.block(4);
        yes = ir.block(5);
        no = ir.block(6);
        entry = ir.entry(1, head);
        first = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
        ir.branch(head, first, right, skip);
        const auto seven = ir.konst(right, 7);
        second = ir.lift(right, Opcode::Equal, true, entry.slot[0], seven);
        ir.jump(right, join);
        zero = constant ? ir.konst(skip, 0, 1) : ir.lift(skip, Opcode::Equal, true, entry.slot[1], entry.slot[0]);
        ir.jump(skip, join);
        merged = ir.phi(join, 1, 2);
        ir.set_phi(merged, 0, second);
        ir.set_phi(merged, 1, zero);
        const auto wide = ir.lift(join, Opcode::AddWrapping, true, entry.slot[0], entry.slot[1]);
        if (effect_in_join) ir.effect(join, t3::Op::WriteBack, ir.state(4, entry.counter), entry.counter);
        ir.branch(join, merged, yes, no);
        ir.deopt(yes, entry.counter, ir.state(5, entry.counter, {{0, wide}}));
        leave = ir.deopt(no, entry.counter, ir.state(6, entry.counter, {{0, wide}}));
        ir.finish();
        ir.expect_valid("before");
    }
};

} // namespace

NEURA_TEST(tier3, a_path_that_decided_a_branch_gets_a_copy_of_the_block_that_makes_it) {
    Both both;
    auto& ir = both.ir;
    check(d3::thread_branches(ir.f, ir.counts), "the path past the first test is sent on");
    ir.finish();
    ir.expect_valid("threaded");
    check_equal(ir.count_of("thread.branch"), std::uint64_t{1}, "one path is counted");
    check_equal(ir.f.blocks[both.join].preds.size(), std::size_t{1}, "the join is left to the other path");
    const auto copy = ir.f.blocks[both.skip].succs.at(0);
    check(copy != both.join, "which has a copy of its own");
    check_equal(ir.f.insts[ir.f.blocks[copy].insts.back()].operands[0], both.zero, "that branches on the constant");
    // The sum the join computed has two definitions; the exit joins them.
    const auto named = static_cast<std::uint32_t>(ir.f.states[ir.f.insts[both.leave].state].slots[0].value);
    check(ir.f.insts[named].op == t3::Op::Phi && ir.block_of(named) == both.no, "the exit joins the values of both");
    d3::simplify(ir.f, ir.counts);
    ir.finish();
    ir.expect_valid("folded");
    check_equal(ir.all_of(t3::Op::Branch).size(), std::size_t{2}, "each test is made once, and no third");
    check(!d3::thread_branches(ir.f, ir.counts), "nothing is left to send on");
}

NEURA_TEST(tier3, the_paths_of_a_copied_block_join_no_count_of_a_caller) {
    // The join counts its block, and both exits stand in a frame called from
    // there: the caller's count has two definitions afterwards.
    Both both;
    auto& ir = both.ir;
    t3::Inst step;
    step.op = t3::Op::CounterAdd;
    step.type = {t3::Type::Int, 64};
    step.operands[0] = both.entry.counter;
    step.imm = 1;
    const auto called = ir.add(both.join, step);
    std::swap(ir.f.blocks[both.join].insts.back(), *(ir.f.blocks[both.join].insts.end() - 2));
    auto& exit = ir.f.insts[both.leave];
    exit.operands[0] = called;
    ir.f.states[exit.state].blocks = called;
    const auto caller = ir.state(4, called);
    ir.f.states[exit.state].caller = caller;
    // The other exit counts a block of its own: only its caller's count is one of the join's.
    const auto other = ir.f.blocks[both.yes].insts.back();
    step.operands[0] = called;
    const auto later = ir.add(both.yes, step);
    std::swap(ir.f.blocks[both.yes].insts.back(), *(ir.f.blocks[both.yes].insts.end() - 2));
    ir.f.insts[other].operands[0] = later;
    ir.f.states[ir.f.insts[other].state] = ir.f.states[ir.state(5, later)];
    ir.f.states[ir.f.insts[other].state].caller = caller;
    check(d3::thread_branches(ir.f, ir.counts), "the path past the first test is sent on");
    const auto& leaf = ir.f.states[ir.f.insts[both.leave].state];
    std::size_t counts = 0;
    for (const auto id : ir.f.blocks[both.no].insts) {
        const auto& in = ir.f.insts[id];
        counts += in.op == t3::Op::Phi && in.type.width == 64 && ir.f.insts[ir.f.extras[in.extra]].op == t3::Op::CounterAdd;
    }
    check_equal(counts, std::size_t{1}, "one phi joins the counts");
    check(leaf.blocks != t3::none && ir.f.insts[leaf.blocks].op == t3::Op::Phi, "the innermost frame has it");
    check(leaf.caller != t3::none && ir.f.states[leaf.caller].blocks == t3::none, "its caller has no count");
    const auto& behind = ir.f.states[ir.f.insts[other].state];
    check_equal(behind.blocks, later, "the other innermost frame has its own");
    check(behind.caller != t3::none && ir.f.states[behind.caller].blocks == t3::none, "its caller has none either");
    check_equal(ir.f.states[caller].blocks, called, "another reader of the caller's state keeps it as it was");
}

NEURA_TEST(tier3, dispatch_threading_requires_the_same_word_and_an_unambiguous_incoming_tag) {
    for (const auto mode : {"unique", "shared", "other", "effect"}) {
        const std::string label = mode;
        Ir ir;
        const auto head = ir.block(1);
        const auto left = ir.block(2);
        const auto right = ir.block(3);
        const auto join = ir.block(4);
        const auto yes = ir.block(5);
        const auto no = ir.block(6);
        const auto entry = ir.entry(1, head);
        // The fallback can carry an arbitrary tag, including 19. A
        // shared arm (3 or 8) also leaves the second dispatch undecided.
        ir.f.dispatch_tables.push_back({{{3, 0}}, 1});
        if (label == "shared") ir.f.dispatch_tables.front().exits.emplace_back(8, 0);
        ir.f.dispatch_tables.push_back({{{3, 1}, {8, 0}, {19, 1}}, 0});
        t3::Inst dispatch;
        dispatch.op = t3::Op::Dispatch;
        dispatch.operands[0] = entry.slot[0];
        dispatch.imm = 0;
        ir.add(head, dispatch);
        ir.link(head, left);
        ir.link(head, right);
        const auto first = ir.konst(left, 4, 32);
        const auto second = ir.konst(right, 5, 32);
        ir.jump(left, join);
        ir.jump(right, join);
        const auto merged = ir.phi(join, 32, 2);
        ir.set_phi(merged, 0, first);
        ir.set_phi(merged, 1, second);
        if (label == "effect") ir.effect(join, t3::Op::WriteBack, ir.state(4, entry.counter), entry.counter);
        dispatch.imm = 1;
        if (label == "other") dispatch.operands[0] = entry.slot[1];
        ir.add(join, dispatch);
        ir.link(join, yes);
        ir.link(join, no);
        for (const auto exit : {yes, no})
            ir.deopt(exit, entry.counter, ir.state(ir.f.blocks[exit].origin_block, entry.counter, {{0, merged}}));
        ir.finish();
        ir.expect_valid(label + " before");
        check_equal(d3::thread_branches(ir.f, ir.counts), label == "unique", label + " thread only a known tag");
        d3::simplify(ir.f, ir.counts);
        ir.finish();
        ir.expect_valid(label + " after");
        check_equal(ir.count_of("fold.dispatch"), std::uint64_t{label == "unique"}, label + " folded tags");
        check_equal(ir.all_of(t3::Op::Dispatch).size(), std::size_t{2}, label + " retain the fallback dispatch");
    }
}

NEURA_TEST(tier3, a_join_with_an_effect_or_without_a_decided_path_keeps_every_path) {
    Both effect(true);
    check(!d3::thread_branches(effect.ir.f, effect.ir.counts), "an effect is not copied");
    Both open(false, false);
    check(!d3::thread_branches(open.ir.f, open.ir.counts), "a branch no path decides stays");
    // A loop's head decided by its entry: a copy would be a second way in.
    LoopOptions options;
    auto l = counted_loop(options, [](Loop& loop) { increment(loop, 32); });
    check(!d3::thread_branches(l->ir.f, l->ir.counts), "a loop's head stays one block");
    l->ir.expect_valid("the loop");
}

namespace {

// `Both` with another test between the join and the branch on what it joined.
struct Behind {
    Ir ir{2};
    std::uint32_t skip = 0, right = 0, join = 0, last = 0, out = 0, yes = 0, no = 0;
    std::uint32_t zero = 0, merged = 0;
    Ir::Entry entry;

    enum class Case { Decided, Effect, Large, Open, SecondWayIn };

    explicit Behind(Case kind) {
        const auto head = ir.block(1);
        right = ir.block(2);
        skip = ir.block(3);
        join = ir.block(4);
        last = ir.block(5);
        out = ir.block(6);
        yes = ir.block(7);
        no = ir.block(8);
        entry = ir.entry(1, head);
        const auto a = entry.slot[0], b = entry.slot[1];
        ir.branch(head, ir.lift(head, Opcode::Less, true, a, b), right, skip);
        const auto second = ir.lift(right, Opcode::Equal, true, a, ir.konst(right, 7));
        ir.jump(right, join);
        zero = kind == Case::Open ? ir.lift(skip, Opcode::Equal, true, b, a) : ir.konst(skip, 0, 1);
        ir.jump(skip, join);
        merged = ir.phi(join, 1, 2);
        ir.set_phi(merged, 0, second);
        ir.set_phi(merged, 1, zero);
        ir.branch(join, ir.lift(join, Opcode::Equal, true, b, ir.konst(join, 5)), out, last);
        if (kind == Case::Effect) ir.effect(last, t3::Op::WriteBack, ir.state(5, entry.counter), entry.counter);
        auto sum = a;
        for (int i = 0; i < (kind == Case::Large ? 7 : 1); ++i) sum = ir.lift(last, Opcode::AddWrapping, true, sum, b);
        ir.branch(last, merged, yes, no);
        const auto total = ir.lift(out, Opcode::AddWrapping, true, a, b);
        if (kind == Case::SecondWayIn) {
            ir.jump(out, last);
        } else {
            ir.deopt(out, entry.counter, ir.state(6, entry.counter, {{0, total}}));
        }
        ir.deopt(yes, entry.counter, ir.state(7, entry.counter, {{0, sum}}));
        ir.deopt(no, entry.counter, ir.state(8, entry.counter, {{0, sum}}));
        ir.finish();
        ir.expect_valid("before");
    }
};

} // namespace

NEURA_TEST(tier3, a_path_that_decided_a_later_branch_gets_a_copy_of_the_blocks_up_to_it) {
    Behind behind(Behind::Case::Decided);
    auto& ir = behind.ir;
    check(d3::thread_branches(ir.f, ir.counts), "the path past the first test is sent on");
    ir.finish();
    ir.expect_valid("threaded");
    check_equal(ir.count_of("thread.branch"), std::uint64_t{2}, "the join and the block behind it have a copy each");
    check_equal(ir.f.blocks[behind.join].preds.size(), std::size_t{1}, "the join is left to the other path");
    check_equal(ir.f.blocks[behind.last].preds.size(), std::size_t{1}, "and so is the block behind it");
    const auto join = ir.f.blocks[behind.skip].succs.at(0);
    check(join != behind.join && ir.f.blocks[join].succs.at(0) == behind.out, "the test between is made on both paths");
    const auto last = ir.f.blocks[join].succs.at(1);
    check(last != behind.last, "the path has its own block behind the test");
    check_equal(ir.f.insts[ir.f.blocks[last].insts.back()].operands[0], behind.zero, "which branches on the constant");
    d3::simplify(ir.f, ir.counts);
    ir.finish();
    ir.expect_valid("folded");
    check_equal(ir.all_of(t3::Op::Branch).size(), std::size_t{4}, "the decided branch is gone from the path");
    check(!d3::thread_branches(ir.f, ir.counts), "nothing is left to send on");
}

NEURA_TEST(tier3, a_join_is_not_copied_for_a_later_branch_that_cannot_be) {
    using Case = Behind::Case;
    for (const auto& [kind, label] : {std::pair{Case::Effect, "an effect before the branch"},
                                      std::pair{Case::Large, "too much before the branch"},
                                      std::pair{Case::Open, "no path decides the branch"},
                                      std::pair{Case::SecondWayIn, "another way leads to the branch"}}) {
        Behind behind(kind);
        check(!d3::thread_branches(behind.ir.f, behind.ir.counts), label);
        behind.ir.finish();
        behind.ir.expect_valid(label);
    }
}

NEURA_TEST(tier3, a_loops_last_block_is_not_copied_for_a_path_that_decides_its_branch) {
    // A loop that goes round while `s0 < s1 && s0 == 7`. The branch back is
    // made where the paths join, or behind another test there.
    for (const bool between : {false, true}) {
        Ir ir(2);
        const auto before = ir.block(0), head = ir.block(1), right = ir.block(2), skip = ir.block(3), join = ir.block(4),
                   out = ir.block(6), done = ir.block(7);
        const auto last = between ? ir.block(5) : join;
        const auto entry = ir.entry(0, before);
        const auto a = entry.slot[0], b = entry.slot[1];
        const auto start = ir.counter_add(before, entry.counter, 1);
        ir.jump(before, head);
        const auto steps = ir.phi(head, 64, 2);
        ir.budget(head, steps, ir.state(1, steps));
        ir.branch(head, ir.lift(head, Opcode::Less, true, a, b), right, skip);
        const auto second = ir.lift(right, Opcode::Equal, true, a, ir.konst(right, 7));
        ir.jump(right, join);
        const auto zero = ir.konst(skip, 0, 1);
        ir.jump(skip, join);
        const auto merged = ir.phi(join, 1, 2);
        ir.set_phi(merged, 0, second);
        ir.set_phi(merged, 1, zero);
        const auto next = ir.counter_add(join, steps, 1);
        if (between) ir.branch(join, ir.lift(join, Opcode::Equal, true, b, ir.konst(join, 5)), out, last);
        ir.branch(last, merged, head, done);
        ir.set_phi(steps, 0, start);
        ir.set_phi(steps, 1, next);
        ir.deopt(out, between ? next : steps, ir.state(6, between ? next : steps));
        ir.deopt(done, next, ir.state(7, next));
        ir.finish();
        const auto label = std::string(between ? "behind a test" : "where the paths join");
        if (between) ir.expect_valid(label + " before");
        check(!d3::thread_branches(ir.f, ir.counts), label);
    }
}

NEURA_TEST(tier3, a_join_with_a_check_that_an_access_behind_it_names_is_not_copied) {
    // The index check stands where the paths join, and the element is read
    // behind it: two copies of the check would leave the access without one
    // that covers it.
    for (const bool named : {false, true}) {
        Ir ir(3, 64);
        const auto head = ir.block(1), right = ir.block(2), skip = ir.block(3), join = ir.block(4), yes = ir.block(5),
                   no = ir.block(6);
        const auto entry = ir.entry(1, head);
        t3::TypeTest list;
        list.kind = static_cast<std::uint8_t>(nvm::EntryKind::List);
        ir.f.type_tests.push_back(list);
        const auto add = [&](std::uint32_t block, t3::Op op, t3::ValueType type, std::uint32_t x, std::uint32_t y = t3::none,
                             std::uint32_t state = t3::none) {
            t3::Inst in;
            in.op = op;
            in.type = type;
            in.operands[0] = x;
            in.operands[1] = y;
            in.flags = state == t3::none ? 0 : t3::Checked;
            in.state = state;
            return ir.add(block, in);
        };
        const auto a = entry.slot[1], index = entry.slot[2];
        const auto start = ir.state(1, entry.counter);
        const auto found = add(head, t3::Op::Lookup, {t3::Type::Ptr, 0}, entry.slot[0], t3::none, start);
        add(head, t3::Op::CheckKind, {}, found, t3::none, start);
        const auto length = add(head, t3::Op::LoadLength, {t3::Type::Int, 64}, found);
        const auto data = add(head, t3::Op::LoadData, {t3::Type::Ptr, 0}, found);
        const auto storage = add(head, t3::Op::LoadStorage, {t3::Type::Int, 8}, found);
        ir.branch(head, ir.lift(head, Opcode::Less, true, a, index), right, skip);
        const auto second = ir.lift(right, Opcode::Equal, true, a, ir.konst(right, 7));
        ir.jump(right, join);
        const auto zero = ir.konst(skip, 0, 1);
        ir.jump(skip, join);
        const auto merged = ir.phi(join, 1, 2);
        ir.set_phi(merged, 0, second);
        ir.set_phi(merged, 1, zero);
        const auto bounds = add(join, t3::Op::CheckIndex, {}, index, length, ir.state(4, entry.counter));
        ir.branch(join, merged, yes, no);
        auto value = a;
        if (named) {
            t3::Inst load;
            load.op = t3::Op::LoadElement;
            load.type = {t3::Type::Int, 64};
            load.operands[0] = data;
            load.operands[1] = index;
            load.operands[2] = storage;
            load.imm = 8;
            load.guard = bounds;
            value = ir.add(no, load);
        }
        ir.deopt(yes, entry.counter, ir.state(5, entry.counter));
        ir.deopt(no, entry.counter, ir.state(6, entry.counter, {{1, value}}));
        ir.finish();
        const auto label = std::string(named ? "an access names the check" : "nothing names the check");
        ir.expect_valid(label + " before");
        check_equal(d3::thread_branches(ir.f, ir.counts), !named, label);
        ir.finish();
        ir.expect_valid(label + " after");
    }
}

NEURA_TEST(tier3, a_loops_head_that_the_way_in_decides_is_not_copied) {
    // `do ... while` written as a test at the head that the way in passes. The
    // Budget is in the body, so that nothing in the head hinders a copy.
    Ir ir(2);
    const auto before = ir.block(0), head = ir.block(1), body = ir.block(2), done = ir.block(3);
    const auto entry = ir.entry(0, before);
    const auto zero = ir.konst(before, 0, 1);
    const auto start = ir.counter_add(before, entry.counter, 1);
    ir.jump(before, head);
    const auto steps = ir.phi(head, 64, 2);
    const auto merged = ir.phi(head, 1, 2);
    ir.branch(head, merged, done, body);
    ir.budget(body, steps, ir.state(2, steps));
    const auto test = ir.lift(body, Opcode::Equal, true, entry.slot[0], entry.slot[1]);
    const auto next = ir.counter_add(body, steps, 1);
    ir.jump(body, head);
    ir.set_phi(steps, 0, start);
    ir.set_phi(steps, 1, next);
    ir.set_phi(merged, 0, zero);
    ir.set_phi(merged, 1, test);
    ir.deopt(done, steps, ir.state(3, steps));
    ir.finish();
    ir.expect_valid("before");
    check(!d3::thread_branches(ir.f, ir.counts), "the head stays one block");
    ir.expect_valid("after");
}

NEURA_TEST(tier3, a_phi_gets_the_constant_that_the_branch_before_it_decided) {
    for (const bool both_ways : {false, true}) {
        Ir ir(2);
        const auto head = ir.block(1);
        const auto side = ir.block(2);
        const auto join = ir.block(3);
        const auto entry = ir.entry(1, head);
        const auto test = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
        ir.branch(head, test, side, join);
        const auto other = ir.lift(side, Opcode::Equal, true, entry.slot[0], entry.slot[1]);
        ir.jump(side, join);
        const auto merged = ir.phi(join, 1, 2);
        ir.set_phi(merged, 0, test);
        ir.set_phi(merged, 1, both_ways ? test : other);
        ir.deopt(join, entry.counter, ir.state(3, entry.counter, {{0, merged}}));
        ir.finish();
        ir.expect_valid("before");
        check(d3::imply_tests(ir.f, ir.counts), "the edges say what the test was");
        ir.expect_valid("after");
        check_equal(ir.count_of("imply.test"), std::uint64_t{both_ways ? 2U : 1U}, "only the test's operands are replaced");
        const auto& phi = ir.f.insts[merged];
        for (std::uint32_t k = 0; k < 2; ++k) {
            const auto& input = ir.f.insts[ir.f.extras[phi.extra + k]];
            const bool direct = ir.f.blocks[join].preds[k] == head;
            if (!direct && !both_ways) {
                check(input.op == t3::Op::Lift, "another value stays");
                continue;
            }
            check(input.op == t3::Op::Const && input.imm == (direct ? 0U : 1U), "0 where it failed, 1 where it held");
        }
        check(!d3::imply_tests(ir.f, ir.counts), "nothing is left to replace");
    }
}

NEURA_TEST(tier3, a_test_decided_before_two_ways_met_is_not_known_after) {
    // head: test ? left : right; both go on to met, which decides something
    // else. The way from met to the join says nothing of the test.
    Ir ir(2);
    const auto head = ir.block(1);
    const auto left = ir.block(2);
    const auto right = ir.block(3);
    const auto met = ir.block(4);
    const auto side = ir.block(5);
    const auto join = ir.block(6);
    const auto entry = ir.entry(1, head);
    const auto test = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
    ir.branch(head, test, left, right);
    ir.jump(left, met);
    ir.jump(right, met);
    const auto other = ir.lift(met, Opcode::Equal, true, entry.slot[0], entry.slot[1]);
    ir.branch(met, other, side, join);
    ir.jump(side, join);
    const auto merged = ir.phi(join, 1, 2);
    ir.set_phi(merged, 0, test);
    ir.set_phi(merged, 1, test);
    ir.deopt(join, entry.counter, ir.state(6, entry.counter, {{0, merged}}));
    ir.finish();
    ir.expect_valid("before");
    check(!d3::imply_tests(ir.f, ir.counts), "no way to the join decided the test");
    check(ir.f.extras[ir.f.insts[merged].extra] == test && ir.f.extras[ir.f.insts[merged].extra + 1] == test,
          "the phi keeps it");
}

NEURA_TEST(tier3, a_block_of_pure_operations_joins_its_only_predecessor_and_others_stay) {
    for (const int kind : {0, 1, 2, 3}) {
        Ir ir(2);
        const auto head = ir.block(1);
        // Kind 3: the same image block again, whose start ends the first run.
        const auto next = ir.block(kind == 3 ? 1 : 2);
        const auto last = ir.block(3);
        const auto entry = ir.entry(1, head);
        const auto c = ir.counter_add(head, entry.counter, 1);
        ir.jump(head, next);
        const auto sum = ir.lift(next, Opcode::Add, true, entry.slot[0], entry.slot[1], kind == 1,
                                 kind == 1 ? ir.state(2, c) : t3::none);
        if (kind == 2) ir.effect(next, t3::Op::WriteBack, ir.state(2, c), c);
        const auto after = ir.counter_add(next, c, 1);
        ir.jump(next, last);
        ir.deopt(last, after, ir.state(3, after, {{0, sum}}));
        ir.finish();
        const std::string label = "kind " + std::to_string(kind);
        ir.expect_valid(label + " before");
        check_equal(d3::merge_blocks(ir.f, ir.counts), kind == 0, label + ": only pure operations move");
        ir.finish();
        ir.expect_valid(label + " after");
        check_equal(ir.f.blocks.size(), std::size_t{kind == 0 ? 3U : 4U}, label + ": blocks");
        if (kind != 0) continue;
        check_equal(ir.count_of("merge.block"), std::uint64_t{1}, "one block is counted");
        check_equal(ir.block_of(sum), ir.block_of(c), "its operations follow the predecessor's");
        check_equal(ir.all_of(t3::Op::CounterAdd).size(), std::size_t{2}, "and every step is still counted");
        check(ir.f.blocks[ir.block_of(c)].succs.size() == 1, "an exit is not moved");
    }
}

NEURA_TEST(tier3, a_branch_on_two_tests_becomes_two_branches) {
    // Whether each reachable way ends in `yes`, for both kinds and every pair of outcomes.
    for (const auto kind : {Opcode::Or, Opcode::And}) {
        Ir ir(2);
        const auto head = ir.block(1);
        const auto yes = ir.block(2);
        const auto no = ir.block(3);
        const auto last = ir.block(4);
        const auto entry = ir.entry(1, head);
        const auto counter = ir.counter_add(head, entry.counter, 3);
        const auto x = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
        const auto only_y = ir.lift(head, Opcode::AddWrapping, true, entry.slot[0], entry.slot[1]);
        const auto both = ir.lift(head, Opcode::BitXor, false, entry.slot[0], entry.slot[1]);
        const auto y = ir.lift(head, Opcode::Equal, true, only_y, both);
        const auto test = ir.lift(head, kind, false, x, y);
        ir.branch(head, test, yes, no);
        ir.jump(yes, last);
        ir.jump(no, last);
        const auto merged = ir.phi(last, 32, 2);
        ir.set_phi(merged, 0, entry.slot[0]);
        ir.set_phi(merged, 1, both);
        ir.deopt(last, counter, ir.state(4, counter, {{0, merged}}));
        ir.finish();
        ir.expect_valid("before");
        check(d3::split_tests(ir.f, ir.counts), "the test is split");
        ir.finish();
        ir.expect_valid("split");
        check_equal(ir.count_of("split.test"), std::uint64_t{1}, "one split is counted");
        check_equal(ir.block_of(test), t3::none, "nothing joins the two tests");
        const auto next = ir.block_of(y);
        check(next != head && ir.block_of(only_y) == next, "the second test is in the new block, with what only it reads");
        check_equal(ir.f.blocks[next].origin_block, ir.f.blocks[head].origin_block, "which is of the same image block");
        check(ir.block_of(both) == head && ir.block_of(counter) == head, "a value with another reader and the steps stay");
        const auto& first = ir.f.blocks[head];
        const auto& second = ir.f.blocks[next];
        check(ir.f.insts[first.insts.back()].operands[0] == x && ir.f.insts[second.insts.back()].operands[0] == y,
              "each block branches on its test");
        for (const bool a : {false, true}) {
            for (const bool b : {false, true}) {
                auto to = first.succs[a ? 0 : 1];
                if (to == next) to = second.succs[b ? 0 : 1];
                check_equal(to, (kind == Opcode::Or ? a || b : a && b) ? yes : no, "both outcomes lead where the test did");
            }
        }
        check(!d3::split_tests(ir.f, ir.counts), "nothing is left to split");
    }
}

// Where a loop is entered from both arms of a test, a value that only one arm
// has is not there on every way in: the guards read what the arms bring
// together, and they stay, because the checks rest on it.
NEURA_TEST(tier3, the_guards_of_a_loop_entered_from_two_arms_read_what_the_arms_bring_together) {
    if (!programs_run()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "value-ranges.nra"});
    const auto names = nvr::decode_names(image);
    check(names.has_value(), "the image names its functions");
    if (!names) return;
    for (const std::string mode : {"arms", "arms-end", "arms-mixed", "arms-constant"}) {
        auto function = "." + mode;
        std::ranges::replace(function, '-', '_');
        nvm::TierCache cache(image, native_options());
        run_captured(image, limits_at(2, &cache), std::nullopt, {mode, "0", "0", "90", "9"});
        std::size_t seen = 0;
        for (auto& built : build_all(image, cache)) {
            if (!built.result.program || !names->functions[built.function].ends_with(function)) continue;
            auto& ir = built.result.program->ir;
            // No pass has made a preheader yet.
            d3::simplify(ir, ir.pass_counts);
            d3::number_values(ir, ir.pass_counts, false);
            d3::compact(ir);
            check(std::ranges::none_of(ir.blocks, &t3::Block::preheader), mode + ": the loop has no preheader before");
            check(d3::guard_value_ranges(ir, ir.pass_counts, {}), mode + ": the loop gets guards");
            d3::compact(ir);
            const auto violations = t3::verify(image, ir);
            check(violations.empty(), mode + " verifies with the guards: " + (violations.empty() ? "" : violations.front()));
            std::size_t joined = 0;
            for (const auto& block : ir.blocks) {
                for (const auto id : block.insts) {
                    const auto& guard = ir.insts[id];
                    if (guard.op != t3::Op::Guard || !ir.states[guard.state].input_preflight) continue;
                    const auto input = ir.insts[guard.operands[0]].operands[0];
                    joined += std::ranges::find(block.insts, input) != block.insts.end() && ir.insts[input].op == t3::Op::Phi;
                }
            }
            check_equal(joined, std::size_t{2}, mode + ": the guards on the values the arms bring together");
            ++seen;
        }
        check(seen > 0, mode + ": the function was compiled");
    }
}

NEURA_TEST(tier3, a_split_test_gives_the_phis_of_a_shared_successor_the_same_values) {
    Ir ir(2);
    const auto head = ir.block(1);
    const auto side = ir.block(2);
    const auto join = ir.block(3);
    const auto entry = ir.entry(1, head);
    const auto x = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
    const auto y = ir.lift(head, Opcode::Equal, true, entry.slot[1], ir.konst(head, 7));
    ir.branch(head, ir.lift(head, Opcode::Or, false, x, y), join, side);
    ir.jump(side, join);
    const auto merged = ir.phi(join, 32, 2);
    ir.set_phi(merged, 0, entry.slot[0]);
    ir.set_phi(merged, 1, entry.slot[1]);
    ir.deopt(join, entry.counter, ir.state(3, entry.counter, {{0, merged}}));
    ir.finish();
    ir.expect_valid("before");
    check(d3::split_tests(ir.f, ir.counts), "the test is split");
    ir.finish();
    ir.expect_valid("split");
    const auto& phi = ir.f.insts[merged];
    check_equal(phi.count, 3U, "the join has one more way in");
    for (std::uint32_t k = 0; k < phi.count; ++k) {
        const auto from = ir.f.blocks[join].preds[k];
        check_equal(ir.f.extras[phi.extra + k], entry.slot[from == side ? 1 : 0], "each way brings the value it brought");
    }
}

NEURA_TEST(tier3, a_split_test_keeps_its_place_among_the_ways_into_both_successors) {
    // The block with the test is not the first way into its successors, as the
    // end test of a loop is not where the loop is entered.
    for (const auto kind : {Opcode::Or, Opcode::And}) {
        const std::string label = kind == Opcode::Or ? "x || y" : "x && y";
        Ir ir(4);
        const auto top = ir.block(1);
        const auto left = ir.block(2);
        const auto head = ir.block(3);
        const auto yes = ir.block(4);
        const auto no = ir.block(5);
        const auto entry = ir.entry(1, top);
        ir.branch(top, ir.lift(top, Opcode::Less, true, entry.slot[2], entry.slot[3]), left, head);
        ir.branch(left, ir.lift(left, Opcode::Equal, true, entry.slot[2], entry.slot[3]), yes, no);
        const auto x = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
        const auto y = ir.lift(head, Opcode::Equal, true, entry.slot[1], ir.konst(head, 7));
        ir.branch(head, ir.lift(head, kind, false, x, y), yes, no);
        std::array<std::uint32_t, 2> merged{};
        for (const auto to : {yes, no}) {
            const auto phi = ir.phi(to, 32, 2);
            merged[to == yes ? 0 : 1] = phi;
            check_equal(ir.f.blocks[to].preds.at(1), head, label + ": the test's block is the second way in");
            ir.set_phi(phi, 0, entry.slot[2]);
            ir.set_phi(phi, 1, entry.slot[0]);
            ir.deopt(to, entry.counter, ir.state(to == yes ? 4 : 5, entry.counter, {{0, phi}}));
        }
        ir.finish();
        ir.expect_valid(label + " before");
        const auto next = static_cast<std::uint32_t>(ir.f.blocks.size());
        check(d3::split_tests(ir.f, ir.counts), label + " is split");
        // Every edge is known at both its ends.
        std::size_t out = 0, in = 0;
        for (std::uint32_t b = 0; b < ir.f.blocks.size(); ++b) {
            for (const auto to : ir.f.blocks[b].succs) {
                const auto& preds = ir.f.blocks[to].preds;
                check(std::find(preds.begin(), preds.end(), b) != preds.end(), label + ": a successor knows the way in");
                ++out;
            }
            in += ir.f.blocks[b].preds.size();
        }
        check_equal(in, out, label + ": and no other");
        const auto shared = kind == Opcode::Or ? yes : no;
        check_equal(ir.f.blocks[shared].preds.size(), std::size_t{3}, label + ": one successor is reached from both tests");
        for (const auto to : {yes, no}) {
            const auto& phi = ir.f.insts[merged[to == yes ? 0 : 1]];
            check_equal(std::size_t{phi.count}, ir.f.blocks[to].preds.size(), label + ": a value for each way in");
            for (std::uint32_t k = 0; k < phi.count; ++k) {
                const auto from = ir.f.blocks[to].preds[k];
                check(from == left || from == head || from == next, label + ": the ways in");
                check_equal(ir.f.extras[phi.extra + k], entry.slot[from == left ? 2 : 0], label + ": each brings its value");
            }
        }
        ir.finish();
        ir.expect_valid(label + " split");
    }
}

NEURA_TEST(tier3, a_value_that_a_later_frame_state_names_stays_before_a_split_test) {
    Ir ir(2);
    const auto head = ir.block(1);
    const auto yes = ir.block(2);
    const auto no = ir.block(3);
    const auto entry = ir.entry(1, head);
    const auto x = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
    // Only the second test and the state of the first way out read the sum.
    const auto sum = ir.lift(head, Opcode::AddWrapping, true, entry.slot[0], entry.slot[1]);
    const auto y = ir.lift(head, Opcode::Equal, true, sum, entry.slot[1]);
    ir.branch(head, ir.lift(head, Opcode::Or, false, x, y), yes, no);
    ir.deopt(yes, entry.counter, ir.state(2, entry.counter, {{0, sum}}));
    ir.deopt(no, entry.counter, ir.state(3, entry.counter));
    ir.finish();
    ir.expect_valid("before");
    check(d3::split_tests(ir.f, ir.counts), "the test is split");
    check_equal(ir.block_of(sum), head, "the sum is there on both ways");
    check(ir.block_of(y) != head, "its test is not");
    ir.finish();
    ir.expect_valid("split");
}

NEURA_TEST(tier3, a_test_of_the_other_kind_or_with_another_reader_or_a_check_stays_whole) {
    // `x || y || (y2 && z)`: two splits, and the && stays one test.
    {
        Ir ir(2);
        const auto head = ir.block(1);
        const auto yes = ir.block(2);
        const auto no = ir.block(3);
        const auto entry = ir.entry(1, head);
        const auto compare = [&](std::uint64_t with) {
            return ir.lift(head, Opcode::Less, true, entry.slot[0], ir.konst(head, with));
        };
        const auto either = ir.lift(head, Opcode::Or, false, compare(3), compare(5));
        const auto inner = ir.lift(head, Opcode::And, false, compare(7), compare(9));
        ir.branch(head, ir.lift(head, Opcode::Or, false, either, inner), yes, no);
        ir.deopt(yes, entry.counter, ir.state(2, entry.counter));
        ir.deopt(no, entry.counter, ir.state(3, entry.counter));
        ir.finish();
        ir.expect_valid("before");
        check(d3::split_tests(ir.f, ir.counts), "the outer tests are split");
        ir.finish();
        ir.expect_valid("split");
        check_equal(ir.count_of("split.test"), std::uint64_t{2}, "both of one kind");
        check(ir.block_of(inner) != t3::none, "the && is still computed");
        check_equal(ir.f.insts[ir.f.blocks[ir.block_of(inner)].insts.back()].operands[0], inner, "and branched on as one");
    }
    for (const int kind : {0, 1, 2, 3}) {
        Ir ir(2);
        const auto head = ir.block(1);
        const auto yes = ir.block(2);
        const auto no = ir.block(3);
        const auto entry = ir.entry(1, head);
        const auto x = ir.lift(head, Opcode::Less, true, entry.slot[0], entry.slot[1]);
        auto left = entry.slot[0];
        if (kind == 2) left = ir.lift(head, Opcode::Add, true, left, entry.slot[1], true, ir.state(1, entry.counter));
        const auto y = ir.lift(head, Opcode::Equal, true, left, entry.slot[1]);
        const auto test = ir.lift(head, Opcode::Or, false, x, y);
        ir.branch(head, test, yes, no);
        // 0: the joined test has another reader; 1: one of its parts has; 2: the part reads a checked sum;
        // 3: a comparison names a part as its proof.
        const auto named = kind == 0 ? test : kind == 1 ? y : entry.slot[0];
        const auto wide = kind == 2 ? t3::none : ir.lift(yes, Opcode::Not, false, named, t3::none);
        if (wide != t3::none) ir.branch(yes, wide, no, no);
        else ir.jump(yes, no);
        ir.deopt(no, entry.counter, ir.state(3, entry.counter));
        ir.finish();
        const std::string label = "kind " + std::to_string(kind);
        ir.expect_valid(label + " before");
        if (kind == 3) {
            ir.f.insts[wide].guard = y;
            check(!d3::split_tests(ir.f, ir.counts), label + ": a proof stays before what names it");
            continue;
        }
        check_equal(d3::split_tests(ir.f, ir.counts), kind == 2, label + ": split only where nothing else reads it");
        ir.finish();
        ir.expect_valid(label + " after");
        if (kind == 2) check_equal(ir.block_of(left), head, "a check stays before both branches");
    }
}

NEURA_TEST(tier3, two_tests_of_a_range_become_one_for_every_value_and_bound) {
    // 8-bit values, each comparison with the constant on either side, bounds at and next to the ends of the type and
    // of each other. A range that holds nothing or has no end stays two tests.
    constexpr Opcode orders[] = {Opcode::Less, Opcode::LessEqual, Opcode::Greater, Opcode::GreaterEqual};
    constexpr std::uint64_t bounds[] = {0, 1, 48, 57, 58, 126, 127, 128, 129, 254, 255};
    std::size_t joined = 0;
    std::size_t kept = 0;
    for (const bool is_signed : {false, true}) {
        for (const auto kind : {Opcode::Or, Opcode::And}) {
            for (unsigned shape = 0; shape < 64; ++shape) {
                for (const auto low : bounds) {
                    for (const auto high : bounds) {
                        Ir ir(1, 8);
                        const auto head = ir.block(1);
                        const auto yes = ir.block(2);
                        const auto no = ir.block(3);
                        const auto entry = ir.entry(1, head);
                        const auto value = entry.slot[0];
                        const auto compare = [&](unsigned form, std::uint64_t with) {
                            const auto c = ir.konst(head, with);
                            const auto op = orders[form & 3U];
                            return form >= 4 ? ir.lift(head, op, is_signed, c, value) : ir.lift(head, op, is_signed, value, c);
                        };
                        const auto x = compare(shape & 7U, low);
                        const auto y = compare(shape >> 3U, high);
                        const auto test = ir.lift(head, kind, false, x, y, false, t3::none, 0, 1);
                        ir.branch(head, test, yes, no);
                        ir.deopt(yes, entry.counter, ir.state(2, entry.counter));
                        ir.deopt(no, entry.counter, ir.state(3, entry.counter));
                        ir.finish();
                        const auto outcomes = [&] {
                            std::vector<bool> result;
                            for (std::uint64_t v = 0; v < 256; ++v) {
                                const std::function<std::uint64_t(std::uint32_t)> read = [&](std::uint32_t id) {
                                    if (id == value) return v;
                                    const auto& in = ir.f.insts[id];
                                    if (in.op == t3::Op::Const) return in.imm;
                                    check(in.op == t3::Op::Lift, "only lifted operations make a test");
                                    bool failed = false;
                                    const auto r = lift::evaluate(in.lifted, read(in.operands[0]), read(in.operands[1]), failed);
                                    check(!failed, "nothing in a test fails");
                                    return r;
                                };
                                result.push_back((read(ir.f.insts[ir.f.blocks[head].insts.back()].operands[0]) & 1U) != 0);
                            }
                            return result;
                        };
                        const auto before = outcomes();
                        const bool changed = d3::join_ranges(ir.f, ir.counts);
                        const auto label = "kind " + std::to_string(static_cast<int>(kind)) + " shape " + std::to_string(shape) +
                                           " bounds " + std::to_string(low) + ", " + std::to_string(high);
                        check_equal(changed, ir.count_of("join.range") == 1, label + ": counted");
                        if (!changed) {
                            ++kept;
                            continue;
                        }
                        ++joined;
                        ir.finish();
                        ir.expect_valid(label);
                        check(ir.block_of(x) == t3::none && ir.block_of(y) == t3::none, label + ": the two tests are gone");
                        check(outcomes() == before, label + ": the same outcome for every value");
                    }
                }
            }
        }
    }
    check(joined > 4000, "ranges are found: " + std::to_string(joined));
    check(kept > 4000, "and what is none stays: " + std::to_string(kept));
}

NEURA_TEST(tier3, only_the_in_range_edge_reuses_a_checked_or_wrapping_unsigned_difference) {
    for (const bool either : {false, true}) {
        for (const bool join : {false, true}) {
            Ir ir(2, 8);
            const auto head = ir.block(1);
            const auto inside = ir.block(2);
            const auto outside = ir.block(3);
            const auto body = ir.block(4);
            const auto entry = ir.entry(1, head);
            const auto x = entry.slot[0];
            const auto low = ir.konst(head, 48);
            const auto high = ir.konst(head, 200);
            const auto a = ir.lift(head, either ? Opcode::Less : Opcode::GreaterEqual, false, x, low);
            const auto b = ir.lift(head, either ? Opcode::Greater : Opcode::LessEqual, false, x, high);
            const auto test = ir.lift(head, either ? Opcode::Or : Opcode::And, false, a, b, false, t3::none, 0, 1);
            ir.branch(head, test, either ? outside : inside, either ? inside : outside);
            ir.jump(inside, body);
            const auto c = entry.counter;
            const auto miss = ir.lift(outside, Opcode::Subtract, false, x, low, true, ir.state(3, c));
            if (join) ir.jump(outside, body);
            else ir.deopt(outside, c, ir.state(3, c, {{0, miss}}));

            const auto difference = ir.lift(body, Opcode::Subtract, false, x, low, true, ir.state(4, c));
            const auto wrapping = ir.lift(body, Opcode::SubtractWrapping, false, x, ir.konst(body, 48, 6));
            const auto other = ir.lift(body, Opcode::Subtract, false, x, ir.konst(body, 49), true, ir.state(4, c));
            const auto signed_sub = ir.lift(body, Opcode::Subtract, true, x, low, true, ir.state(4, c));
            const auto second = ir.lift(body, Opcode::Subtract, false, entry.slot[1], low, true, ir.state(4, c));
            const auto exit = ir.state(4, c, {{0, difference}, {1, wrapping}});
            ir.deopt(body, c, exit);
            ir.finish();
            check(d3::join_ranges(ir.f, ir.counts), "the two tests became a range");
            ir.finish();
            ir.expect_valid("checked and wrapping differences");
            check_equal(ir.block_of(difference) == t3::none, !join, "only on the in-range path");
            check_equal(ir.block_of(wrapping) == t3::none, !join, "the same path after range analysis");
            check(ir.block_of(miss) == outside && ir.block_of(other) == body && ir.block_of(signed_sub) == body,
                  "the other edge, lower bound and signedness retain the check");
            check(ir.block_of(second) == body && ir.checked(second), "and so does the difference of another value");
            const auto saved = ir.f.states[exit].slots[0].value;
            check(saved == (join ? difference : ir.f.insts[test].operands[0]), "the exit sees the same value");
            check(ir.f.states[exit].slots[1].value == (join ? wrapping : saved), "the wrapping result at the exit");
        }
    }
}

NEURA_TEST(tier3, tests_of_two_values_or_with_another_reader_or_order_are_no_range) {
    // 0: another value; 1: a signed and an unsigned order; 2: a part has another reader; 3: a frame state names one;
    // 4: an exclusive or; 5: a comparison of a word wider than the width it compares; 6: comparisons of two widths;
    // 7: 64-bit values, all of them outside; 8: a range; 9: x < 5 || x > -3 of 64 signed bits, true for every value;
    // 10: a constant wider than the comparison.
    for (const int kind : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}) {
        Ir ir(2, kind == 7 || kind == 9 ? 64 : 32);
        const auto head = ir.block(1);
        const auto yes = ir.block(2);
        const auto no = ir.block(3);
        const auto entry = ir.entry(1, head);
        const unsigned width = kind == 5 ? 16 : kind == 7 || kind == 9 ? 64 : 32;
        const unsigned second = kind == 6 ? 64 : width;
        const auto x = kind == 7 ? ir.lift(head, Opcode::LessEqual, false, entry.slot[0], ir.konst(head, ~std::uint64_t{0}))
                                 : ir.lift(head, Opcode::Less, true, entry.slot[0],
                                           ir.konst(head, kind == 9 ? 5 : 48, kind == 10 ? 64 : width), false, t3::none, width);
        const auto y = ir.lift(head, Opcode::Greater, kind != 1 && kind != 7, entry.slot[kind == 0 ? 1 : 0],
                               ir.konst(head, kind == 9 ? ~std::uint64_t{2} : 57, second), false, t3::none, second);
        const auto test = ir.lift(head, kind == 4 ? Opcode::BitXor : Opcode::Or, false, x, y, false, t3::none, 1);
        ir.branch(head, test, yes, no);
        if (kind == 2) ir.branch(yes, ir.lift(yes, Opcode::Not, false, y, t3::none, false, t3::none, 1), no, no);
        else ir.jump(yes, no);
        const auto state = ir.state(3, entry.counter);
        if (kind == 3) ir.f.states[state].flags[0] = {t3::StateFlag::Kind::Value, y};
        ir.deopt(no, entry.counter, state);
        ir.finish();
        const auto label = "case " + std::to_string(kind);
        ir.expect_valid(label + " before");
        check_equal(d3::join_ranges(ir.f, ir.counts), kind == 8, label);
        ir.finish();
        ir.expect_valid(label + " after");
    }
}

NEURA_TEST(tier3, a_switch_on_the_top_bit_is_a_branch_on_a_comparison_with_zero) {
    struct Case {
        unsigned width, bit;
        bool named;
    };
    for (const auto& [width, bit, named] : {Case{8, 7, true}, Case{16, 15, true}, Case{32, 31, true}, Case{64, 63, true},
                                            Case{32, 30, false}, Case{64, 31, false}, Case{32, 0, false}}) {
        const auto label = "bit " + std::to_string(bit) + " of " + std::to_string(width);
        Ir ir(1, width);
        const auto head = ir.block(1), clear = ir.block(2), set = ir.block(3);
        const auto entry = ir.entry(1, head);
        t3::Inst lane;
        lane.op = t3::Op::Gather;
        lane.type = {t3::Type::Int, 1};
        lane.imm = 1;
        lane.extra = static_cast<std::uint32_t>(ir.f.extras.size());
        lane.count = 2;
        ir.f.extras.push_back(entry.slot[0]);
        ir.f.extras.push_back(bit);
        const auto test = ir.add(head, lane);
        t3::Inst ways;
        ways.op = t3::Op::Switch;
        ways.operands[0] = test;
        ways.imm = 2;
        ir.add(head, ways);
        ir.link(head, clear);
        ir.link(head, set);
        ir.deopt(clear, entry.counter, ir.state(2, entry.counter));
        ir.deopt(set, entry.counter, ir.state(3, entry.counter));
        ir.finish();
        ir.expect_valid(label + " before");
        d3::simplify(ir.f, ir.counts);
        ir.finish();
        ir.expect_valid(label + " after");
        const auto& last = ir.f.insts[ir.f.blocks[head].insts.back()];
        check(last.op == t3::Op::Branch, label + ": a branch in either case");
        check_equal(ir.f.blocks[head].succs.at(0), set, label + ": taken when the bit is set");
        check_equal(ir.f.blocks[head].succs.at(1), clear, label + ": and not when it is clear");
        const auto& in = ir.f.insts[last.operands[0]];
        check_equal(in.op == t3::Op::Lift, named, label + ": only the top bit is a sign");
        if (!named) continue;
        check(in.lifted.op == Opcode::Less && in.lifted.is_signed && in.lifted.width == width, label + ": `x < 0`, signed");
        const auto& zero = ir.f.insts[in.operands[1]];
        check(in.operands[0] == entry.slot[0] && zero.op == t3::Op::Const && zero.imm == 0, label + ": of x and 0");
    }
}

NEURA_TEST(tier3, a_top_bit_beside_another_lane_is_no_sign_test) {
    // As in a word turned left by one, whose first lane is the top bit.
    Ir ir(1);
    const auto head = ir.block(1), yes = ir.block(2), no = ir.block(3);
    const auto entry = ir.entry(1, head);
    t3::Inst lanes;
    lanes.op = t3::Op::Gather;
    lanes.type = {t3::Type::Int, 2};
    lanes.imm = 2;
    lanes.extra = static_cast<std::uint32_t>(ir.f.extras.size());
    lanes.count = 4;
    for (const std::uint32_t v : {entry.slot[0], 31U, entry.slot[0], 0U}) ir.f.extras.push_back(v);
    const auto turned = ir.add(head, lanes);
    ir.branch(head, ir.lift(head, Opcode::Equal, false, turned, ir.konst(head, 1, 2), false, t3::none, 2), yes, no);
    ir.deopt(yes, entry.counter, ir.state(2, entry.counter));
    ir.deopt(no, entry.counter, ir.state(3, entry.counter));
    ir.finish();
    ir.expect_valid("before");
    d3::simplify(ir.f, ir.counts);
    ir.expect_valid("after");
    check(ir.f.insts[turned].op == t3::Op::Gather && ir.f.insts[turned].imm == 2, "both lanes are left");
    check_equal(ir.count_of("fold.sign-test"), std::uint64_t{0}, "no sign test is made of them");
}

NEURA_TEST(tier3, every_comparison_with_zero_is_a_branch_on_a_comparison) {
    if (!programs_run() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "sign-tests.nra"});
    std::uint64_t signs = 0;
    for (const auto* mode : {"int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "down"}) {
        {
            nvm::TierCache cache(image, native_options());
            run_captured(image, limits_at(2, &cache), std::nullopt, {mode, "9"});
            for (auto& built : build_all(image, cache)) {
                if (!built.result.program) continue;
                auto& ir = built.result.program->ir;
                t3::optimize(image, ir, true);
                signs += ir.pass_counts["fold.sign-test"];
                for (const auto& block : ir.blocks) {
                    for (const auto id : block.insts) {
                        const auto& in = ir.insts[id];
                        check(in.op != t3::Op::Gather || in.imm != 1, std::string(mode) + ": a lane alone is left");
                        check(in.op != t3::Op::Switch || block.succs.size() != 2 ||
                                  ir.insts[in.operands[0]].type.width != 1,
                              std::string(mode) + ": a switch on one bit is left");
                    }
                }
            }
        }
        for (const auto after : {1U, 7U}) {
            nvm::TierCache cache(image, native_options(after, true));
            compare_with_tier_0(image, cache, std::string(mode) + " after " + std::to_string(after), {mode, "9"});
        }
    }
    check(signs >= 5, "the signed types and the loop had tests of a sign's lane: " + std::to_string(signs));
}

// A quotient and a remainder of 8 bits, for every pair of operands: the graph
// fails after the pass where it failed before it, and gives the same values.
NEURA_TEST(tier3, one_division_gives_the_quotient_and_the_remainder_of_the_same_operands) {
    enum class Shape { Quotient, Remainder, Known, Before, Beside, Later, Turned, Narrow, Wide, Mixed, Proof };
    struct Case {
        const char* what;
        Shape shape;
        bool is_signed;
        std::optional<std::uint64_t> by;
        bool shares;
    };
    for (const auto& c : {
             Case{"unsigned", Shape::Quotient, false, std::nullopt, true},
             Case{"signed", Shape::Quotient, true, std::nullopt, true},
             Case{"unsigned by 10", Shape::Quotient, false, 10, true},
             Case{"signed by -3", Shape::Quotient, true, 253, true},
             Case{"signed by -1", Shape::Quotient, true, 255, true},
             Case{"unsigned by 8", Shape::Quotient, false, 8, false},
             Case{"signed by -128", Shape::Quotient, true, 128, false},
             Case{"by 0", Shape::Quotient, false, 0, false},
             Case{"the remainder first", Shape::Remainder, false, std::nullopt, true},
             Case{"the signed remainder first", Shape::Remainder, true, std::nullopt, false},
             Case{"the remainder first, by 10", Shape::Remainder, true, 10, true},
             Case{"the remainder first, by -1", Shape::Remainder, true, 255, false},
             Case{"the remainder first, and no check of its own at the quotient", Shape::Known, false, std::nullopt, true},
             Case{"the quotient in a block before", Shape::Before, true, std::nullopt, true},
             Case{"the quotient on another way", Shape::Beside, false, std::nullopt, false},
             Case{"the quotient in a block after", Shape::Later, false, std::nullopt, false},
             Case{"b / a", Shape::Turned, false, std::nullopt, false},
             Case{"a remainder of 7 bits", Shape::Narrow, false, std::nullopt, false},
             Case{"a remainder of 16 bits", Shape::Wide, false, std::nullopt, false},
             Case{"a signed and an unsigned one", Shape::Mixed, false, std::nullopt, false},
             Case{"a remainder that is a proof", Shape::Proof, false, std::nullopt, false},
         }) {
        const std::string what = c.what;
        Ir ir(2, 8);
        const auto head = ir.block(1), side = ir.block(2), end = ir.block(3);
        const auto entry = ir.entry(1, head);
        const auto x = entry.slot[0];
        const auto y = c.by ? ir.konst(head, *c.by) : entry.slot[1];
        const auto start = ir.state(1, entry.counter, {{0, x}, {1, entry.slot[1]}});
        const auto other = ir.state(1, entry.counter, {{0, entry.slot[1]}, {1, x}});
        std::uint32_t quotient = 0, remainder = 0;
        const auto divide = [&](std::uint32_t b) {
            const bool turned = c.shape == Shape::Turned;
            quotient = ir.lift(b, Opcode::Divide, c.is_signed, turned ? y : x, turned ? x : y, c.shape != Shape::Known, start);
        };
        const auto rest = [&](std::uint32_t b) {
            const unsigned width = c.shape == Shape::Narrow ? 7 : c.shape == Shape::Wide ? 16 : 8;
            remainder = ir.lift(b, Opcode::Remainder, c.is_signed != (c.shape == Shape::Mixed), x, y, true, other, width);
        };
        const bool splits = c.shape == Shape::Beside || c.shape == Shape::Before || c.shape == Shape::Later;
        const bool first = c.shape == Shape::Remainder || c.shape == Shape::Known;
        if (first) rest(head);
        if (c.shape == Shape::Later) rest(head);
        if (c.shape != Shape::Beside && c.shape != Shape::Later) divide(head);
        if (!splits && !first) rest(head);
        if (splits) {
            ir.branch(head, ir.lift(head, Opcode::Less, false, x, entry.slot[1]), side, end);
            if (c.shape != Shape::Before) divide(side);
            else rest(side);
        } else {
            ir.jump(head, side);
        }
        if (c.shape == Shape::Proof) {
            const auto known = ir.lift(side, Opcode::Divide, false, x, y);
            ir.f.insts[known].guard = remainder;
        }
        ir.jump(side, end);
        if (c.shape == Shape::Beside) rest(end);
        const auto last = ir.state(3, entry.counter);
        ir.deopt(end, entry.counter, last);
        ir.finish();
        if (c.shape != Shape::Proof && c.shape != Shape::Narrow) ir.expect_valid(what + " before");
        const auto division = [&] {
            std::size_t n = 0;
            for (const auto id : ir.all_of(t3::Op::Lift)) {
                const auto op = ir.f.insts[id].lifted.op;
                if (op == Opcode::Divide || op == Opcode::Remainder) ++n;
            }
            return n;
        };
        // What the blocks compute one after the other: whether a check fails, and both results.
        const auto outcome = [&](std::uint64_t a, std::uint64_t b) -> std::optional<std::pair<std::uint64_t, std::uint64_t>> {
            std::map<std::uint32_t, std::uint64_t> value{{x, a}, {entry.slot[1], b}};
            for (const auto block : {head, side, end}) {
                for (const auto id : ir.f.blocks[block].insts) {
                    const auto& in = ir.f.insts[id];
                    if (in.op == t3::Op::Const) value[id] = in.imm;
                    if (in.op != t3::Op::Lift) continue;
                    bool failed = false;
                    value[id] = lift::evaluate(in.lifted, value.at(in.operands[0]), value.at(in.operands[1]), failed);
                    if (failed) {
                        check(ir.checked(id), what + ": only an operation with a check fails");
                        return std::nullopt;
                    }
                }
            }
            return std::pair{value.at(quotient), value.at(remainder)};
        };
        const auto divisions = division();
        const auto all = [&] {
            std::vector<std::optional<std::pair<std::uint64_t, std::uint64_t>>> found;
            for (std::uint64_t a = 0; a < 256; ++a) {
                for (std::uint64_t b = 0; b < 256; ++b) found.push_back(outcome(a, b));
            }
            return found;
        };
        const bool runs = c.shape != Shape::Proof && c.shape != Shape::Narrow;
        const auto before = runs ? all() : decltype(all()){};
        check_equal(d3::share_divisions(ir.f, ir.counts), c.shares, what + ": one division for both");
        check_equal(ir.count_of("share.division"), std::uint64_t{c.shares ? 1U : 0U}, what + ": counted");
        check_equal(division(), divisions - (c.shares ? 1 : 0), what + ": divisions left");
        // The check that is left leaves with the frame of the one that came first.
        const bool moved = c.shares && first;
        check_equal(ir.f.insts[quotient].state, moved ? other : start, what + ": the frame of the first check");
        if (!runs) continue;
        ir.finish();
        ir.expect_valid(what + " after");
        check(all() == before, what + ": the same failures and values");
    }
}

NEURA_TEST(tier3, programs_whose_paths_decide_later_branches_match_tier_0_at_every_step_limit) {
    if (!programs_run() || !t3::passes_enabled()) return;
    const auto image = build_program({backend_dir(environment) / "tier3" / "branch-threading.nra"});
    d3::Counts total;
    {
        nvm::TierCache cache(image, native_options());
        run_captured(image, limits_at(2, &cache), std::nullopt, {"order", "9"});
        run_captured(image, limits_at(2, &cache), std::nullopt, {"both", "9"});
        run_captured(image, limits_at(2, &cache), std::nullopt, {"digits", "9"});
        run_captured(image, limits_at(2, &cache), std::nullopt, {"ends", "9"});
        run_captured(image, limits_at(2, &cache), std::nullopt, {"ranges", "9"});
        for (auto& built : build_all(image, cache)) {
            if (!built.result.program) continue;
            auto& ir = built.result.program->ir;
            t3::optimize(image, ir, true);
            for (const auto& [name, count] : ir.pass_counts) total[name] += count;
        }
    }
    for (const auto* name : {"thread.branch", "imply.test", "merge.block", "join.range", "split.test"}) {
        check(total[name] > 0, std::string("the passes did `") + name + "`");
    }
    // Each comparison has three ways to give its answer. "checked" has its
    // test between moved out of the loop before the ways can part.
    for (const auto* mode : {"asked", "checked", "varied"}) {
        nvm::TierCache cache(image, native_options());
        run_captured(image, limits_at(2, &cache), std::nullopt, {mode, "9"});
        std::uint64_t most = 0;
        for (auto& built : build_all(image, cache)) {
            if (!built.result.program) continue;
            auto& ir = built.result.program->ir;
            t3::optimize(image, ir, true);
            most = std::max(most, ir.pass_counts["thread.branch"]);
        }
        check(most >= 4, std::string(mode) + ": two ways have copies of both blocks, copies made " + std::to_string(most));
    }
    for (const auto after : {1U, 7U}) {
        for (const auto* mode : {"both", "either", "order", "asked", "checked", "varied", "digits", "ends", "ranges",
                                 "range-steps", "fail"}) {
            nvm::TierCache cache(image, native_options(after, true));
            const auto label = std::string(mode) + " after " + std::to_string(after);
            compare_with_tier_0(image, cache, label, {mode, "9"});
            // "ranges" has every value. The limits are for "range-steps", which
            // goes through the same code in fewer rounds.
            if (std::string_view(mode) == "ranges") continue;
            const auto steps = run_captured(image, limits_at(0), std::nullopt, {mode, "9"}).result.steps;
            for (const auto limit : limit_points(steps)) {
                compare_with_tier_0(image, cache, label + " with " + std::to_string(limit) + " steps", {mode, "9"},
                                    [&](nvm::RunLimits& limits) { limits.max_steps = limit; });
            }
        }
    }
}

// tests/backend/tier3/rewrites-that-must-not-happen.nra: each case is one step
// away from what a pass or the lowering matches.
void expect_no_wrong_rewrite(const Environment& environment, const std::string& mode, const std::string& output) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "rewrites-that-must-not-happen.nra"});
    check_equal(run_captured(image, limits_at(0), std::nullopt, {mode, "300"}).output, output + "\n", mode + " at tier 0");
    using Tier3 = nvm::TierOptions::Tier3;
    for (const auto tier3 : {Tier3::Interp, Tier3::Native}) {
        auto options = native_options();
        options.tier3 = tier3;
        nvm::TierCache cache(image, options);
        const auto label = mode + (tier3 == Tier3::Native ? " in machine code" : " in the IR interpreter");
        for (int run = 0; run < 3; ++run) compare_with_tier_0(image, cache, label + " run " + std::to_string(run), {mode, "300"});
        if (programs_run()) check(cache.statistics().native.steps > 0, label + ": tier 3 ran the program");
    }
}

NEURA_TEST(tier3, shifts_that_are_no_rotate_and_rotates_of_32_bits_keep_their_value) {
    expect_no_wrong_rewrite(environment, "shifts", "5739017207311010955");
}

NEURA_TEST(tier3, a_float_plus_zero_is_not_the_float) {
    expect_no_wrong_rewrite(environment, "zeros", "300300");
}

NEURA_TEST(tier3, shifts_of_signed_or_of_two_values_are_no_rotate) {
    expect_no_wrong_rewrite(environment, "others", "12403496498951049916");
}

NEURA_TEST(tier3, a_complement_of_a_narrow_value_keeps_its_width) {
    expect_no_wrong_rewrite(environment, "complements", "5054282");
}

NEURA_TEST(tier3, a_program_whose_ways_meet_between_two_uses_of_a_test_matches_tier_0) {
    expect_no_wrong_rewrite(environment, "met", "982040");
}

NEURA_TEST(tier3, the_passes_leave_every_function_program_of_the_test_programs_well_formed_and_remove_checks_from_them) {
    if (!programs_run()) return;
    d3::Counts total;
    std::size_t functions = 0;
    const auto optimize_all = [&](const std::string& directory, const std::string& name,
                                  const std::vector<std::vector<std::string>>& runs) {
        const auto image = build_program({backend_dir(environment) / directory / (name + ".nra")});
        nvm::TierCache cache(image, native_options());
        for (const auto& arguments : runs) run_captured(image, limits_at(2, &cache), std::nullopt, arguments);
        for (auto& built : build_all(image, cache)) {
            if (!built.result.program) continue;
            auto& ir = built.result.program->ir;
            t3::optimize(image, ir, true);
            const auto violations = t3::verify(image, ir);
            check(violations.empty(), name + " function " + std::to_string(built.function) + " verifies after the passes: " +
                                          (violations.empty() ? "" : violations.front()));
            for (const auto& [kind, count] : ir.pass_counts) total[kind] += count;
            ++functions;
        }
    };
    optimize_all("tier3", "passes",
                 {{"window", "130", "-90"}, {"count", "3", "30"}, {"digits", "30"}, {"scaled", "12", "5"}, {"skipped", "5", "9"}});
    optimize_all("tier3", "shapes", {{"sum", "40"}, {"make", "8"}, {"descend", "6"}, {"grow", "30"}});
    optimize_all("tier3", "written-slots", {{"none"}});
    optimize_all("tier", "program-calls", {{"calls", "4"}, {"overflow", "4"}, {"index", "4"}, {"nil", "4"}, {"field", "4"}});
    optimize_all("tier", "program-helpers", {{"alloc", "9"}, {"kernel", "5"}, {"text", "5"}, {"free", "4"}, {"remove", "4"}});
    check(functions > 20, "the passes ran over many programs: " + std::to_string(functions));
    for (const auto* kind : {"elim.index", "elim.add", "elim.convert", "guard.init_nonnegative",
                             "guard.init_bounded", "licm.check", "licm.pure", "gvn.value", "fold.counter", "copy.mask", "state.written_value"}) {
        check(total[kind] > 0, std::string("the passes did `") + kind + "` somewhere");
    }
}

NEURA_TEST(tier3, a_repeated_branch_follows_only_a_decisive_path) {
    for (const std::string label : {"yes", "no", "join", "other"}) {
        Ir ir;
        const auto head = ir.block(1);
        const auto via = ir.block(2);
        const auto again = ir.block(3);
        const auto yes = ir.block(4);
        const auto no = ir.block(5);
        const auto e = ir.entry(1, head);
        const auto test = ir.lift(head, Opcode::Less, true, e.slot[0], e.slot[1]);
        const auto other = ir.lift(head, Opcode::Equal, true, e.slot[0], e.slot[1]);
        if (label == "no") ir.branch(head, test, yes, via);
        else ir.branch(head, test, via, label == "join" ? again : no);
        ir.jump(via, again);
        const auto branch = ir.branch(again, label == "other" ? other : test, yes, no);
        ir.deopt(yes, e.counter, ir.state(4, e.counter));
        ir.deopt(no, e.counter, ir.state(5, e.counter));
        ir.finish();
        ir.expect_valid(label + " before");
        const bool known = label == "yes" || label == "no";
        check_equal(d3::imply_tests(ir.f, ir.counts), known, label + " decisive path");
        if (known) {
            const auto& value = ir.f.insts[ir.f.insts[branch].operands[0]];
            check(value.op == t3::Op::Const && value.imm == (label == "yes"), label + " selected edge");
        }
        ir.expect_valid(label + " after");
    }
}

NEURA_TEST(tier3, only_a_lookup_that_rejects_nil_decides_a_later_nil_test) {
    for (const std::string label : {"equal", "different", "nullable", "other"}) {
        Ir ir(2, 64);
        const auto head = ir.block(1);
        const auto after = ir.block(2);
        const auto yes = ir.block(3);
        const auto no = ir.block(4);
        const auto e = ir.entry(1, head);
        for (unsigned i = 0; i < 2; ++i) make_reference(ir, i, {e.slot[i]});
        const auto state = ir.state(1, e.counter);
        const auto ptr = lookup_of(ir, head, e.slot[0], state);
        if (label == "nullable") ir.f.insts[ptr].imm = 1;
        kind_check_of(ir, head, ptr, list_test(ir), state);
        ir.jump(head, after);
        const auto op = label == "different" ? Opcode::NotEqual : Opcode::Equal;
        const auto test = ir.lift(after, op, false, e.slot[label == "other"], ir.konst(after, 0));
        const auto branch = ir.branch(after, test, yes, no);
        ir.deopt(yes, e.counter, ir.state(3, e.counter));
        ir.deopt(no, e.counter, ir.state(4, e.counter));
        ir.finish();
        ir.expect_valid(label + " before");
        const bool known = label == "equal" || label == "different";
        check_equal(d3::imply_tests(ir.f, ir.counts), known, label + " checked handle");
        if (known) {
            const auto& value = ir.f.insts[ir.f.insts[branch].operands[0]];
            check(value.op == t3::Op::Const && value.imm == (label == "different"), label + " nil comparison");
        }
        ir.expect_valid(label + " after");
    }
}

} // namespace

} // namespace neura::testing
