// The code generator of tier 3 (src/jit/tier3_native.hpp) on IR built by
// hand, run natively against a context whose helpers are the test's: each
// lifted operation, for every width class (1, 2, 8, 16, 17, 31, 32, 33, 63,
// 64), signed and unsigned, with operands that fit the width, operands with
// bits above it, and a constant second operand, on boundary values, against
// lift::evaluate: the same result, or a deoptimization exactly where
// evaluate's check fails; the forms whose check the passes removed, where
// evaluate does not fail. Floats computed with the hardware's NaN read as the
// reference's bits wherever their bits are read, and float comparisons that
// branch. Also the Budget's comparison, and code that is the same for the
// same IR. Part of the `jit` suite (backend-jit); it runs where
// tier 3 has a code generator (x86-64 Linux).
#include "backend/graph_test_support.hpp"

#include "jit/jit.hpp"
#include "jit/regalloc.hpp"
#include "jit/tier3_lower.hpp"
#include "jit/tier3_native.hpp"
#include "lift/evaluate.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier3.hpp"
#include "util/stack_bounds.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace neura::testing {
namespace {

namespace t3 = nvm::tier3;
using lift::Opcode;

// --- A context whose helpers record what native code asks ----------------------

struct Fake {
    std::vector<std::uint64_t> slots;
    std::vector<std::uint8_t> flags;
    std::uint32_t block = 0;
    std::vector<std::uint64_t> values;
    std::vector<std::uint64_t> constants;
    std::array<std::uint64_t, 2> globals{};
    std::array<std::uint8_t, 2> global_flags{};
    // What the endings recorded.
    std::uint32_t left_at = t3::none;
    std::uint64_t left_counter = 0;
    std::uint32_t deopt_state = t3::none;
    std::uint32_t deopt_reason = 0;
    std::uint64_t deopt_counter = 0;
    std::map<std::uint32_t, std::uint64_t> deopt_values;
    std::uint32_t evaluations = 0;
    std::vector<std::uint64_t> helper_slots;
    std::uint32_t helper_block = 0;
    std::uint64_t helper_counter = 0;
    // What the return helper was given (NVR 1.7): the value, the words after
    // it and their count, and C.
    std::uint64_t returned = 0;
    std::uint32_t returned_words = 0;
    std::vector<std::uint64_t> returned_extra;
    std::uint64_t returned_counter = 0;
};

Fake& fake_of(t3::Context* context) { return *static_cast<Fake*>(context->owner); }

std::uint64_t fake_leave(t3::Context* context, std::uint32_t block) {
    auto& fake = fake_of(context);
    fake.left_at = block;
    fake.left_counter = context->C;
    context->status = 0;
    return 0;
}

std::uint64_t fake_deoptimize(t3::Context* context, std::uint32_t state_id, std::uint32_t reason) {
    auto& fake = fake_of(context);
    const auto& state = context->program->ir.states[state_id];
    fake.deopt_state = state_id;
    fake.deopt_reason = reason;
    fake.deopt_counter = context->values[state.blocks];
    for (const auto& slot : state.slots) {
        if (slot.kind == t3::StateSlot::Kind::Value) {
            fake.deopt_values[static_cast<std::uint32_t>(slot.value)] = context->values[slot.value];
        }
    }
    context->status = 0;
    return 0;
}

std::uint64_t fake_evaluate(t3::Context* context, std::uint32_t inst, std::uint64_t a, std::uint64_t b) {
    auto& fake = fake_of(context);
    ++fake.evaluations;
    bool failed = false;
    const auto value = lift::evaluate(context->program->ir.insts[inst].lifted, a, b, failed);
    context->status = failed ? 1 : 0;
    return value;
}

[[noreturn]] void unexpected() {
    std::fprintf(stderr, "tier 3 native test: a helper the test does not provide was called\n");
    std::abort();
}
std::uint64_t fake_state(t3::Context*, std::uint32_t, const std::uint64_t*, std::uint32_t) { unexpected(); }
std::uint64_t fake_check_reference(t3::Context*, std::uint32_t, std::uint64_t) { unexpected(); }
std::uint64_t fake_call(t3::Context*, std::uint32_t, std::uint32_t, const std::uint64_t*, std::uint32_t) { unexpected(); }
std::uint64_t fake_return(t3::Context* context, std::uint64_t value, std::uint64_t blocks, std::uint32_t words) {
    auto& fake = fake_of(context);
    fake.returned = value;
    fake.returned_words = words;
    fake.returned_extra.assign(context->result_words, context->result_words + words);
    fake.returned_counter = blocks;
    context->C = blocks + 1;
    context->status = 0;
    return value;
}
// An R3 helper: it records the frame and the counter it is called with, and
// returns 1000 + its argument.
std::uint64_t fake_helper(t3::Context* context, std::uint32_t, const std::uint64_t* arguments, std::uint32_t count) {
    auto& fake = fake_of(context);
    fake.helper_slots.assign(context->slots, context->slots + fake.slots.size());
    fake.helper_block = *context->block;
    fake.helper_counter = context->C;
    context->status = 0;
    return 1000 + (count > 0 ? arguments[0] : 0);
}

// A native program from hand-built IR, or the reason there is none.
struct Compiled {
    std::unique_ptr<t3::Program> program;
    std::string failure;
    std::vector<std::uint8_t> bytes;
};

Compiled compile(t3::Function function) {
    Compiled compiled;
    compiled.program = std::make_unique<t3::Program>();
    compiled.program->ir = std::move(function);
    auto generated = jit::native::generate(compiled.program->ir, true);
    if (!generated.failure.empty()) {
        compiled.failure = generated.failure;
        compiled.program.reset();
        return compiled;
    }
    compiled.bytes = generated.code.bytes;
    compiled.program->machine = jit::Program::load(generated.code.bytes, compiled.failure);
    if (!compiled.program->machine) {
        compiled.program.reset();
        return compiled;
    }
    compiled.program->entry_code = generated.code.entries;
    compiled.program->trampoline = generated.code.trampoline;
    compiled.program->lazy_entries =
        std::make_unique<t3::Program::LazyEntry[]>(compiled.program->entry_code.size());
    return compiled;
}

// Runs entry 0 of `program` on a frame of `slots` (every flag clear).
Fake run_with_context(t3::Context& c, const t3::Program& program, const std::vector<std::uint64_t>& slots,
                      std::uint64_t room = ~std::uint64_t{0}, std::uint64_t extra_result = 0) {
    Fake fake;
    fake.slots = slots;
    fake.flags.assign(slots.size(), 0);
    fake.values.assign(program.ir.insts.size(), 0xDEADBEEFDEADBEEFULL);
    fake.constants = {0x1234, 0xFFFFFFFFFFFFFFFFULL};
    c.owner = &fake;
    c.C = 0;
    c.room = room;
    c.result_words[0] = extra_result;
    c.slots = fake.slots.data();
    c.flags = fake.flags.data();
    // The flags and the arena's end as native frames reach them
    // (t3::Context::flag_bias).
    c.flag_bias = reinterpret_cast<std::intptr_t>(c.flags) - static_cast<std::intptr_t>(
                      reinterpret_cast<std::uintptr_t>(c.slots) >> 3);
    c.slot_end = c.slots + fake.slots.size();
    c.block = &fake.block;
    c.program = &program;
    c.values = fake.values.data();
    c.run_constants = fake.constants.data();
    c.native_depth = 1;
    c.globals = fake.globals.data();
    c.global_initialized = fake.global_flags.data();
    c.functions = {&fake_state, &fake_check_reference, &fake_helper,     &fake_call,
                   &fake_return, &fake_leave,          &fake_deoptimize, &fake_evaluate,
                   nullptr};
    t3::EntryWork work;
    program.enter(c, program.entry(nvr::Image{}, 0, work).address, util::stack_bounds::chain_floor());
    return fake;
}

Fake run(const t3::Program& program, const std::vector<std::uint64_t>& slots, std::uint64_t room = ~std::uint64_t{0},
         std::uint64_t extra_result = 0) {
    t3::Context c;
    return run_with_context(c, program, slots, room, extra_result);
}

// --- Hand-built IR -------------------------------------------------------------------

struct Builder {
    t3::Function f;

    explicit Builder(std::uint32_t slots) {
        f.slot_count = slots;
        f.slot_types.assign(slots, {t3::Type::Int, 64});
        f.function = 0;
        f.blocks.resize(2);
        f.blocks[0].entry = 0;
        f.entries.push_back({0, 0});
        f.blocks[0].succs = {1};
        f.blocks[1].preds = {0};
        // Value 0 is a placeholder, as the builder makes it.
        add(0, {});
    }

    std::uint32_t add(std::uint32_t block, t3::Inst in) {
        const auto id = static_cast<std::uint32_t>(f.insts.size());
        f.insts.push_back(std::move(in));
        if (id != 0) f.blocks[block].insts.push_back(id);
        return id;
    }

    std::uint32_t value(std::uint32_t block, t3::Op op, unsigned width, std::uint64_t imm = 0,
                        std::uint32_t a = t3::none) {
        t3::Inst in;
        in.op = op;
        in.type = {t3::Type::Int, static_cast<std::uint8_t>(width)};
        in.imm = imm;
        in.operands[0] = a;
        return add(block, std::move(in));
    }

    // A state with every slot unchanged and `blocks` as C, at `block`.
    std::uint32_t state(std::uint32_t blocks, std::uint32_t block) {
        t3::FrameState s;
        s.function = 0;
        s.block = block;
        s.slots.resize(f.slot_count);
        s.flags.resize(f.slot_count);
        s.blocks = blocks;
        f.states.push_back(std::move(s));
        return static_cast<std::uint32_t>(f.states.size() - 1);
    }
};

unsigned bits_of(std::uint64_t value) {
    unsigned bits = 0;
    while (bits < 64 && (value >> bits) != 0) ++bits;
    return bits;
}

// How the operands of a test reach the operation.
enum class Operands { Fitting, Wide, ConstantB, WideConstantB };

const char* name_of(Operands mode) {
    switch (mode) {
    case Operands::Fitting: return "fitting";
    case Operands::Wide: return "wide";
    case Operands::WideConstantB: return "wide, constant";
    default: return "constant";
    }
}

// entry: a = slot 0, b = slot 1 (or the constant), C; then block 1:
//   r = Lift(instruction) a, b (checked when it can fail, unless `unchecked`:
//   the form the passes make where they proved that it does not; state:
//   block 3's entry)
//   C + 1; WriteBack slot 2 = r (flag set, block 3); Leave at block 9.
t3::Function lift_function(const lift::Instruction& instruction, unsigned a_width, unsigned b_width, bool constant_b,
                           std::uint64_t b_value, bool unchecked = false) {
    Builder b(3);
    const auto arity = jit::native::lift_arity(instruction);
    const auto a = arity >= 1 ? b.value(0, t3::Op::EntryLoad, a_width, 0) : t3::none;
    std::uint32_t second = t3::none;
    if (arity >= 2 && !constant_b) second = b.value(0, t3::Op::EntryLoad, b_width, 1);
    const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
    b.f.insts[c].type = {t3::Type::Int, 64};
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    if (arity >= 2 && constant_b) second = b.value(1, t3::Op::Const, std::max(1U, bits_of(b_value)), b_value);
    const bool fails = instruction.op == Opcode::Add || instruction.op == Opcode::Subtract ||
                       instruction.op == Opcode::Negate || instruction.op == Opcode::Multiply ||
                       instruction.op == Opcode::Divide || instruction.op == Opcode::Remainder ||
                       instruction.op == Opcode::ShiftLeft || instruction.op == Opcode::ShiftRight ||
                       instruction.op == Opcode::Index || instruction.op == Opcode::ConvertInteger ||
                       instruction.op == Opcode::FloatToInteger;
    t3::Inst lift;
    lift.op = t3::Op::Lift;
    lift.lifted = instruction;
    lift.type = {t3::Type::Int, 64};
    lift.operands[0] = a;
    lift.operands[1] = second;
    if (fails && !unchecked) {
        lift.flags = t3::Checked;
        lift.state = b.state(c, 3);
    }
    const auto r = b.add(1, lift);
    const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
    const auto commit = b.state(c1, 3);
    b.f.states[commit].slots[2] = {t3::StateSlot::Kind::Value, r};
    b.f.states[commit].flags[2] = {t3::StateFlag::Kind::One, 0};
    t3::Inst back;
    back.op = t3::Op::WriteBack;
    back.flags = t3::Effect;
    back.state = commit;
    b.add(1, back);
    t3::Inst leave;
    leave.op = t3::Op::Leave;
    leave.operands[0] = c1;
    leave.imm = 9;
    b.add(1, leave);
    return std::move(b.f);
}

std::vector<std::uint64_t> boundary_values(unsigned w, bool wide) {
    const auto m = lift::mask_of(w);
    const auto s = std::uint64_t{1} << (w - 1);
    std::set<std::uint64_t> values{0, 1, 2, 3, 5, m, m - 1, m >> 1, s, s - 1, s + 1, m / 3, (m / 3) * 2 + 1};
    if (wide) {
        for (const std::uint64_t v : std::initializer_list<std::uint64_t>{
                 m + 1, m + 2, ~std::uint64_t{0}, std::uint64_t{1} << 63, (std::uint64_t{1} << 63) - 1, m << 1,
                 0x5555555555555555ULL, 0xAAAAAAAAAAAAAAAAULL, s | (m + 1)}) {
            values.insert(v);
        }
    }
    std::vector<std::uint64_t> out;
    for (const auto v : values) out.push_back(wide ? v : v & m);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

struct Tally {
    std::size_t cases = 0;
    std::size_t deopts = 0;
    std::size_t failures = 0;
    std::string first;
};

// An unchecked operation runs only on operands for which evaluate reports
// no failure (the passes' proof), so `unchecked` skips the others.
void compare_case(const t3::Program& program, const lift::Instruction& instruction, std::uint64_t a, std::uint64_t b,
                  bool constant_b, Tally& tally, const std::string& label, bool unchecked = false) {
    bool failed = false;
    const auto expected = lift::evaluate(instruction, a, b, failed);
    if (failed && unchecked) return;
    const auto fake = run(program, {a, constant_b ? 0 : b, 0x77});
    ++tally.cases;
    std::string problem;
    if (failed) {
        ++tally.deopts;
        if (fake.deopt_state == t3::none) problem = "no deoptimization where evaluate fails";
        else if (fake.deopt_reason != static_cast<std::uint32_t>(t3::Reason::Checks)) problem = "the wrong reason";
        else if (fake.deopt_counter != 0) problem = "the stub stored the wrong counter";
        else if (fake.slots[2] != 0x77 || fake.flags[2] != 0) problem = "the frame was written before the check";
    } else if (fake.left_at != 9) {
        problem = "no Leave where evaluate succeeds";
    } else if (fake.slots[2] != expected) {
        problem = "result " + std::to_string(fake.slots[2]) + ", evaluate gives " + std::to_string(expected);
    } else if (fake.flags[2] != 1 || fake.block != 3 || fake.left_counter != 1) {
        problem = "the write-back or the counter";
    } else if (fake.slots[0] != a) {
        problem = "an operand slot changed";
    }
    if (!problem.empty()) {
        if (tally.failures == 0) {
            tally.first = label + " a=" + std::to_string(a) + " b=" + std::to_string(b) + ": " + problem;
        }
        ++tally.failures;
    }
}

// Every pair of boundary values for `instruction`, in each operand mode. A
// constant beside a wide operand is one of the width itself.
void sweep(const lift::Instruction& instruction, const std::vector<std::uint64_t>& b_values_extra, Tally& tally,
           const std::string& label, bool unchecked = false) {
    const unsigned w = instruction.width;
    for (const auto mode : {Operands::Fitting, Operands::Wide, Operands::ConstantB, Operands::WideConstantB}) {
        const bool wide = mode == Operands::Wide || mode == Operands::WideConstantB;
        const bool constant = mode == Operands::ConstantB || mode == Operands::WideConstantB;
        if (wide && w == 64) continue;
        if (constant && jit::native::lift_arity(instruction) < 2) continue;
        const bool wide_b = wide && !constant;
        const auto a_values = boundary_values(w, wide);
        auto b_values = boundary_values(w, wide_b);
        for (const auto v : b_values_extra) b_values.push_back(wide_b ? v : v & lift::mask_of(w));
        const unsigned operand_width = wide ? 64 : w;
        const auto here = label + " (" + name_of(mode) + ")";
        if (constant) {
            for (const auto b : b_values) {
                const auto compiled =
                    compile(lift_function(instruction, operand_width, operand_width, true, b, unchecked));
                check(compiled.program != nullptr, here + " compiles: " + compiled.failure);
                for (const auto a : a_values) {
                    compare_case(*compiled.program, instruction, a, b, true, tally, here, unchecked);
                }
                // The multiples of a divisor nearest 0, where a quotient
                // changes, on both sides.
                if (instruction.op != Opcode::Divide && instruction.op != Opcode::Remainder) continue;
                for (const auto a : {b - 1, b, b + 1, 0 - b, 1 - b, 0 - b - 1}) {
                    compare_case(*compiled.program, instruction, wide ? a : a & lift::mask_of(w), b, true, tally, here, unchecked);
                }
            }
            continue;
        }
        const auto compiled = compile(lift_function(instruction, operand_width, operand_width, false, 0, unchecked));
        check(compiled.program != nullptr, here + " compiles: " + compiled.failure);
        for (const auto a : a_values) {
            for (const auto b : b_values) {
                compare_case(*compiled.program, instruction, a, b, false, tally, here, unchecked);
            }
        }
    }
}

bool native_runs() { return jit::native::supported(); }

constexpr unsigned widths[] = {1, 2, 8, 16, 17, 31, 32, 33, 63, 64};

} // namespace

NEURA_TEST(jit, tier_3_checked_unsigned_constant_products_stop_at_the_last_fitting_input) {
    if (!native_runs()) return;
    Tally tally;
    for (unsigned w = 2; w <= 32; ++w) {
        lift::Instruction in;
        in.op = Opcode::Multiply;
        in.width = static_cast<std::uint8_t>(w);
        in.is_signed = false;
        const auto mask = lift::mask_of(w);
        for (const auto b : std::array<std::uint64_t, 5>{2, 3, 10, (mask >> 1) + 1, mask}) {
            if (b > mask) continue;
            const auto compiled = compile(lift_function(in, w, w, true, b));
            check(compiled.program != nullptr, "constant product compiles: " + compiled.failure);
            const auto limit = mask / b;
            for (const auto a : {limit - 1, limit, limit + 1, mask}) {
                compare_case(*compiled.program, in, a, b, true, tally, "checked uint" + std::to_string(w) + " product");
            }
        }
    }
    check(tally.failures == 0, std::to_string(tally.failures) + " of " + std::to_string(tally.cases) + " constant products differ");
}

NEURA_TEST(jit, tier_3_checked_integer_operations_match_evaluate_at_every_width_class) {
    if (!native_runs()) return;
    Tally tally;
    for (const auto op : {Opcode::Add, Opcode::Subtract, Opcode::Multiply, Opcode::Negate, Opcode::Divide,
                          Opcode::Remainder, Opcode::ShiftLeft, Opcode::ShiftRight, Opcode::Index}) {
        for (const auto w : widths) {
            for (const bool is_signed : {false, true}) {
                lift::Instruction in;
                in.op = op;
                in.width = static_cast<std::uint8_t>(w);
                in.is_signed = is_signed;
                std::vector<std::uint64_t> extra;
                if (op == Opcode::ShiftLeft || op == Opcode::ShiftRight) {
                    extra = {w - 1U, w, w + 1U, 63, 64, 65, std::uint64_t{1} << 63};
                }
                if (op == Opcode::Divide || op == Opcode::Remainder) {
                    // Powers of two, and their neighbours, as constant
                    // divisors.
                    for (unsigned k = 2; k + 1 < w; k += (w > 16 ? 7 : 1)) {
                        extra.push_back(std::uint64_t{1} << k);
                        extra.push_back((std::uint64_t{1} << k) + 1);
                    }
                    extra.push_back(std::uint64_t{1} << (w - 2 < 64 ? w - 2 : 0));
                    // A 64-bit remainder masks with an immediate up to 2^30.
                    if (w == 64) {
                        for (const unsigned k : {31U, 32U, 33U}) extra.push_back(std::uint64_t{1} << k);
                    }
                }
                sweep(in, extra, tally,
                      std::string(op == Opcode::Add ? "add" : op == Opcode::Subtract ? "subtract"
                                  : op == Opcode::Multiply                           ? "multiply"
                                  : op == Opcode::Negate                             ? "negate"
                                  : op == Opcode::Divide                             ? "divide"
                                  : op == Opcode::Remainder                          ? "remainder"
                                  : op == Opcode::ShiftLeft                          ? "shift left"
                                  : op == Opcode::ShiftRight                         ? "shift right"
                                                                                     : "index") +
                          (is_signed ? " signed " : " unsigned ") + std::to_string(w));
            }
        }
    }
    for (const auto w : widths) {
        for (const auto to : widths) {
            for (const bool is_signed : {false, true}) {
                for (const bool to_signed : {false, true}) {
                    lift::Instruction in;
                    in.op = Opcode::ConvertInteger;
                    in.width = static_cast<std::uint8_t>(w);
                    in.is_signed = is_signed;
                    in.to_width = static_cast<std::uint8_t>(to);
                    in.to_signed = to_signed;
                    sweep(in, {}, tally,
                          "convert " + std::to_string(w) + (is_signed ? "s" : "u") + " to " + std::to_string(to) +
                              (to_signed ? "s" : "u"));
                }
            }
        }
    }
    check(tally.failures == 0, std::to_string(tally.failures) + " of " + std::to_string(tally.cases) +
                                   " cases differ; the first: " + tally.first);
    check(tally.deopts > 1000 && tally.cases > 100000,
          "the sweep reaches failures and successes (" + std::to_string(tally.deopts) + " of " +
              std::to_string(tally.cases) + ")");
}

NEURA_TEST(jit, tier_3_unchecked_integer_operations_match_evaluate_at_every_width_class) {
    if (!native_runs()) return;
    Tally tally;
    for (const auto op : {Opcode::AddWrapping, Opcode::SubtractWrapping, Opcode::Equal, Opcode::NotEqual, Opcode::Less,
                          Opcode::LessEqual, Opcode::Greater, Opcode::GreaterEqual, Opcode::And, Opcode::Or,
                          Opcode::Not, Opcode::BitAnd, Opcode::BitOr, Opcode::BitXor, Opcode::BitNot,
                          Opcode::ValueHash}) {
        for (const auto w : widths) {
            for (const bool is_signed : {false, true}) {
                lift::Instruction in;
                in.op = op;
                in.width = static_cast<std::uint8_t>(w);
                in.is_signed = is_signed;
                sweep(in, {}, tally,
                      "op " + std::to_string(static_cast<int>(op)) + (is_signed ? " signed " : " unsigned ") +
                          std::to_string(w));
            }
        }
    }
    check(tally.failures == 0, std::to_string(tally.failures) + " of " + std::to_string(tally.cases) +
                                   " cases differ; the first: " + tally.first);
}

// The operations whose check the passes removed (a Multiply, Negate, Divide,
// Remainder, ShiftLeft, ShiftRight, Index or ConvertInteger with no Checked
// flag and no state) compute evaluate's result, operands with bits above
// the width included, wherever evaluate reports no failure.
NEURA_TEST(jit, tier_3_operations_whose_checks_the_passes_removed_match_evaluate) {
    if (!native_runs()) return;
    Tally tally;
    for (const auto op : {Opcode::Multiply, Opcode::Negate, Opcode::Divide, Opcode::Remainder, Opcode::ShiftLeft,
                          Opcode::ShiftRight, Opcode::Index}) {
        for (const auto w : widths) {
            for (const bool is_signed : {false, true}) {
                lift::Instruction in;
                in.op = op;
                in.width = static_cast<std::uint8_t>(w);
                in.is_signed = is_signed;
                std::vector<std::uint64_t> extra;
                if (op == Opcode::ShiftLeft || op == Opcode::ShiftRight) extra = {w - 1U, w / 2};
                if (op == Opcode::Divide || op == Opcode::Remainder) {
                    for (unsigned k = 2; k + 1 < w; k += (w > 16 ? 7 : 1)) {
                        extra.push_back(std::uint64_t{1} << k);
                        extra.push_back((std::uint64_t{1} << k) + 1);
                    }
                }
                sweep(in, extra, tally,
                      "unchecked op " + std::to_string(static_cast<int>(op)) + (is_signed ? " signed " : " unsigned ") +
                          std::to_string(w),
                      true);
            }
        }
    }
    for (const auto w : widths) {
        for (const auto to : widths) {
            for (const bool is_signed : {false, true}) {
                for (const bool to_signed : {false, true}) {
                    lift::Instruction in;
                    in.op = Opcode::ConvertInteger;
                    in.width = static_cast<std::uint8_t>(w);
                    in.is_signed = is_signed;
                    in.to_width = static_cast<std::uint8_t>(to);
                    in.to_signed = to_signed;
                    sweep(in, {}, tally,
                          "unchecked convert " + std::to_string(w) + (is_signed ? "s" : "u") + " to " +
                              std::to_string(to) + (to_signed ? "s" : "u"),
                          true);
                }
            }
        }
    }
    check(tally.failures == 0, std::to_string(tally.failures) + " of " + std::to_string(tally.cases) +
                                   " cases differ; the first: " + tally.first);
    check(tally.cases > 100000, "the sweep runs (" + std::to_string(tally.cases) + " cases)");
}

// A quotient by a constant through one product of 64 bits (ShortReciprocal):
// a multiplier that is off shows first beside a divisor's largest multiples.
NEURA_TEST(jit, tier_3_a_division_by_a_constant_matches_evaluate_beside_the_multiples_of_the_divisor) {
    if (!native_runs()) return;
    Tally tally;
    std::size_t made_short = 0;
    std::size_t made_long = 0;
    std::uint64_t random = 7;
    const auto next = [&random] {
        random = random * 6364136223846793005ULL + 1442695040888963407ULL;
        return random >> 32;
    };
    for (const unsigned w : {8U, 17U, 31U, 32U, 33U}) {
        for (const bool is_signed : {false, true}) {
            const auto most = is_signed ? lift::mask_of(w - 1) : lift::mask_of(w);
            std::set<std::uint64_t> divisors{3, 5, 6, 7, 9, 10, 11, 25, 60, 100, 125, 251, 641, 1000, 10000, 65535, 65537, 1000000, 1000000007,
                                             most, most - 1, most / 2, most / 2 + 2, most / 3};
            for (unsigned i = 0; i < 40; ++i) divisors.insert(3 + next() % (std::uint64_t{1} << (2 + i % (w - 2))));
            for (const auto d : divisors) {
                if (d < 3 || d > most) continue;
                std::vector<std::uint64_t> values{0, 1, d - 1, d, d + 1, most, most - 1, most / 2, most / 2 + 1};
                for (const auto multiple : {most / d, most / d - 1, most / d / 2, next() % (most / d + 1)}) {
                    for (const auto x : {multiple * d - 1, multiple * d, multiple * d + 1, multiple * d + d - 1}) {
                        if (multiple <= most / d && x <= most) values.push_back(x);
                    }
                }
                if (is_signed) {
                    for (std::size_t i = 0, n = values.size(); i < n; ++i) values.push_back((~values[i] + 1) & lift::mask_of(w));
                    values.push_back(most + 1);
                }
                for (const auto op : {Opcode::Divide, Opcode::Remainder}) {
                    lift::Instruction in;
                    in.op = op;
                    in.width = static_cast<std::uint8_t>(w);
                    in.is_signed = is_signed;
                    for (const bool wide : {false, true}) {
                        jit::native::Step step{};
                        step.b_constant = true;
                        step.b_value = d;
                        step.a_width = static_cast<std::uint8_t>(wide ? 64 : w);
                        (jit::native::short_reciprocal(in, step) ? made_short : made_long) += 1;
                        const auto compiled = compile(lift_function(in, wide ? 64 : w, w, true, d, true));
                        check(compiled.program != nullptr, "a division by a constant compiles: " + compiled.failure);
                        for (const auto x : values) {
                            const auto label = std::string(op == Opcode::Divide ? "divide " : "remainder ") + std::to_string(w) +
                                               (is_signed ? "s" : "u") + (wide ? " wide" : "");
                            compare_case(*compiled.program, in, x, d, true, tally, label, true);
                            // Bits above the width count, signed or not.
                            if (wide && w < 64) {
                                compare_case(*compiled.program, in, x | next() << w, d, true, tally, label + " with upper bits", true);
                            }
                        }
                    }
                }
            }
        }
    }
    check(tally.failures == 0, std::to_string(tally.failures) + " of " + std::to_string(tally.cases) +
                                   " cases differ; the first: " + tally.first);
    check(made_short > 100 && made_long > 100, "both forms are made (" + std::to_string(made_short) + " short, " +
                                                   std::to_string(made_long) + " other)");
}

NEURA_TEST(jit, tier_3_float_operations_match_evaluate_bit_for_bit) {
    if (!native_runs()) return;
    Tally tally;
    const std::vector<std::uint64_t> doubles{0,
                                             0x8000000000000000ULL,
                                             0x3FF0000000000000ULL,
                                             0xBFF0000000000000ULL,
                                             0x7FF0000000000000ULL,
                                             0xFFF0000000000000ULL,
                                             0x7FF8000000000000ULL,
                                             0xFFF8000000000001ULL,
                                             0x7FF0000000000001ULL,
                                             0x0000000000000001ULL,
                                             0x000FFFFFFFFFFFFFULL,
                                             0x43E0000000000000ULL,
                                             0xC3E0000000000000ULL,
                                             0x43F0000000000000ULL,
                                             0x41DFFFFFFFC00000ULL,
                                             0xC1E0000000000000ULL,
                                             0x4415AF1D78B58C40ULL,
                                             0x3FE5555555555555ULL};
    const std::vector<std::uint64_t> singles{0,          0x80000000, 0x3F800000, 0xBF800000, 0x7F800000,
                                             0xFF800000, 0x7FC00000, 0xFFC00001, 0x7F800001, 0x00000001,
                                             0x007FFFFF, 0x5F000000, 0xDF000000, 0x4F000000, 0xCF000000,
                                             0x3EAAAAAB, 0x7F7FFFFF};
    for (const auto format : {lift::FloatType::Binary32, lift::FloatType::Binary64}) {
        const auto& values = format == lift::FloatType::Binary64 ? doubles : singles;
        const unsigned width = format == lift::FloatType::Binary64 ? 64 : 32;
        for (const auto op : {Opcode::FloatAdd, Opcode::FloatSubtract, Opcode::FloatMultiply, Opcode::FloatDivide,
                              Opcode::FloatEqual, Opcode::FloatNotEqual, Opcode::FloatLess, Opcode::FloatLessEqual,
                              Opcode::FloatGreater, Opcode::FloatGreaterEqual, Opcode::FloatNegate,
                              Opcode::FloatConvert, Opcode::FloatToInteger}) {
            std::vector<lift::Instruction> forms;
            lift::Instruction in;
            in.op = op;
            in.width = static_cast<std::uint8_t>(width);
            in.format = format;
            if (op == Opcode::FloatConvert) {
                in.to_format = format == lift::FloatType::Binary64 ? lift::FloatType::Binary32 : lift::FloatType::Binary64;
                forms.push_back(in);
                in.to_format = format;
                forms.push_back(in);
            } else if (op == Opcode::FloatToInteger) {
                for (const auto to : widths) {
                    for (const bool to_signed : {false, true}) {
                        in.to_width = static_cast<std::uint8_t>(to);
                        in.to_signed = to_signed;
                        forms.push_back(in);
                    }
                }
            } else {
                forms.push_back(in);
            }
            for (const auto& form : forms) {
                const auto compiled = compile(lift_function(form, width, width, false, 0));
                check(compiled.program != nullptr, "a float operation compiles: " + compiled.failure);
                for (const auto a : values) {
                    for (const auto b : values) {
                        compare_case(*compiled.program, form, a, b, false, tally,
                                     "float op " + std::to_string(static_cast<int>(op)) + " width " +
                                         std::to_string(width) + " to " + std::to_string(form.to_width));
                    }
                }
            }
        }
        // From integers of every width, signed and unsigned.
        for (const auto w : widths) {
            for (const bool is_signed : {false, true}) {
                lift::Instruction in;
                in.op = Opcode::FloatFromInteger;
                in.width = static_cast<std::uint8_t>(w);
                in.is_signed = is_signed;
                in.to_format = format;
                sweep(in, {}, tally, "float from integer " + std::to_string(w));
            }
        }
    }
    check(tally.failures == 0, std::to_string(tally.failures) + " of " + std::to_string(tally.cases) +
                                   " cases differ; the first: " + tally.first);
}

// A binary32 or binary64 sum of two slots computed with the hardware's NaN
// (Deferred, after tier3::place_canons), read by an integer operation on its
// bits (a shift: to_bits), by abs (a BitAnd with the magnitude mask), by a
// write of the frame, and through a negation; and a square root. Each result
// written back must be the reference's bits: lift::evaluate on the canonical
// sum, and the correctly rounded root with the canonical NaN.
NEURA_TEST(jit, tier_3_deferred_floats_are_canonical_wherever_their_bits_are_read) {
    if (!native_runs()) return;
    enum class Use { Bits, Abs, Frame, Negate, Root };
    Tally tally;
    const std::vector<std::uint64_t> doubles{0,
                                             0x8000000000000000ULL,
                                             0x3FF0000000000000ULL,
                                             0xC000000000000000ULL,
                                             0x7FF0000000000000ULL,
                                             0xFFF0000000000000ULL,
                                             0x7FF8000000000000ULL,
                                             0xFFF8000000000001ULL,
                                             0x7FF0000000000001ULL,
                                             0xFFFFFFFFFFFFFFFFULL,
                                             0x0000000000000001ULL,
                                             0x000FFFFFFFFFFFFFULL};
    const std::vector<std::uint64_t> singles{0,          0x80000000, 0x3F800000, 0xC0000000, 0x7F800000, 0xFF800000,
                                             0x7FC00000, 0xFFC00001, 0x7F800001, 0xFFFFFFFF, 0x00000001, 0x007FFFFF};
    for (const auto format : {lift::FloatType::Binary32, lift::FloatType::Binary64}) {
        const bool dbl = format == lift::FloatType::Binary64;
        const unsigned width = dbl ? 64 : 32;
        const t3::ValueType type{dbl ? t3::Type::F64 : t3::Type::F32, static_cast<std::uint8_t>(width)};
        const auto& values = dbl ? doubles : singles;
        for (const auto use : {Use::Bits, Use::Abs, Use::Frame, Use::Negate, Use::Root}) {
            if (use == Use::Root && !dbl) continue;
            Builder b(3);
            b.f.slot_types.assign(3, type);
            const auto x = b.value(0, t3::Op::EntryLoad, width, 0);
            const auto y = b.value(0, t3::Op::EntryLoad, width, 1);
            b.f.insts[x].type = b.f.insts[y].type = type;
            const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
            t3::Inst jump;
            jump.op = t3::Op::Jump;
            b.add(0, jump);
            lift::Instruction add;
            add.op = Opcode::FloatAdd;
            add.width = static_cast<std::uint8_t>(width);
            add.format = format;
            t3::Inst sum;
            sum.op = t3::Op::Lift;
            sum.lifted = add;
            sum.type = type;
            sum.operands[0] = x;
            sum.operands[1] = y;
            const auto s = b.add(1, sum);
            lift::Instruction read;
            read.width = static_cast<std::uint8_t>(width);
            t3::Inst result;
            result.op = t3::Op::Lift;
            result.operands[0] = s;
            switch (use) {
            case Use::Bits:
                read.op = Opcode::ShiftRight;
                result.operands[1] = b.value(1, t3::Op::Const, 1, 1);
                result.type = {t3::Type::Int, static_cast<std::uint8_t>(width)};
                break;
            case Use::Abs:
                read.op = Opcode::BitAnd;
                result.operands[1] = b.value(1, t3::Op::Const, width - 1, dbl ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL);
                result.type = {t3::Type::Int, static_cast<std::uint8_t>(width)};
                break;
            case Use::Negate:
                read.op = Opcode::FloatNegate;
                read.format = format;
                result.type = type;
                break;
            case Use::Root:
                result.op = t3::Op::Sqrt;
                result.operands[0] = x;
                result.type = type;
                break;
            case Use::Frame: break;
            }
            result.lifted = read;
            const auto r = use == Use::Frame ? s : b.add(1, result);
            const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
            const auto commit = b.state(c1, 3);
            b.f.states[commit].slots[2] = {t3::StateSlot::Kind::Value, r};
            b.f.states[commit].flags[2] = {t3::StateFlag::Kind::One, 0};
            t3::Inst back;
            back.op = t3::Op::WriteBack;
            back.flags = t3::Effect;
            back.state = commit;
            b.add(1, back);
            t3::Inst leave;
            leave.op = t3::Op::Leave;
            leave.operands[0] = c1;
            leave.imm = 9;
            b.add(1, leave);
            const nvr::Image image;
            t3::place_canons(image, b.f, false);
            const auto compiled = compile(std::move(b.f));
            check(compiled.program != nullptr, "the function compiles: " + compiled.failure);
            if (!compiled.program) continue;
            for (const auto a : values) {
                for (const auto other : values) {
                    bool failed = false;
                    const auto canonical = lift::evaluate(add, a, other, failed);
                    std::uint64_t expected = canonical;
                    switch (use) {
                    case Use::Bits: expected = canonical >> 1; break;
                    case Use::Abs: expected = canonical & (dbl ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL); break;
                    case Use::Negate: expected = lift::evaluate(read, canonical, 0, failed); break;
                    case Use::Root: {
                        double v = 0;
                        std::memcpy(&v, &a, 8);
                        const double root = std::sqrt(v);
                        std::memcpy(&expected, &root, 8);
                        expected = t3::canonical_nan(expected, 64);
                        break;
                    }
                    case Use::Frame: break;
                    }
                    const auto fake = run(*compiled.program, {a, other, 0x77});
                    ++tally.cases;
                    if (fake.left_at != 9 || fake.slots[2] != expected) {
                        if (tally.failures == 0) {
                            tally.first = "use " + std::to_string(static_cast<int>(use)) + " width " +
                                          std::to_string(width) + " a=" + std::to_string(a) +
                                          " b=" + std::to_string(other) + ": result " + std::to_string(fake.slots[2]) +
                                          ", expected " + std::to_string(expected);
                        }
                        ++tally.failures;
                    }
                }
            }
        }
    }
    check(tally.failures == 0, std::to_string(tally.failures) + " of " + std::to_string(tally.cases) +
                                   " cases differ; the first: " + tally.first);
}

// Check the producer used to choose direct storage, on compiler output.
NEURA_TEST(jit, tier_3_packed_float_stores_require_a_narrow_producer) {
    if (!native_runs()) return;
    const auto image = build_program({environment.source_dir / "tests" / "jit" / "packed-float-stores.nra"});
    nvm::RunLimits limits;
    limits.tier = 0;
    const auto expected = run_captured(image, limits);
    check(expected.result.completed && expected.result.status == 0, "the reference run completed");

    nvm::TierOptions options;
    options.hint_after = options.search_after = options.region_after = options.native_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = nvm::TierOptions::Tier3::Native;
    nvm::TierCache cache(image, options);
    limits.tier = 2;
    limits.tier_cache = &cache;
    for (unsigned i = 0; i < 3; ++i) {
        const auto actual = run_captured(image, limits);
        check_same_run(actual.result, expected.result, "packing binary32 stores");
        check_equal(actual.output, expected.output, "binary32 stored bits");
    }
    check(cache.statistics().native.entered > 0, "a native program ran");
    bool numeric = false;
    bool raw = false;
    for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
        const auto* region = cache.program(function, 0).region;
        if (!region) continue;
        const auto built = t3::build(image, *region, true);
        if (!built.program) continue;
        const auto& ir = built.program->ir;
        for (const auto& in : ir.insts) {
            if (in.op == t3::Op::StoreElement && in.imm == 4) {
                const auto& value = ir.insts.at(in.operands[3]);
                if (value.type.type == t3::Type::F32 && value.op == t3::Op::Lift &&
                    value.lifted.op == Opcode::FloatAdd) numeric = true;
            }
            if (in.op == t3::Op::Widen) {
                const auto& value = ir.insts.at(in.operands[2]);
                if (value.type.type == t3::Type::F32 && value.op == t3::Op::LoadElement) raw = true;
            }
        }
    }
    check(numeric, "a rounded binary32 sum stores directly into a four-byte element");
    check(raw, "a binary32 array word can still ask the heap to widen");
}

// The native constructor can fold the first stores, including stores of
// zero, into the allocation's mask. Exercise both ways of publishing it.
NEURA_TEST(jit, tier_3_constructor_flags_span_the_header_and_the_first_extra_word) {
    if (!native_runs()) return;
    using H = nvm::Heap;
    constexpr std::uint32_t fields = 31;
    // The second order folds a flag of the extra word with those of the header.
    for (const auto& order : {std::array{0U, 15U, 16U, 30U}, std::array{30U, 0U, 15U, 16U}}) {
    Builder b(1);
    const auto counter = b.value(0, t3::Op::EntryCounter, 64);
    const auto zero = b.value(0, t3::Op::Const, 64, 0);
    const auto word = b.value(0, t3::Op::Const, 64, 42);
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    nvr::Exit exit;
    exit.immediate = 7;
    b.f.exits.push_back(&exit);
    t3::Inst make;
    make.op = t3::Op::AllocObject;
    make.type = {t3::Type::Ref, 64};
    make.flags = t3::Effect;
    make.imm = fields;
    make.aux = 0;
    make.operands[0] = counter;
    make.state = b.state(counter, 0);
    const auto handle = b.add(1, make);
    t3::Inst lookup;
    lookup.op = t3::Op::Lookup;
    lookup.type = {t3::Type::Ptr, 0};
    lookup.flags = t3::Checked;
    lookup.operands[0] = handle;
    lookup.state = make.state;
    const auto object = b.add(1, lookup);
    for (const auto i : order) {
        t3::Inst store;
        store.op = t3::Op::StoreField;
        store.flags = t3::Effect;
        store.imm = i;
        store.aux = H::initialized_words(fields);
        store.operands[0] = object;
        store.operands[1] = i == 16 ? word : zero;
        b.add(1, store);
    }
    t3::Inst leave;
    leave.op = t3::Op::Leave;
    leave.operands[0] = counter;
    leave.imm = 9;
    b.add(1, leave);
    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "constructor compiles: " + compiled.failure);
    for (const bool fast : {false, true}) {
        if (fast && !H::native_allocation()) continue;
        H heap;
        // fake_helper returns handle 1000 for the no-argument allocation.
        // Prime the size class and page, and supply that handle on a miss.
        for (unsigned i = 1; i < 999; ++i) heap.create_object(0, 0);
        heap.create_object(7, fields);
        if (!fast) heap.create_object(7, fields);
        std::uint64_t live = 998 + 1 + fields, peak = live, next = 4096;
        t3::Context context;
        context.handle_table = heap.handle_table();
        context.allocator = heap.native_allocator();
        context.live_cells = &live;
        context.peak_cells = &peak;
        context.next_collection = &next;
        context.fast_allocation = fast;
        context.max_handles = 4096;
        const auto result = run_with_context(context, *compiled.program, {0});
        check(result.left_at == 9 && context.fast_allocations == fast, "the expected allocation path ran");
        const auto made = heap.find(1000);
        check(made && heap.type(made) == 7 && heap.field_count(made) == fields, "the object header is intact");
        for (unsigned i = 0; i < fields; ++i) {
            const bool set = i == 0 || i == 15 || i == 16 || i == 30;
            check(heap.initialized(made, i) == set, "only constructor stores set flags");
            check(heap.field(made, i) == (i == 16 ? 42U : 0U), "the flag words and fields do not overlap");
        }
    }
    }
}

// An allocation given all its fields writes their flags itself, on both sides
// of the header's sixteen, and each value to its own field.
NEURA_TEST(jit, tier_3_an_object_made_with_its_fields_has_their_flags) {
    if (!native_runs()) return;
    using H = nvm::Heap;
    if (!H::native_allocation()) return;
    for (const std::uint32_t fields : {1U, 7U, 8U, 9U, 15U, 16U, 17U, 31U}) {
        const auto what = std::to_string(fields) + " fields: ";
        Builder b(1);
        const auto counter = b.value(0, t3::Op::EntryCounter, 64);
        std::vector<std::uint32_t> values;
        for (std::uint32_t i = 0; i < fields; ++i) values.push_back(b.value(0, t3::Op::Const, 64, 100 + i));
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        nvr::Exit exit;
        exit.immediate = 7;
        b.f.exits.push_back(&exit);
        t3::Inst make;
        make.op = t3::Op::AllocObject;
        make.type = {t3::Type::Ref, 64};
        make.flags = t3::Effect;
        make.imm = fields;
        make.aux = 0;
        make.operands[0] = counter;
        make.extra = static_cast<std::uint32_t>(b.f.extras.size());
        make.count = fields;
        b.f.extras.insert(b.f.extras.end(), values.begin(), values.end());
        make.state = b.state(counter, 0);
        b.add(1, make);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = counter;
        leave.imm = 9;
        b.add(1, leave);
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, what + "compiles: " + compiled.failure);
        H heap;
        // The object takes a block in front of a live one: a word too many
        // would reach its header.
        const auto hole = heap.create_object(7, fields);
        const auto after = heap.create_object(8, fields);
        heap.free(hole);
        heap.prepare_native_handles();
        std::uint64_t live = 1 + fields, peak = live, next = 4096;
        t3::Context context;
        context.handle_table = heap.handle_table();
        context.flat_handles = heap.handle_table()->flat;
        context.allocator = heap.native_allocator();
        context.live_cells = &live;
        context.peak_cells = &peak;
        context.next_collection = &next;
        context.fast_allocation = true;
        context.max_handles = 4096;
        const auto result = run_with_context(context, *compiled.program, {0});
        check(result.left_at == 9 && context.fast_allocations == 1, what + "the allocation ran inline");
        const auto made = heap.find(after + 1);
        check(made && heap.type(made) == 7 && heap.field_count(made) == fields, what + "the object header is intact");
        for (std::uint32_t i = 0; i < fields; ++i) {
            check(heap.initialized(made, i), what + "each field is initialized");
            check(heap.field(made, i) == 100 + i, what + "each field has its value");
        }
        const auto neighbour = heap.find(after);
        check(neighbour && heap.type(neighbour) == 8 && heap.field_count(neighbour) == fields, what + "the next object is intact");
        const auto broken = heap.check();
        check(broken.empty(), what + broken);
    }
}

// A clean receiver and spare list capacity put each store in the window
// after capture, before the cut. No helper, allocator or scheduler can
// supply a missing barrier. Each store has its own invalidation witness.
NEURA_TEST(jit, tier_3_inline_gc_barriers) {
    if (!native_runs()) return;
    using H = nvm::Heap;
    const auto exercise = [&](t3::Variant variant, bool reference, std::uint32_t index) {
        Builder b(4);
        b.f.variant = variant;
        const auto pointer = [&](unsigned slot) {
            const auto id = b.value(0, t3::Op::EntryLoad, 64, slot);
            b.f.insts[id].type = b.f.slot_types[slot] = {t3::Type::Ptr, 0};
            return id;
        };
        const auto object = pointer(0);
        const auto data = pointer(1);
        const auto list = pointer(2);
        const auto value = b.value(0, t3::Op::EntryLoad, 64, 3);
        const auto counter = b.value(0, t3::Op::EntryCounter, 64);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        t3::Inst field;
        field.op = t3::Op::StoreField;
        field.flags = reference ? t3::Effect | t3::RefWrite : t3::Effect;
        field.imm = index;
        field.aux = static_cast<std::uint32_t>(H::initialized_words(index + 1));
        field.operands[0] = object;
        field.operands[1] = value;
        b.add(1, field);
        t3::Inst element;
        element.op = t3::Op::StoreElement;
        element.flags = field.flags;
        element.imm = 8;
        element.operands[0] = data;
        element.operands[1] = b.value(1, t3::Op::Const, 1, 0);
        element.operands[2] = b.value(1, t3::Op::Const, 8, 8);
        element.operands[3] = value;
        b.add(1, element);
        nvr::Exit exit;
        exit.operation = nvr::StateOp::AppendElement;
        b.f.exits.push_back(&exit);
        t3::Inst append;
        append.op = t3::Op::Append;
        append.flags = t3::Effect;
        append.imm = 8;
        append.aux = 0;
        append.state = b.state(counter, 0);
        append.operands[0] = counter;
        append.operands[1] = list;
        append.operands[2] = value;
        b.add(1, append);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = counter;
        leave.imm = 9;
        b.add(1, leave);
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "GC store code compiles: " + compiled.failure);

        H heap;
        heap.track_gc_writes();
        const auto receiver = heap.create_object(0, index + 1);
        const auto bag = heap.create_collection(nvm::EntryKind::List, 0, nvm::ElementWidth::W8, {});
        heap.append(heap.find(bag), 0);
        heap.remove(heap.find(bag), 0);
        heap.clear_gc_dirty(heap.find(receiver));
        heap.clear_gc_dirty(heap.find(bag));
        const auto fresh = heap.create_object(0, 0);
        const auto entry = [&](std::uint64_t id) {
            const auto* page = reinterpret_cast<const unsigned char*>(heap.handle_table()->pages[0]);
            std::uintptr_t address;
            std::memcpy(&address, page + H::page_entries_offset(), sizeof(address));
            std::memcpy(&address, reinterpret_cast<const unsigned char*>(address) + id * sizeof(address), sizeof(address));
            return address;
        };
        std::uint64_t slot = 0, live = 4, peak = live, next = 5;
        std::uint8_t changed = 0;
        t3::Context context;
        context.gc_sequence_write = &changed;
        context.old_gen_dirty = heap.old_gen_dirty_ptr();
        context.fast_allocation = 1;
        context.live_cells = &live;
        context.peak_cells = &peak;
        context.next_collection = &next;
        const auto result = run_with_context(context, *compiled.program,
            {entry(receiver), reinterpret_cast<std::uintptr_t>(&slot), entry(bag), fresh});
        check(result.left_at == 9 && context.fast_appends == 1 && live == 5, "inline append ran");
#if defined(NEURA_HEAP_ANNOTATE_LISTS)
        // Machine code appends past the heap here, as no run does in this
        // build: the sanitizer hears of the element from the test.
        const auto word = [&](std::size_t offset) {
            std::uint64_t value;
            std::memcpy(&value, reinterpret_cast<const unsigned char*>(entry(bag)) + offset, sizeof(value));
            return value;
        };
        const auto* elements = reinterpret_cast<const unsigned char*>(word(H::data_offset()));
        __sanitizer_annotate_contiguous_container(elements, elements + 8 * word(H::list_capacity_offset()), elements, elements + 8);
#endif
        // The peak word is brought up to date only where live cells fall
        // (Context::peak_cells): an append leaves it as it was.
        check(peak == 4, "an inline append leaves the peak for the next fall of live cells to settle");
        check(heap.field(heap.find(receiver), index) == fresh && slot == fresh &&
              heap.length(heap.find(bag)) == 1 && heap.element(heap.find(bag), 0) == fresh, "all three stores committed");
        for (std::uint32_t i = 0; i <= index; ++i) {
            check(heap.initialized(heap.find(receiver), i) == (i == index), "only the stored field was initialized");
        }
        const bool tracked = t3::concurrent_variant(variant);
        check(heap.gc_dirty(heap.find(receiver)) == (tracked && reference), "native field barrier");
        check(changed == (tracked && reference), "native element barrier");
        check(heap.gc_dirty(heap.find(bag)) == tracked, "native append barrier");
    };
    for (const auto variant : {t3::Variant::Standard, t3::Variant::Concurrent, t3::Variant::ConcurrentSparse}) {
        for (auto index : {0U, 7U, 15U, 16U, 79U, 80U}) {
            exercise(variant, false, index);
            exercise(variant, true, index);
        }
    }
}

// Machine code raises the live cells without the peak
// (t3::Context::peak_cells), so what lowers them takes the peak first: an
// inlined frame's cells count in the peak after the frame has gone, and a
// peak that is already higher stays.
NEURA_TEST(jit, tier_3_frames_that_leave_settle_the_peak_of_the_live_cells) {
    if (!native_runs()) return;
    Builder b(1);
    b.f.variant = t3::Variant::Tasks;
    const auto counter = b.value(0, t3::Op::EntryCounter, 64);
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    t3::Inst enter;
    enter.op = t3::Op::FrameEnter;
    enter.flags = t3::Effect | t3::Checked | t3::Charged;
    enter.imm = 7;
    enter.state = b.state(counter, 0);
    b.add(1, enter);
    t3::Inst gone;
    gone.op = t3::Op::FrameLeave;
    gone.flags = t3::Effect;
    gone.imm = 7;
    b.add(1, gone);
    t3::Inst leave;
    leave.op = t3::Op::Leave;
    leave.operands[0] = counter;
    leave.imm = 9;
    b.add(1, leave);
    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "the frame's cells compile: " + compiled.failure);
    for (const std::uint64_t before : {4, 10, 11, 12, 40}) {
        std::uint64_t live = 4, peak = before, next = 100;
        t3::Context context;
        context.fast_allocation = 1;
        context.live_cells = &live;
        context.peak_cells = &peak;
        context.next_collection = &next;
        const auto result = run_with_context(context, *compiled.program, {0x77});
        check_equal(result.left_at, 9U, "the frame's cells fit");
        check_equal(live, std::uint64_t{4}, "the frame's cells are gone");
        check_equal(peak, std::max<std::uint64_t>(before, 11), "the peak holds the frame's cells");
        check_equal(result.slots[0], std::uint64_t{0x77}, "nothing else changed");
    }
}

// NEURA_TIER3_VERIFY=1 or =code (Function::check_peak): where a frame's cells
// leave, machine code compares the peak it took with the most cells there
// were, and asks the executor to stop when it is below them. Without the flag
// it reads neither.
NEURA_TEST(jit, tier_3_a_peak_that_was_not_taken_is_reported_where_a_frame_leaves) {
    if (!native_runs()) return;
#ifndef _WIN32
    constexpr int reported = 42;
    for (const bool checked : {false, true}) {
        Builder b(1);
        b.f.variant = t3::Variant::Tasks;
        b.f.check_peak = checked;
        const auto counter = b.value(0, t3::Op::EntryCounter, 64);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        t3::Inst enter;
        enter.op = t3::Op::FrameEnter;
        enter.flags = t3::Effect | t3::Checked | t3::Charged;
        enter.imm = 7;
        enter.state = b.state(counter, 0);
        b.add(1, enter);
        t3::Inst gone;
        gone.op = t3::Op::FrameLeave;
        gone.flags = t3::Effect;
        gone.imm = 7;
        b.add(1, gone);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = counter;
        leave.imm = 9;
        b.add(1, leave);
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "the frame's cells compile: " + compiled.failure);
        // 4 cells and the frame's 7 are 11: with 12 before, some fall lost a
        // peak. The report does not return, so each run has its own process.
        for (const std::uint64_t before : {0, 11, 12}) {
            const auto child = ::fork();
            check(child >= 0, "fork");
            if (child == 0) {
                std::uint64_t live = 4, peak = 4, next = 100, most = before;
                t3::Context context;
                context.fast_allocation = 1;
                context.live_cells = &live;
                context.peak_cells = &peak;
                context.most_cells = &most;
                context.next_collection = &next;
                context.heap_functions.check_peak = [](t3::Context*) { ::_exit(reported); };
                const auto result = run_with_context(context, *compiled.program, {0x77});
                const auto kept = checked ? std::max<std::uint64_t>(before, 11) : before;
                ::_exit(result.left_at == 9 && live == 4 && peak == 11 && most == kept ? 0 : 1);
            }
            int status = 0;
            check(::waitpid(child, &status, 0) == child && WIFEXITED(status), "the run ended by itself");
            check_equal(WEXITSTATUS(status), checked && before == 12 ? reported : 0,
                        std::string(checked ? "checked" : "unchecked") + ", " + std::to_string(before) + " cells before");
        }
    }
#endif
}

// The visit of the whole heap after an append (Function::check_heap) and the
// count of the most live cells (Function::check_peak) are separate.
NEURA_TEST(jit, tier_3_an_append_counts_the_most_cells_without_a_visit_of_the_heap) {
    if (!native_runs()) return;
    using H = nvm::Heap;
    static unsigned visits;
    for (const bool check_heap : {false, true}) {
        for (const bool check_peak : {false, true}) {
            Builder b(2);
            b.f.check_heap = check_heap;
            b.f.check_peak = check_peak;
            const auto list = b.value(0, t3::Op::EntryLoad, 64, 0);
            b.f.insts[list].type = b.f.slot_types[0] = {t3::Type::Ptr, 0};
            const auto value = b.value(0, t3::Op::EntryLoad, 64, 1);
            const auto counter = b.value(0, t3::Op::EntryCounter, 64);
            t3::Inst jump;
            jump.op = t3::Op::Jump;
            b.add(0, jump);
            nvr::Exit exit;
            exit.operation = nvr::StateOp::AppendElement;
            b.f.exits.push_back(&exit);
            t3::Inst append;
            append.op = t3::Op::Append;
            append.flags = t3::Effect;
            append.imm = 8;
            append.aux = 0;
            append.state = b.state(counter, 0);
            append.operands[0] = counter;
            append.operands[1] = list;
            append.operands[2] = value;
            b.add(1, append);
            t3::Inst leave;
            leave.op = t3::Op::Leave;
            leave.operands[0] = counter;
            leave.imm = 9;
            b.add(1, leave);
            const auto compiled = compile(std::move(b.f));
            check(compiled.program != nullptr, "the append compiles: " + compiled.failure);

            H heap;
            const auto bag = heap.create_collection(nvm::EntryKind::List, 0, nvm::ElementWidth::W8, {});
            heap.append(heap.find(bag), 0);
            heap.remove(heap.find(bag), 0);
            const auto* page = reinterpret_cast<const unsigned char*>(heap.handle_table()->pages[0]);
            std::uintptr_t entry;
            std::memcpy(&entry, page + H::page_entries_offset(), sizeof(entry));
            std::memcpy(&entry, reinterpret_cast<const unsigned char*>(entry) + bag * sizeof(entry), sizeof(entry));
            std::uint64_t live = 4, peak = 4, next = 5, most = 0;
            t3::Context context;
            context.old_gen_dirty = heap.old_gen_dirty_ptr();
            context.fast_allocation = 1;
            context.live_cells = &live;
            context.peak_cells = &peak;
            context.most_cells = &most;
            context.next_collection = &next;
            context.heap_functions.check_heap = [](t3::Context* c) {
                ++visits;
                c->status = 0;
            };
            visits = 0;
            const auto result = run_with_context(context, *compiled.program, {entry, 5});
            const auto label = std::string(check_heap ? "heap" : "no heap") + (check_peak ? " and peak" : " and no peak");
            check(result.left_at == 9 && context.fast_appends == 1 && live == 5, label + ": the append ran inline");
            check_equal(visits, check_heap ? 1U : 0U, label + ": visits of the heap");
            check_equal(most, std::uint64_t{check_peak ? 5U : 0U}, label + ": the most live cells");
        }
    }
}

// The address of the entry that a handle on the first page names.
std::uint64_t entry_of(const nvm::Heap& heap, std::uint64_t handle) {
    using H = nvm::Heap;
    const auto* page = reinterpret_cast<const unsigned char*>(heap.handle_table()->pages[0]);
    std::uintptr_t entry;
    std::memcpy(&entry, page + H::page_entries_offset(), sizeof(entry));
    std::memcpy(&entry, reinterpret_cast<const unsigned char*>(entry) + handle * sizeof(entry), sizeof(entry));
    return entry;
}

// The check of a field tests that field's flag, on both sides of each byte of
// the header's two and of the words after them: with every other field set it
// fails, and with no other field set it passes. No program reads a field that
// has no value, so only objects made here show a check of the wrong flag.
NEURA_TEST(jit, tier_3_a_field_check_tests_its_own_flag) {
    if (!native_runs()) return;
    using H = nvm::Heap;
    constexpr std::uint32_t fields = 90;
    for (const auto field : {0U, 7U, 8U, 15U, 16U, 23U, 24U, 31U, 32U, 47U, 48U, 79U, 80U, 89U}) {
        Builder b(1);
        const auto object = b.value(0, t3::Op::EntryLoad, 64, 0);
        b.f.insts[object].type = b.f.slot_types[0] = {t3::Type::Ptr, 0};
        const auto counter = b.value(0, t3::Op::EntryCounter, 64);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        t3::Inst check_init;
        check_init.op = t3::Op::CheckInit;
        check_init.flags = t3::Checked;
        check_init.imm = field;
        check_init.operands[0] = object;
        check_init.state = b.state(counter, 0);
        b.add(1, check_init);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = counter;
        leave.imm = 9;
        b.add(1, leave);
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "the check compiles: " + compiled.failure);
        for (const bool alone : {false, true}) {
            H heap;
            const auto handle = heap.create_object(7, fields);
            for (unsigned i = 0; i < fields; ++i) {
                if ((i == field) == alone) heap.set_field(heap.find(handle), i, ~std::uint64_t{0});
            }
            t3::Context context;
            const auto result = run_with_context(context, *compiled.program, {entry_of(heap, handle)});
            const auto label = "field " + std::to_string(field) + (alone ? " set alone" : " unset alone");
            check((result.left_at == 9) == alone, label + ": the check passes only for a set field");
            check((result.deopt_state == t3::none) == alone, label + ": the check fails only for an unset field");
        }
    }
}

// A text made inline and the turns of a copy loop made at once count their
// cells in code of their own, which raises the most live cells too.
NEURA_TEST(jit, tier_3_a_text_and_a_run_of_appends_count_the_most_cells) {
    using H = nvm::Heap;
    if (!native_runs() || !H::native_allocation()) return;
    for (const bool run : {false, true}) {
        for (const bool check_peak : {false, true}) {
            Builder b(3);
            b.f.check_peak = check_peak;
            const auto counter = b.value(0, t3::Op::EntryCounter, 64);
            std::uint32_t slots[3];
            for (std::uint32_t slot = 0; slot < 3; ++slot) {
                const bool pointer = run && slot < 2;
                slots[slot] = b.value(0, t3::Op::EntryLoad, run && slot == 2 ? 32 : 64, slot);
                if (pointer) b.f.insts[slots[slot]].type = b.f.slot_types[slot] = {t3::Type::Ptr, 0};
            }
            const auto zero = b.value(0, t3::Op::Const, 32, 0);
            t3::Inst jump;
            jump.op = t3::Op::Jump;
            b.add(0, jump);
            nvr::Exit exit;
            exit.operation = nvr::StateOp::AppendElement;  // which one does not matter: its helper is not called
            b.f.exits.push_back(&exit);
            auto left = counter;
            t3::Inst made;
            made.flags = t3::Effect;
            made.operands[0] = counter;
            made.extra = static_cast<std::uint32_t>(b.f.extras.size());
            if (run) {
                b.f.extras.insert(b.f.extras.end(), {slots[0], slots[1]});
                made.op = t3::Op::TextRun;
                made.type = {t3::Type::Int, 32};
                made.count = 2;
                made.operands[2] = zero;
                made.operands[3] = slots[2];
                made.imm = t3::run_spec(3, 1, 0);
                made.aux = 0;
                const auto turns = b.add(1, made);
                left = b.value(1, t3::Op::RunCounter, 64, made.imm, counter);
                b.f.insts[left].operands[1] = turns;
                b.f.insts[left].operands[2] = zero;
            } else {
                b.f.extras.push_back(slots[0]);
                made.op = t3::Op::FastOp;
                made.type = {t3::Type::Int, 64};
                made.count = 1;
                made.imm = static_cast<std::uint64_t>(t3::FastOpKind::IntText) | (std::uint64_t{2} << 40) |
                           (std::uint64_t{64} << 48);
                made.aux = 0;
                made.state = b.state(counter, 0);
                b.add(1, made);
            }
            t3::Inst leave;
            leave.op = t3::Op::Leave;
            leave.operands[0] = left;
            leave.imm = 9;
            b.add(1, leave);
            const auto compiled = compile(std::move(b.f));
            const auto label = std::string(run ? "a run" : "a text") + (check_peak ? " and peak" : " and no peak");
            check(compiled.program != nullptr, label + " compiles: " + compiled.failure);

            H heap;
            // A list with room for four bytes, and a text of four.
            const auto list = heap.create_collection(nvm::EntryKind::List, 0, nvm::ElementWidth::W1, {});
            for (int i = 0; i < 4; ++i) heap.append(heap.find(list), 0);
            for (int i = 0; i < 4; ++i) heap.remove(heap.find(list), 0);
            const auto text = heap.create_text(nvm::EntryKind::Text, 0, "abcd");
            heap.prepare_native_handles();
            std::uint64_t live = 4, peak = 4, next = 100, most = 0;
            t3::Context context;
            context.old_gen_dirty = heap.old_gen_dirty_ptr();
            context.handle_table = heap.handle_table();
            context.flat_handles = heap.handle_table()->flat;
            context.flat_capacity = heap.mapped_handles();
            context.allocator = heap.native_allocator();
            context.text_counters = heap.native_text_counters();
            context.max_handles = 1000;
            context.fast_allocation = 1;
            context.live_cells = &live;
            context.peak_cells = &peak;
            context.most_cells = &most;
            context.next_collection = &next;
            // The text -421 has four bytes, which are the cells after its own.
            const std::vector<std::uint64_t> frame = run
                ? std::vector<std::uint64_t>{entry_of(heap, list), entry_of(heap, text), 4}
                : std::vector<std::uint64_t>{std::uint64_t{0} - 421, 0, 0};
            const auto result = run_with_context(context, *compiled.program, frame);
            check(result.left_at == 9, label + ": the frame leaves");
            check_equal(run ? context.fast_appends : context.fast_allocations, std::uint64_t{run ? 4U : 1U},
                        label + ": made inline");
            check_equal(live, std::uint64_t{run ? 8U : 9U}, label + ": the live cells");
            check_equal(most, check_peak ? live : 0, label + ": the most live cells");
        }
    }
}

// The removal of a list's last element, in machine code and as the interpreter
// of the IR does it, writes what the heap's own removal and the executor's
// count write: the length, the version, the entry's flags and log, the cells
// and their peak. Everything else is left to the helper, untouched.
NEURA_TEST(jit, tier_3_a_removal_of_the_last_element_writes_what_the_heap_writes) {
    using H = nvm::Heap;
    if (!native_runs()) return;
    enum class Way { Last, LastOfOne, Old, First, Length, Wrapping, Empty, Region, Off };
    // `bits`: the index is the bits of a float, which stay in a vector register.
    const auto exercise = [&](t3::Variant variant, bool reference, std::uint64_t words, Way way, bool bits) {
        const auto label = "way " + std::to_string(static_cast<int>(way)) + ", " + std::to_string(words) + " words, variant " +
                           std::to_string(static_cast<int>(variant)) + (reference ? ", references" : "") + (bits ? ", a float's bits" : "");
        Builder b(2);
        b.f.variant = variant;
        const auto list = b.value(0, t3::Op::EntryLoad, 64, 0);
        b.f.insts[list].type = b.f.slot_types[0] = {t3::Type::Ptr, 0};
        const auto index = b.value(0, t3::Op::EntryLoad, 64, 1);
        if (bits) b.f.insts[index].type = b.f.slot_types[1] = {t3::Type::F64, 64};
        const auto counter = b.value(0, t3::Op::EntryCounter, 64);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        nvr::Exit exit;
        exit.operation = nvr::StateOp::RemoveElement;
        b.f.exits.push_back(&exit);
        t3::Inst removal;
        removal.op = t3::Op::FastOp;
        removal.type = {t3::Type::Int, 64};
        removal.flags = reference ? t3::Effect | t3::RefWrite : t3::Effect;
        removal.imm = static_cast<std::uint64_t>(t3::FastOpKind::RemoveLast) | (words << 40);
        removal.aux = 0;
        removal.state = b.state(counter, 0);
        removal.operands[0] = counter;
        removal.operands[1] = list;
        removal.extra = static_cast<std::uint32_t>(b.f.extras.size());
        removal.count = 2;
        b.f.extras.insert(b.f.extras.end(), {index, index});
        b.add(1, removal);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = counter;
        leave.imm = 9;
        b.add(1, leave);
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, label + ": the removal compiles: " + compiled.failure);

        const std::uint64_t elements = way == Way::Empty ? 0 : way == Way::LastOfOne ? 1 : 4;
        const std::uint64_t at = way == Way::First ? 0
                                 : way == Way::Length || way == Way::Empty ? elements
                                 // Times two, this is the last element's place in 64 bits.
                                 : way == Way::Wrapping ? (std::uint64_t{1} << 63) + elements - 1
                                                        : elements - 1;
        const bool fast = (way == Way::Last || way == Way::LastOfOne || way == Way::Old) && H::native_allocation();
        // 0: the heap's own removal, 1: machine code, 2: the interpreter's.
        std::vector<std::uint64_t> expected;
        std::uint8_t expected_flags = 0;
        for (const int who : {0, 1, 2}) {
            H heap;
            if (t3::concurrent_variant(variant)) heap.track_gc_writes();
            const auto bag = heap.create_collection(nvm::EntryKind::List, 0, nvm::ElementWidth::W8, {});
            for (std::uint64_t i = 0; i < elements * words; ++i) heap.append(heap.find(bag), i + 5);
            heap.clear_gc_dirty(heap.find(bag));
            const auto entry = entry_of(heap, bag);
            auto* flags = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(entry) + H::flags_offset());
            if (way == Way::Region) *flags |= H::region_entry_flag();
            if (way == Way::Old) *flags |= H::old_gen_flag_mask();
            std::uint64_t live = 20, peak = 11, next = 100;
            const auto state = [&] {
                auto all = heap.snapshot();
                all.insert(all.end(), {live, peak, heap.version(heap.find(bag)), heap.length(heap.find(bag))});
                return all;
            };
            const auto before = state();
            const auto before_flags = *flags;
            t3::Context context;
            context.old_gen_dirty = heap.old_gen_dirty_ptr();
            context.fast_allocation = H::native_allocation() && way != Way::Off ? 1 : 0;
            context.live_cells = &live;
            context.peak_cells = &peak;
            context.next_collection = &next;
            if (who == 0) {
                if (!fast) {
                    expected = before;
                    expected_flags = before_flags;
                    continue;
                }
                heap.remove_words(heap.find(bag), static_cast<std::size_t>(at * words), static_cast<std::size_t>(words));
                peak = std::max(peak, live);
                live -= words;
                expected = state();
                expected_flags = *flags;
                // An old list that loses a scalar need not be looked at.
                if (way == Way::Old && !reference) expected_flags |= H::old_gen_flag_mask();
                continue;
            }
            if (who == 1) {
                const auto result = run_with_context(context, *compiled.program, {entry, at});
                check(result.left_at == 9, label + ": the frame leaves");
                check_equal(result.helper_slots.empty(), fast, label + ": the helper is not called");
            } else {
                check_equal(t3::remove_last_inline(context, entry, at, words), fast, label + ": the interpreter's way");
                // Its caller marks the entry, as after an append.
                check_equal(unsigned{*flags}, unsigned{before_flags}, label + ": the interpreter leaves the flags");
                *flags = expected_flags;
            }
            check(state() == expected, label + (who == 1 ? ": machine code" : ": the interpreter") + " leaves another heap");
            if (who == 1) check_equal(unsigned{*flags}, unsigned{expected_flags}, label + ": the entry's flags");
        }
    };
    for (const auto variant : {t3::Variant::Standard, t3::Variant::SparseFrames, t3::Variant::Concurrent, t3::Variant::Journal}) {
        for (const bool reference : {false, true}) {
            if (reference && !t3::inline_overwrites(variant)) continue;
            for (const std::uint64_t words : {1, 2, 3}) {
                for (const auto way : {Way::Last, Way::LastOfOne, Way::Old, Way::First, Way::Length, Way::Wrapping, Way::Empty,
                                       Way::Region, Way::Off}) {
                    for (const bool bits : {false, true}) exercise(variant, reference, words, way, bits);
                }
            }
        }
    }
}

// The entry of `handle`, a handle of the first page, as native code reads it.
static std::uint64_t first_page_entry(const nvm::Heap& heap, std::uint64_t handle) {
    using H = nvm::Heap;
    const auto* page = reinterpret_cast<const unsigned char*>(heap.handle_table()->pages[0]);
    std::uintptr_t entry;
    std::memcpy(&entry, page + H::page_entries_offset(), sizeof(entry));
    std::memcpy(&entry, reinterpret_cast<const unsigned char*>(entry) + handle * sizeof(entry), sizeof(entry));
    return entry;
}

// Two or more appends in a row to one list add their cells to the live ones at
// once, and raise the most cells there were with them (Function::check_peak).
NEURA_TEST(jit, tier_3_appends_in_a_row_count_the_most_cells) {
    if (!native_runs()) return;
    using H = nvm::Heap;
    for (const bool check_peak : {false, true}) {
        Builder b(2);
        b.f.check_peak = check_peak;
        const auto list = b.value(0, t3::Op::EntryLoad, 64, 0);
        b.f.insts[list].type = b.f.slot_types[0] = {t3::Type::Ptr, 0};
        const auto value = b.value(0, t3::Op::EntryLoad, 64, 1);
        const auto counter = b.value(0, t3::Op::EntryCounter, 64);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        nvr::Exit exit;
        exit.operation = nvr::StateOp::AppendElement;
        b.f.exits.push_back(&exit);
        const auto state = b.state(counter, 0);
        for (int i = 0; i < 3; ++i) {
            t3::Inst append;
            append.op = t3::Op::Append;
            append.flags = t3::Effect;
            append.imm = 8;
            append.aux = 0;
            append.state = state;
            append.operands[0] = counter;
            append.operands[1] = list;
            append.operands[2] = value;
            b.add(1, append);
        }
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = counter;
        leave.imm = 9;
        b.add(1, leave);
        check_equal(jit::native::generate(b.f, true).code.append_runs, 1U, "the appends are one run");
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "the appends compile: " + compiled.failure);

        H heap;
        const auto bag = heap.create_collection(nvm::EntryKind::List, 0, nvm::ElementWidth::W8, {});
        for (int i = 0; i < 3; ++i) heap.append(heap.find(bag), 0);
        for (int i = 0; i < 3; ++i) heap.remove(heap.find(bag), 0);
        // The run's three cells just fit.
        std::uint64_t live = 4, peak = 4, next = 7, most = 0;
        t3::Context context;
        context.old_gen_dirty = heap.old_gen_dirty_ptr();
        context.fast_allocation = 1;
        context.live_cells = &live;
        context.peak_cells = &peak;
        context.most_cells = &most;
        context.next_collection = &next;
        const auto result = run_with_context(context, *compiled.program, {first_page_entry(heap, bag), 5});
        const std::string label = check_peak ? "checked" : "unchecked";
        check(result.left_at == 9 && context.fast_appends == 3 && heap.length(heap.find(bag)) == 3 && live == 7,
              label + ": the appends ran inline");
        check_equal(most, std::uint64_t{check_peak ? 7U : 0U}, label + ": the most live cells");
    }
}

// What each setting of NEURA_TIER3_VERIFY puts in the code a cache makes. The
// setting is read once in a process, so this test runs itself again for each.
NEURA_TEST(jit, tier_3_each_verifier_setting_makes_its_checks) {
#if defined(__linux__)
    if (!native_runs()) return;
    constexpr const char* name = "tier_3_each_verifier_setting_makes_its_checks";
    constexpr const char* marker = "NEURA_TEST_VERIFY_SETTING";
    if (const char* expected = std::getenv(marker)) {
        const bool heap = expected[0] == '1', peak = expected[1] == '1';
        check_equal(t3::verify_heap_enabled(), heap, "the heap's checks");
        check_equal(t3::verify_enabled(), peak, "the code's checks");
        const auto image = build_program({environment.source_dir / "tests" / "backend" / "tier3" / "peak-tasks.nra"});
        nvm::TierOptions options;
        options.hint_after = options.search_after = options.region_after = options.native_after = 1;
        options.minimum_proof_work = std::uint64_t{1} << 30;
        options.programs = nvm::TierOptions::Programs::On;
        options.tier3 = nvm::TierOptions::Tier3::Native;
        nvm::TierCache cache(image, options);
        nvm::RunLimits limits;
        limits.tier = 2;
        limits.tier_cache = &cache;
        check(run_captured(image, limits, std::nullopt, {"chain", "50", "12"}).result.completed, "the program completed");
        unsigned programs = 0;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto* region = cache.program(f, 0).region;
            if (!region) continue;
            for (unsigned v = 0; v < t3::variant_count; ++v) {
                const auto* code = cache.native_code(*region, static_cast<t3::Variant>(v));
                if (!code) continue;
                ++programs;
                check_equal(code->ir.check_heap, heap, "native code that visits the heap");
                check_equal(code->ir.check_peak, peak, "native code that checks the peak");
                if (!code->function_entry) continue;
                check_equal(code->function_entry->ir.check_heap, heap, "an entry's code that visits the heap");
                check_equal(code->function_entry->ir.check_peak, peak, "an entry's code that checks the peak");
            }
        }
        check(programs > 0, "native programs were made");
        return;
    }
#ifndef NDEBUG
    constexpr const char* unset = "11";
#else
    constexpr const char* unset = "00";
#endif
    const auto source = environment.source_dir.string();
    for (const auto& [setting, expected] : {std::pair<const char*, const char*>{nullptr, unset}, {"1", "11"}, {"code", "01"}}) {
        const auto child = ::fork();
        check(child >= 0, "fork");
        if (child == 0) {
            if (setting) ::setenv("NEURA_TIER3_VERIFY", setting, 1);
            else ::unsetenv("NEURA_TIER3_VERIFY");
            ::setenv(marker, expected, 1);
            ::execl("/proc/self/exe", "neura_backend_tests", "jit", source.c_str(), name, static_cast<char*>(nullptr));
            ::_exit(127);
        }
        int status = 0;
        check(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              std::string("NEURA_TIER3_VERIFY ") + (setting ? setting : "unset"));
    }
#endif
}

// A type test accepts the entries of its kind that have one of its types, and
// no other: every kind of entry against every kind of test, with a type on
// either side of the accepted ones, as a result (TestKind) and as a
// deoptimization (CheckKind). The bytes around the entry's kind are set, so
// a wider read of it shows.
NEURA_TEST(jit, tier_3_type_tests_accept_exactly_their_kind_and_types) {
    if (!native_runs()) return;
    using H = nvm::Heap;
    constexpr auto kinds = static_cast<unsigned>(nvm::EntryKind::Bytes) + 1;
    std::vector<t3::TypeTest> tests;
    for (unsigned kind = 0; kind < kinds; ++kind) {
        for (const std::vector<std::uint32_t>& types :
             {std::vector<std::uint32_t>{}, {0}, {1}, {127}, {128}, {255}, {256}, {70000}, {6, 7}, {6, 7, 8}, {6, 8}, {5, 9, 300}}) {
            t3::TypeTest test;
            test.kind = static_cast<std::uint8_t>(kind);
            test.types = types;
            tests.push_back(test);
        }
        t3::TypeTest any;
        any.kind = static_cast<std::uint8_t>(kind);
        any.any_type = true;
        tests.push_back(any);
    }
    for (const auto& test : tests) {
        Builder b(2);
        b.f.type_tests.push_back(test);
        const auto entry = b.value(0, t3::Op::EntryLoad, 64, 0);
        b.f.insts[entry].type = b.f.slot_types[0] = {t3::Type::Ptr, 0};
        const auto c = b.value(0, t3::Op::EntryCounter, 64);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        const auto result = b.value(1, t3::Op::TestKind, 1, 0, entry);
        t3::Inst back;
        back.op = t3::Op::WriteBack;
        back.flags = t3::Effect;
        back.state = b.state(c, 5);
        b.f.states[back.state].slots[1] = {t3::StateSlot::Kind::Value, result};
        b.add(1, back);
        t3::Inst kind;
        kind.op = t3::Op::CheckKind;
        kind.operands[0] = entry;
        kind.flags = t3::Checked;
        kind.state = b.state(c, 3);
        b.add(1, kind);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = c;
        leave.imm = 9;
        b.add(1, leave);
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "a type test compiles: " + compiled.failure);
        std::set<std::uint32_t> types{0, 1, 0x7FFFFFFF};
        for (const auto type : test.types) {
            types.insert(type);
            types.insert(type + 1);
            if (type > 0) types.insert(type - 1);
        }
        for (unsigned held = 0; held < kinds; ++held) {
            for (const auto type : types) {
                std::array<std::uint64_t, 8> words;
                words.fill(~std::uint64_t{0});
                auto* bytes = reinterpret_cast<unsigned char*>(words.data());
                bytes[H::kind_offset()] = static_cast<unsigned char>(held);
                std::memcpy(bytes + H::type_offset(), &type, sizeof(type));
                const auto fake = run(*compiled.program, {reinterpret_cast<std::uintptr_t>(bytes), 0x77});
                const bool accepted = held == test.kind &&
                    (test.any_type || std::find(test.types.begin(), test.types.end(), type) != test.types.end());
                const auto label = "a test of kind " + std::to_string(test.kind) + " and " + std::to_string(test.types.size()) +
                                   " types on an entry of kind " + std::to_string(held) + " and type " + std::to_string(type);
                check_equal(fake.slots[1], std::uint64_t{accepted}, label + ": the result");
                check_equal(fake.left_at, accepted ? 9U : t3::none, label + ": runs on only if accepted");
            }
        }
        const auto nothing = run(*compiled.program, {0, 0x77});
        check_equal(nothing.slots[1], std::uint64_t{0}, "no entry is of no type");
        check_equal(nothing.left_at, 9U, "a check lets nil through");
    }
}

NEURA_TEST(jit, tier_3_float_heap_field_and_global_moves_preserve_raw_words) {
    if (!native_runs()) return;
    using jit::mir::RegClass;
    using jit::native::Kind;
    for (const unsigned width : {32U, 64U}) {
        const auto declared = width / 8;
        Builder b(4);
        const auto source = b.value(0, t3::Op::EntryLoad, 64, 0);
        const auto destination = b.value(0, t3::Op::EntryLoad, 64, 1);
        b.f.insts[source].type = b.f.insts[destination].type = {t3::Type::Ptr, 0};
        b.f.slot_types[0] = b.f.slot_types[1] = {t3::Type::Ptr, 0};
        const auto object = b.value(0, t3::Op::EntryLoad, 64, 3);
        b.f.insts[object].type = b.f.slot_types[3] = {t3::Type::Ptr, 0};
        const auto storage = b.value(0, t3::Op::EntryLoad, 8, 2);
        const auto c = b.value(0, t3::Op::EntryCounter, 64);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        const auto index = b.value(1, t3::Op::Const, 1, 1);
        t3::Inst load;
        load.op = t3::Op::LoadElement;
        load.type = {width == 32 ? t3::Type::F32 : t3::Type::F64, static_cast<std::uint8_t>(width)};
        load.imm = declared;
        load.operands[0] = source;
        load.operands[1] = index;
        load.operands[2] = storage;
        const auto value = b.add(1, load);
        t3::Inst global;
        global.op = t3::Op::StoreGlobal;
        global.flags = t3::Effect;
        global.operands[0] = value;
        b.add(1, global);
        t3::Inst from_global;
        from_global.op = t3::Op::LoadGlobal;
        from_global.type = load.type;
        const auto word = b.add(1, from_global);
        t3::Inst field;
        field.op = t3::Op::StoreField;
        field.flags = t3::Effect;
        field.aux = nvm::Heap::initialized_words(1);
        field.operands[0] = object;
        field.operands[1] = word;
        b.add(1, field);
        t3::Inst from_field;
        from_field.op = t3::Op::LoadField;
        from_field.type = load.type;
        from_field.aux = nvm::Heap::initialized_words(1);
        from_field.operands[0] = object;
        const auto copy = b.add(1, from_field);

        t3::Inst store;
        store.op = t3::Op::StoreElement;
        store.flags = t3::Effect;
        store.imm = declared;
        store.operands[0] = destination;
        store.operands[1] = index;
        store.operands[2] = storage;
        store.operands[3] = copy;
        b.add(1, store);
        // Arithmetic on a widened binary32 word produces a fresh low lane.
        t3::Inst sum;
        sum.op = t3::Op::Lift;
        sum.type = load.type;
        sum.lifted.op = Opcode::FloatAdd;
        sum.lifted.width = static_cast<std::uint8_t>(width);
        sum.lifted.format = width == 32 ? lift::FloatType::Binary32 : lift::FloatType::Binary64;
        sum.operands[0] = copy;
        sum.operands[1] = copy;
        global.imm = 1;
        global.operands[0] = b.add(1, sum);
        b.add(1, global);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = c;
        leave.imm = 9;
        b.add(1, leave);

        const auto lowered = jit::native::lower(b.f, {0});
        for (const auto& block : lowered.function.blocks) {
            for (const auto& inst : block.insts) {
                const auto kind = lowered.steps[inst.opcode].kind;
                check(kind != Kind::Convert, "a float payload stays in the SIMD register file");
                if (kind == Kind::LoadElement || kind == Kind::LoadGlobal || kind == Kind::LoadField) {
                    check(inst.defs[0].vreg.cls == RegClass::Xmm, "SIMD load");
                }
                if (kind == Kind::StoreElement || kind == Kind::StoreGlobal || kind == Kind::StoreField) {
                    check(inst.uses.back().vreg.cls == RegClass::Xmm, "SIMD store");
                }
            }
        }
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "float element code compiles: " + compiled.failure);
        const std::array<std::uint64_t, 5> patterns =
            width == 32 ? std::array<std::uint64_t, 5>{0x7F800123, 0xFFC00456, 0x80000000, 1, 0xFFFFFFFF3F800000ULL}
                        : std::array<std::uint64_t, 5>{0x7FF0000000000123ULL, 0xFFF8000000000456ULL,
                                                      0x8000000000000000ULL, 1, 0x3FF0000000000000ULL};
        // A narrow list can have eight-byte storage. Write into a dirty
        // second element and compare both words, including its upper bits.
        for (unsigned bytes = declared; bytes <= 8; bytes += 4) {
            for (const auto bits : patterns) {
                std::array<std::uint64_t, 2> input{};
                std::array<std::uint64_t, 2> output{~std::uint64_t{0}, ~std::uint64_t{0}};
                auto expected = output;
                std::memcpy(reinterpret_cast<unsigned char*>(input.data()) + bytes, &bits, bytes);
                std::memcpy(reinterpret_cast<unsigned char*>(expected.data()) + bytes, &bits, bytes);
                constexpr auto field_word = nvm::Heap::first_field_offset(1) / 8;
                std::array<std::uint64_t, field_word + 1> fields{};
                fields[field_word] = ~std::uint64_t{0};
                const auto fake = run(*compiled.program, {reinterpret_cast<std::uintptr_t>(input.data()),
                                                          reinterpret_cast<std::uintptr_t>(output.data()), bytes,
                                                          reinterpret_cast<std::uintptr_t>(fields.data())});
                const auto raw = bytes == 4 ? bits & 0xFFFFFFFFULL : bits;
                bool failed = false;
                const auto computed = lift::evaluate(sum.lifted, raw, raw, failed);
                check(!failed && fake.globals[1] == computed, "the arithmetic result matches the reference word");
                check(fields[field_word] == raw && fake.globals[0] == raw, "the field and global copy the full word");
                const auto* header = reinterpret_cast<const unsigned char*>(fields.data());
                check(header[nvm::Heap::field_flag_offset(0)] == 1 && fake.global_flags[0] == 1 && fake.global_flags[1] == 1,
                      "the stores initialized the field and globals");
                check_equal(fake.left_at, 9U, "machine code left after the element moves");
                check(output == expected, "the store preserved the payload and its neighbour");
            }
        }
    }
}

// An opaque multi-word return, a selection among words and a raw constant
// need the same treatment as eight-byte heap storage at the XMM boundary.
NEURA_TEST(jit, tier_3_opaque_binary32_words_match_the_reference) {
    if (!native_runs()) return;
    const t3::ValueType type{t3::Type::F32, 32};
    for (const auto source : {t3::Op::ResultWord, t3::Op::Select, t3::Op::Const}) {
        for (const auto bits : {0xABCDEF013F800000ULL, 0xFFFF000080000000ULL, 0x123456787F800123ULL}) {
            Builder b(1);
            const auto c = b.value(0, t3::Op::EntryCounter, 64);
            const auto selector = b.value(0, t3::Op::EntryLoad, 1, 0);
            t3::Inst jump;
            jump.op = t3::Op::Jump;
            b.add(0, jump);
            t3::Inst producer;
            producer.op = source;
            producer.type = type;
            if (source == t3::Op::ResultWord) producer.imm = 1;
            if (source == t3::Op::Const) producer.imm = bits;
            if (source == t3::Op::Select) {
                producer.operands[0] = selector;
                producer.count = 2;
                producer.extra = static_cast<std::uint32_t>(b.f.extras.size());
                b.f.extras.push_back(b.value(1, t3::Op::Const, 64, 0));
                b.f.extras.push_back(b.value(1, t3::Op::Const, 64, bits));
            }
            const auto word = b.add(1, producer);
            t3::Inst negate;
            negate.op = t3::Op::Lift;
            negate.type = type;
            negate.lifted.op = Opcode::FloatNegate;
            negate.lifted.width = 32;
            negate.lifted.format = lift::FloatType::Binary32;
            negate.operands[0] = word;
            t3::Inst store;
            store.op = t3::Op::StoreGlobal;
            store.flags = t3::Effect;
            store.operands[0] = b.add(1, negate);
            b.add(1, store);
            // Arithmetic defines a fresh zero-extended word even when the
            // result of canonicalizing a non-NaN still has high bits.
            t3::Inst canon;
            canon.op = t3::Op::Canon;
            canon.type = type;
            canon.operands[0] = word;
            auto sum = negate;
            sum.lifted.op = Opcode::FloatAdd;
            sum.operands[0] = b.add(1, canon);
            sum.operands[1] = word;
            store.imm = 1;
            store.operands[0] = b.add(1, sum);
            b.add(1, store);
            t3::Inst leave;
            leave.op = t3::Op::Leave;
            leave.operands[0] = c;
            leave.imm = 9;
            b.add(1, leave);
            const auto compiled = compile(std::move(b.f));
            check(compiled.program != nullptr, "binary32 word code compiles: " + compiled.failure);
            const auto fake = run(*compiled.program, {1}, ~std::uint64_t{0}, bits);
            bool failed = false;
            const auto expected_negate = lift::evaluate(negate.lifted, bits, 0, failed);
            const auto expected_sum = lift::evaluate(sum.lifted, t3::canonical_nan(bits, 32), bits, failed);
            check_equal(fake.globals[0], expected_negate, "negation preserves every bit of the opaque word but its sign");
            check_equal(fake.globals[1], expected_sum, "a fresh sum has the reference result bits");
            check(!failed && fake.left_at == 9, "the operations complete");
        }
    }
}

// The operation reads the element on its right itself. The word on its left is
// from a widened list and may have high bits, which the instruction leaves in its
// result.
NEURA_TEST(jit, tier_3_arithmetic_on_an_element_clears_the_high_bits_of_an_opaque_binary32_word) {
    if (!native_runs()) return;
    const t3::ValueType type{t3::Type::F32, 32};
    const std::array<std::uint32_t, 2> elements{0x40400000, 0x3F400000};
    for (const auto op : {Opcode::FloatAdd, Opcode::FloatSubtract, Opcode::FloatMultiply, Opcode::FloatDivide}) {
        for (const auto bits : {0xABCDEF013F800000ULL, 0xFFFF000080000000ULL, 0x123456787F800123ULL}) {
            Builder b(3);
            const auto list = b.value(0, t3::Op::EntryLoad, 64, 0);
            const auto wide_list = b.value(0, t3::Op::EntryLoad, 64, 1);
            b.f.insts[list].type = b.f.insts[wide_list].type = {t3::Type::Ptr, 0};
            b.f.slot_types[0] = b.f.slot_types[1] = {t3::Type::Ptr, 0};
            const auto wide_bytes = b.value(0, t3::Op::EntryLoad, 8, 2);
            const auto c = b.value(0, t3::Op::EntryCounter, 64);
            t3::Inst jump;
            jump.op = t3::Op::Jump;
            b.add(0, jump);
            const auto index = b.value(1, t3::Op::Const, 1, 1);
            const auto bytes = b.value(1, t3::Op::Const, 8, 4);
            t3::Inst load;
            load.op = t3::Op::LoadElement;
            load.type = type;
            load.imm = 4;
            load.operands[0] = wide_list;
            load.operands[1] = index;
            load.operands[2] = wide_bytes;
            const auto left = b.add(1, load);
            load.operands[0] = list;
            load.operands[2] = bytes;
            const auto element = b.add(1, load);
            t3::Inst result;
            result.op = t3::Op::Lift;
            result.type = type;
            result.lifted.op = op;
            result.lifted.width = 32;
            result.lifted.format = lift::FloatType::Binary32;
            result.operands[0] = left;
            result.operands[1] = element;
            t3::Inst store;
            store.op = t3::Op::StoreGlobal;
            store.flags = t3::Effect;
            store.operands[0] = b.add(1, result);
            b.add(1, store);
            t3::Inst leave;
            leave.op = t3::Op::Leave;
            leave.operands[0] = c;
            leave.imm = 9;
            b.add(1, leave);
            const auto compiled = compile(std::move(b.f));
            check(compiled.program != nullptr, "arithmetic on an element compiles: " + compiled.failure);
            const std::array<std::uint64_t, 2> words{0, bits};
            const auto fake = run(*compiled.program, {reinterpret_cast<std::uintptr_t>(elements.data()),
                                                      reinterpret_cast<std::uintptr_t>(words.data()), 8});
            bool failed = false;
            const auto expected = lift::evaluate(result.lifted, bits, elements[1], failed);
            check(!failed && fake.left_at == 9, "the operation completes");
            check_equal(fake.globals[0], expected, "the result has no bits of the word on its left");
        }
    }
}

// A function that returns several words (NVR 1.7): the value is in rsi, the
// words after the first are in the context's result_words, their count in the
// helper's last argument, and a deferred float word is the canonical NaN where
// the reference's sum is a NaN, as a frame write makes it.
NEURA_TEST(jit, tier_3_a_return_of_several_words_hands_every_word_to_the_helper) {
    if (!native_runs()) return;
    Tally tally;
    const std::vector<std::uint64_t> doubles{0, 0x8000000000000000ULL, 0x3FF0000000000000ULL, 0x7FF0000000000000ULL,
                                             0x7FF8000000000000ULL, 0xFFF8000000000001ULL, 0x7FF0000000000001ULL,
                                             0xFFFFFFFFFFFFFFFFULL};
    const t3::ValueType type{t3::Type::F64, 64};
    for (const std::uint32_t extra_words : {1U, 2U, 5U}) {
        Builder b(3);
        b.f.slot_types.assign(3, type);
        const auto x = b.value(0, t3::Op::EntryLoad, 64, 0);
        const auto y = b.value(0, t3::Op::EntryLoad, 64, 1);
        b.f.insts[x].type = b.f.insts[y].type = type;
        const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        lift::Instruction add;
        add.op = Opcode::FloatAdd;
        add.width = 64;
        add.format = lift::FloatType::Binary64;
        t3::Inst sum;
        sum.op = t3::Op::Lift;
        sum.lifted = add;
        sum.type = type;
        sum.operands[0] = x;
        sum.operands[1] = y;
        const auto s = b.add(1, sum);
        // The words after the first: the sum, then the inputs again.
        std::vector<std::uint32_t> rest{s};
        for (std::uint32_t i = 1; i < extra_words; ++i) rest.push_back(i % 2 ? y : x);
        t3::Inst ret;
        ret.op = t3::Op::Return;
        ret.operands[0] = c;
        ret.operands[1] = x;
        ret.flags = t3::Checked | t3::Effect;
        ret.state = b.state(c, 0);
        ret.extra = static_cast<std::uint32_t>(b.f.extras.size());
        ret.count = extra_words;
        b.f.extras.insert(b.f.extras.end(), rest.begin(), rest.end());
        b.add(1, ret);
        const nvr::Image image;
        t3::place_canons(image, b.f, false);
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "the function compiles: " + compiled.failure);
        if (!compiled.program) continue;
        for (const auto a : doubles) {
            for (const auto other : doubles) {
                bool failed = false;
                const auto canonical = lift::evaluate(add, a, other, failed);
                const auto fake = run(*compiled.program, {a, other, 0x77});
                ++tally.cases;
                bool same = fake.returned == a && fake.returned_words == extra_words && fake.returned_counter == 0 &&
                            fake.returned_extra.size() == extra_words && fake.returned_extra[0] == canonical;
                for (std::uint32_t i = 1; same && i < extra_words; ++i) same = fake.returned_extra[i] == (i % 2 ? other : a);
                if (!same) {
                    if (tally.failures == 0) {
                        tally.first = std::to_string(extra_words) + " words, a=" + std::to_string(a) + " b=" +
                                      std::to_string(other) + ": sum " +
                                      std::to_string(fake.returned_extra.empty() ? 0 : fake.returned_extra[0]) +
                                      ", expected " + std::to_string(canonical);
                    }
                    ++tally.failures;
                }
            }
        }
    }
    check(tally.failures == 0, std::to_string(tally.failures) + " of " + std::to_string(tally.cases) +
                                   " cases differ; the first: " + tally.first);
}

// A deferred float sum that only a WriteBack reads (no helper or call, before
// or after) is still written by a spill between the write-back and the end of
// the code, so a move into its frame home stores the canonical NaN: the
// lowering marks its virtual register (Lowered::canon_vreg) for every value
// live at a write-back, not only for those live at a helper or call.
NEURA_TEST(jit, tier_3_a_deferred_float_live_at_a_write_back_has_a_canonicalizing_home) {
    if (!native_runs()) return;
    for (const auto format : {lift::FloatType::Binary32, lift::FloatType::Binary64}) {
        const bool dbl = format == lift::FloatType::Binary64;
        const unsigned width = dbl ? 64 : 32;
        const t3::ValueType type{dbl ? t3::Type::F64 : t3::Type::F32, static_cast<std::uint8_t>(width)};
        Builder b(3);
        b.f.slot_types.assign(3, type);
        const auto x = b.value(0, t3::Op::EntryLoad, width, 0);
        const auto y = b.value(0, t3::Op::EntryLoad, width, 1);
        b.f.insts[x].type = b.f.insts[y].type = type;
        const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        lift::Instruction add;
        add.op = Opcode::FloatAdd;
        add.width = static_cast<std::uint8_t>(width);
        add.format = format;
        t3::Inst sum;
        sum.op = t3::Op::Lift;
        sum.lifted = add;
        sum.type = type;
        sum.operands[0] = x;
        sum.operands[1] = y;
        const auto s = b.add(1, sum);
        const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
        const auto commit = b.state(c1, 3);
        b.f.states[commit].slots[2] = {t3::StateSlot::Kind::Value, s};
        b.f.states[commit].flags[2] = {t3::StateFlag::Kind::One, 0};
        t3::Inst back;
        back.op = t3::Op::WriteBack;
        back.flags = t3::Effect;
        back.state = commit;
        b.add(1, back);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = c1;
        leave.imm = 9;
        b.add(1, leave);
        const nvr::Image image;
        t3::place_canons(image, b.f, false);
        const auto lowered = jit::native::lower(b.f, {0});
        bool marked = false;
        for (const auto format_bits : lowered.canon_vreg) marked = marked || format_bits == width;
        check(marked, "a float live at a write-back has a canonicalizing home (width " + std::to_string(width) + ")");
    }
}

// A float comparison of two slots that a branch reads: fused into ucomis and
// a conditional jump, where an unordered pair (a NaN) is false for every
// comparison but NotEqual. Each branch writes its own value to slot 2.
NEURA_TEST(jit, tier_3_float_comparisons_that_branch_take_the_reference_edge) {
    if (!native_runs()) return;
    Tally tally;
    const std::vector<std::uint64_t> doubles{0, 0x8000000000000000ULL, 0x3FF0000000000000ULL, 0xBFF0000000000000ULL,
                                             0x7FF0000000000000ULL, 0x7FF8000000000000ULL, 0xFFF8000000000001ULL,
                                             0x7FF0000000000001ULL};
    const std::vector<std::uint64_t> singles{0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0x7FC00000, 0xFFC00001,
                                             0x7F800001};
    for (const auto format : {lift::FloatType::Binary32, lift::FloatType::Binary64}) {
        const bool dbl = format == lift::FloatType::Binary64;
        const unsigned width = dbl ? 64 : 32;
        const t3::ValueType type{dbl ? t3::Type::F64 : t3::Type::F32, static_cast<std::uint8_t>(width)};
        for (const auto op : {Opcode::FloatEqual, Opcode::FloatNotEqual, Opcode::FloatLess, Opcode::FloatLessEqual,
                              Opcode::FloatGreater, Opcode::FloatGreaterEqual}) {
            Builder b(3);
            b.f.slot_types.assign(3, type);
            const auto x = b.value(0, t3::Op::EntryLoad, width, 0);
            const auto y = b.value(0, t3::Op::EntryLoad, width, 1);
            b.f.insts[x].type = b.f.insts[y].type = type;
            const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
            t3::Inst jump;
            jump.op = t3::Op::Jump;
            b.add(0, jump);
            lift::Instruction compare;
            compare.op = op;
            compare.width = 1;
            compare.format = format;
            t3::Inst condition;
            condition.op = t3::Op::Lift;
            condition.lifted = compare;
            condition.type = {t3::Type::Int, 1};
            condition.operands[0] = x;
            condition.operands[1] = y;
            const auto holds = b.add(1, condition);
            t3::Inst branch;
            branch.op = t3::Op::Branch;
            branch.operands[0] = holds;
            b.add(1, branch);
            b.f.blocks.resize(4);
            b.f.blocks[1].succs = {2, 3};
            for (std::uint32_t k = 2; k < 4; ++k) {
                b.f.blocks[k].preds = {1};
                const auto value = b.value(k, t3::Op::Const, 2, k);
                const auto c1 = b.value(k, t3::Op::CounterAdd, 64, 1, c);
                const auto commit = b.state(c1, 3);
                b.f.states[commit].slots[2] = {t3::StateSlot::Kind::Value, value};
                b.f.states[commit].flags[2] = {t3::StateFlag::Kind::One, 0};
                t3::Inst back;
                back.op = t3::Op::WriteBack;
                back.flags = t3::Effect;
                back.state = commit;
                b.add(k, back);
                t3::Inst leave;
                leave.op = t3::Op::Leave;
                leave.operands[0] = c1;
                leave.imm = 9;
                b.add(k, leave);
            }
            const auto compiled = compile(std::move(b.f));
            check(compiled.program != nullptr, "the function compiles: " + compiled.failure);
            if (!compiled.program) continue;
            const auto& values = dbl ? doubles : singles;
            for (const auto a : values) {
                for (const auto other : values) {
                    bool failed = false;
                    const auto expected = lift::evaluate(compare, a, other, failed) != 0 ? 2U : 3U;
                    const auto fake = run(*compiled.program, {a, other, 0x77});
                    ++tally.cases;
                    if (fake.left_at != 9 || fake.slots[2] != expected) {
                        if (tally.failures == 0) {
                            tally.first = "compare " + std::to_string(static_cast<int>(op)) + " width " +
                                          std::to_string(width) + " a=" + std::to_string(a) + " b=" +
                                          std::to_string(other) + ": branch " + std::to_string(fake.slots[2]);
                        }
                        ++tally.failures;
                    }
                }
            }
        }
    }
    check(tally.failures == 0, std::to_string(tally.failures) + " of " + std::to_string(tally.cases) +
                                   " cases differ; the first: " + tally.first);
}

NEURA_TEST(jit, tier_3_budget_deoptimizes_only_when_the_counter_passes_the_room) {
    if (!native_runs()) return;
    // entry: C; block 1: Budget(P = 5) at block 3; C + 1; WriteBack; Leave.
    Builder b(1);
    const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    t3::Inst budget;
    budget.op = t3::Op::Budget;
    budget.operands[0] = c;
    budget.imm = 5;
    budget.flags = t3::Checked;
    budget.state = b.state(c, 3);
    b.add(1, budget);
    const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
    t3::Inst back;
    back.op = t3::Op::WriteBack;
    back.state = b.state(c1, 3);
    b.add(1, back);
    t3::Inst leave;
    leave.op = t3::Op::Leave;
    leave.operands[0] = c1;
    leave.imm = 4;
    b.add(1, leave);
    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "the budget function compiles: " + compiled.failure);
    for (std::uint64_t room = 0; room <= 7; ++room) {
        const auto fake = run(*compiled.program, {0}, room);
        if (room >= 5) {
            check(fake.left_at == 4 && fake.deopt_state == t3::none,
                  "C + P = 5 within a room of " + std::to_string(room) + " runs on");
        } else {
            check(fake.deopt_state == 0 && fake.deopt_reason == static_cast<std::uint32_t>(t3::Reason::Budget) &&
                      fake.left_at == t3::none,
                  "C + P = 5 beyond a room of " + std::to_string(room) + " deoptimizes for the budget");
        }
    }
}

// A checked signed Index that a CheckIndex reads next, both with one frame
// state, needs no test of its sign: the bounds check refuses a negative index
// too. With another state at the bounds check the index keeps its own test,
// since the program resumes elsewhere.
NEURA_TEST(jit, tier_3_a_bounds_check_refuses_a_negative_index_in_place_of_the_index) {
    if (!native_runs()) return;
    for (const unsigned width : {8U, 16U, 32U, 64U}) {
        for (const std::uint64_t length : {std::uint64_t{0}, std::uint64_t{10}, std::uint64_t{200}, std::uint64_t{0x7FFFFFFF}}) {
            for (const bool same_state : {true, false}) {
                Builder b(3);
                const auto a = b.value(0, t3::Op::EntryLoad, width, 0);
                const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
                t3::Inst jump;
                jump.op = t3::Op::Jump;
                b.add(0, jump);
                const auto state = b.state(c, 3);
                t3::Inst index;
                index.op = t3::Op::Lift;
                index.type = {t3::Type::Int, 64};
                index.lifted.op = Opcode::Index;
                index.lifted.width = static_cast<std::uint8_t>(width);
                index.lifted.is_signed = true;
                index.operands[0] = a;
                index.flags = t3::Checked;
                index.state = state;
                const auto i = b.add(1, index);
                const auto n = b.value(1, t3::Op::Const, 64, length);
                t3::Inst bounds;
                bounds.op = t3::Op::CheckIndex;
                bounds.operands[0] = i;
                bounds.operands[1] = n;
                bounds.flags = t3::Checked;
                bounds.state = same_state ? b.state(c, 3) : b.state(c, 4);
                const auto later = bounds.state;
                b.add(1, bounds);
                const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
                t3::Inst back;
                back.op = t3::Op::WriteBack;
                back.flags = t3::Effect;
                back.state = b.state(c1, 5);
                b.f.states[back.state].slots[2] = {t3::StateSlot::Kind::Value, i};
                b.add(1, back);
                t3::Inst leave;
                leave.op = t3::Op::Leave;
                leave.operands[0] = c1;
                leave.imm = 9;
                b.add(1, leave);
                const auto what = "index of " + std::to_string(width) + " bits below " + std::to_string(length);
                const auto lowered = jit::native::lower(b.f, {0});
                const auto joined = std::count_if(lowered.steps.begin(), lowered.steps.end(),
                                                  [](const auto& step) { return step.sign_index; });
                check_equal(joined, same_state ? 1L : 0L, what + ": one check when the states agree");
                const auto compiled = compile(std::move(b.f));
                check(compiled.program != nullptr, what + " compiles: " + compiled.failure);
                for (auto value : boundary_values(width, false)) {
                    for (const std::uint64_t extra : {std::uint64_t{0}, length}) {
                        value = (value + extra) & lift::mask_of(width);
                        const auto fake = run(*compiled.program, {value, 0, 0x77});
                        const bool negative = (value >> (width - 1)) != 0;
                        const auto label = what + ", value " + std::to_string(value);
                        if (negative || value >= length) {
                            check_equal(fake.left_at, t3::none, label + " deoptimizes");
                            check_equal(fake.deopt_state, negative && !same_state ? state : later,
                                        label + " resumes where the check that failed does");
                            check_equal(fake.slots[2], std::uint64_t{0x77}, label + " writes nothing");
                        } else {
                            check_equal(fake.left_at, 9U, label + " runs on");
                            check_equal(fake.slots[2], value, label + " is its own index");
                        }
                    }
                }
            }
        }
    }
}

// The index keeps its sign test when an effect comes before the bounds check:
// a negative index must stop the program before the effect.
NEURA_TEST(jit, tier_3_an_index_keeps_its_sign_test_when_an_effect_comes_before_the_bounds_check) {
    if (!native_runs()) return;
    for (const bool between : {false, true}) {
        Builder b(3);
        const auto a = b.value(0, t3::Op::EntryLoad, 32, 0);
        const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        const auto mark = b.value(1, t3::Op::Const, 64, 0x99);
        t3::Inst index;
        index.op = t3::Op::Lift;
        index.type = {t3::Type::Int, 64};
        index.lifted.op = Opcode::Index;
        index.lifted.width = 32;
        index.lifted.is_signed = true;
        index.operands[0] = a;
        index.flags = t3::Checked;
        index.state = b.state(c, 3);
        const auto i = b.add(1, index);
        const auto write = [&] {
            t3::Inst back;
            back.op = t3::Op::WriteBack;
            back.flags = t3::Effect;
            back.state = b.state(c, 3);
            b.f.states[back.state].slots[1] = {t3::StateSlot::Kind::Value, mark};
            b.add(1, back);
        };
        if (between) write();
        t3::Inst bounds;
        bounds.op = t3::Op::CheckIndex;
        bounds.operands[0] = i;
        bounds.operands[1] = b.value(1, t3::Op::Const, 64, 10);
        bounds.flags = t3::Checked;
        bounds.state = b.state(c, 3);
        b.add(1, bounds);
        if (!between) write();
        const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = c1;
        leave.imm = 9;
        b.add(1, leave);
        const std::string what = between ? "effect before the check" : "effect behind the check";
        const auto lowered = jit::native::lower(b.f, {0});
        const auto joined = std::count_if(lowered.steps.begin(), lowered.steps.end(),
                                          [](const auto& step) { return step.sign_index; });
        check_equal(joined, between ? 0L : 1L, what + ": one check only when nothing happens in between");
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, what + " compiles: " + compiled.failure);
        const auto fake = run(*compiled.program, {0xFFFFFFFFU, 0x55, 0x77});
        check_equal(fake.left_at, t3::none, what + ": a negative index deoptimizes");
        check_equal(fake.slots[1], std::uint64_t{0x55}, what + ": and writes nothing");
        check_equal(run(*compiled.program, {3, 0x55, 0x77}).slots[1], std::uint64_t{0x99}, what + ": a good index runs on");
    }
}

// An unchecked index, conversion or mask that keeps every bit is its operand:
// no code copies it, and a use of the copy counts as one of the operand, so
// that a shift a rotate takes in is still made when a frame names its copy.
NEURA_TEST(jit, tier_3_a_conversion_that_keeps_every_bit_is_its_operand) {
    if (!native_runs()) return;
    enum class Copy { Index, Convert, Mask };
    for (const auto kind : {Copy::Index, Copy::Convert, Copy::Mask}) {
        for (const bool named : {true, false}) {
            Builder b(3);
            const auto x = b.value(0, t3::Op::EntryLoad, 32, 0);
            const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
            t3::Inst jump;
            jump.op = t3::Op::Jump;
            b.add(0, jump);
            const auto lifted = [&](Opcode op, std::uint32_t first, std::uint32_t second, unsigned type) {
                t3::Inst in;
                in.op = t3::Op::Lift;
                in.type = {t3::Type::Int, static_cast<std::uint8_t>(type)};
                in.lifted.op = op;
                in.lifted.width = 32;
                in.lifted.to_width = 64;
                in.operands[0] = first;
                in.operands[1] = second;
                return b.add(1, in);
            };
            const auto low = lifted(Opcode::ShiftRight, x, b.value(1, t3::Op::Const, 32, 7), 32);
            const auto high = lifted(Opcode::ShiftLeft, x, b.value(1, t3::Op::Const, 32, 25), 32);
            const auto copy = kind == Copy::Index     ? lifted(Opcode::Index, high, t3::none, 64)
                              : kind == Copy::Convert ? lifted(Opcode::ConvertInteger, high, t3::none, 64)
                                                      : b.value(1, t3::Op::Mask, 32, 32, high);
            const auto rotated = lifted(Opcode::BitOr, low, copy, 32);
            const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
            t3::Inst back;
            back.op = t3::Op::WriteBack;
            back.flags = t3::Effect;
            back.state = b.state(c1, 3);
            if (named) b.f.states[back.state].slots[1] = {t3::StateSlot::Kind::Value, copy};
            b.f.states[back.state].slots[2] = {t3::StateSlot::Kind::Value, rotated};
            b.add(1, back);
            t3::Inst leave;
            leave.op = t3::Op::Leave;
            leave.operands[0] = c1;
            leave.imm = 9;
            b.add(1, leave);
            const auto what = "copy " + std::to_string(static_cast<int>(kind)) + (named ? ", named" : "");
            const auto lowered = jit::native::lower(b.f, {0});
            const auto lifts = std::count_if(lowered.steps.begin(), lowered.steps.end(), [](const auto& step) {
                return step.kind == jit::native::Kind::Lift || step.kind == jit::native::Kind::Mask;
            });
            check_equal(lifts, named ? 1L : 0L, what + ": only a shift that a frame names is made beside the rotate");
            const auto compiled = compile(std::move(b.f));
            check(compiled.program != nullptr, what + " compiles: " + compiled.failure);
            for (const auto value : boundary_values(32, false)) {
                const auto fake = run(*compiled.program, {value, 0x55, 0x77});
                const auto word = static_cast<std::uint32_t>(value);
                check_equal(fake.slots[1], named ? std::uint64_t{word << 25} : std::uint64_t{0x55}, what + ": the copy");
                check_equal(fake.slots[2], std::uint64_t{(word >> 7) | (word << 25)}, what + ": the rotate");
            }
        }
    }
}

// ~x & y is one instruction where the processor has it (Features::bmi), when
// nothing else reads the complement; the values are the same either way.
NEURA_TEST(jit, tier_3_a_complement_and_a_mask_are_one_operation_when_nothing_else_reads_the_complement) {
    if (!native_runs()) return;
    for (const unsigned width : {8U, 32U, 64U}) {
        for (const bool complement_first : {true, false}) {
            for (const bool named : {false, true}) {
                Builder b(4);
                const auto x = b.value(0, t3::Op::EntryLoad, width, 0);
                const auto y = b.value(0, t3::Op::EntryLoad, width, 1);
                const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
                t3::Inst jump;
                jump.op = t3::Op::Jump;
                b.add(0, jump);
                const auto lifted = [&](Opcode op, std::uint32_t first, std::uint32_t second) {
                    t3::Inst in;
                    in.op = t3::Op::Lift;
                    in.type = {t3::Type::Int, static_cast<std::uint8_t>(width)};
                    in.lifted.op = op;
                    in.lifted.width = static_cast<std::uint8_t>(width);
                    in.operands[0] = first;
                    in.operands[1] = second;
                    return b.add(1, in);
                };
                const auto complement = lifted(Opcode::BitNot, x, t3::none);
                const auto both = complement_first ? lifted(Opcode::BitAnd, complement, y)
                                                   : lifted(Opcode::BitAnd, y, complement);
                const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
                t3::Inst back;
                back.op = t3::Op::WriteBack;
                back.flags = t3::Effect;
                back.state = b.state(c1, 4);
                // The operands too, so that the result cannot take their registers.
                b.f.states[back.state].slots[0] = {t3::StateSlot::Kind::Value, y};
                b.f.states[back.state].slots[1] = {t3::StateSlot::Kind::Value, x};
                b.f.states[back.state].slots[2] = {t3::StateSlot::Kind::Value, both};
                if (named) b.f.states[back.state].slots[3] = {t3::StateSlot::Kind::Value, complement};
                b.add(1, back);
                t3::Inst leave;
                leave.op = t3::Op::Leave;
                leave.operands[0] = c1;
                leave.imm = 9;
                b.add(1, leave);
                const auto what = "~x & y at " + std::to_string(width) + (complement_first ? "" : ", swapped") +
                                  (named ? ", named" : "");
                const auto lowered = jit::native::lower(b.f, {0});
                const auto single = std::count_if(lowered.steps.begin(), lowered.steps.end(), [](const auto& step) {
                    return step.kind == jit::native::Kind::AndNot;
                });
                check_equal(single, jit::native::features().bmi && !named ? 1L : 0L, what + ": operations");
                const auto compiled = compile(std::move(b.f));
                check(compiled.program != nullptr, what + " compiles: " + compiled.failure);
                const auto all = width == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1;
                for (const auto first : boundary_values(width, false)) {
                    for (const auto second : boundary_values(width, false)) {
                        const auto fake = run(*compiled.program, {first, second, 0x55, 0x77});
                        check_equal(fake.slots[0], second, what + ": y");
                        check_equal(fake.slots[1], first, what + ": x");
                        check_equal(fake.slots[2], ~first & second & all, what + ": the result");
                        check_equal(fake.slots[3], named ? ~first & all : std::uint64_t{0x77}, what + ": the complement");
                    }
                }
            }
        }
    }
}

NEURA_TEST(jit, tier_3_each_check_keeps_every_recovery_name_and_one_use_per_register) {
    if (!native_runs()) return;
    Builder b(6);
    const auto x = b.value(0, t3::Op::EntryLoad, 64, 0);
    const auto y = b.value(0, t3::Op::EntryLoad, 64, 1);
    const auto c = b.value(0, t3::Op::EntryCounter, 64);
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    const auto alias = b.value(1, t3::Op::Mask, 64, 64, x);
    const auto constant = b.value(1, t3::Op::Const, 64, 37);
    // The mask and x share a register. Name the mask first and change
    // the first register at the next check so use indices must be local.
    for (std::uint32_t i = 0; i < 2; ++i) {
        t3::Inst budget;
        budget.op = t3::Op::Budget;
        budget.operands[0] = c;
        budget.imm = i + 1;
        budget.flags = t3::Checked;
        budget.state = b.state(c, i);
        const std::uint32_t names[] = {i ? y : alias, x, alias, y, constant, constant};
        auto& slots = b.f.states[budget.state].slots;
        for (std::size_t j = 0; j < slots.size(); ++j) slots[j] = {t3::StateSlot::Kind::Value, names[j]};
        b.add(1, budget);
    }
    t3::Inst leave;
    leave.op = t3::Op::Leave;
    leave.operands[0] = c;
    leave.imm = 2;
    b.add(1, leave);
    const auto lowered = jit::native::lower(b.f, {0});
    for (const auto& inst : lowered.function.blocks[1].insts) {
        const auto& step = lowered.steps[inst.opcode];
        if (step.kind != jit::native::Kind::Budget) continue;
        check(inst.state_uses.size() == 2 && step.state_values.size() == 3 && step.state_constants.size() == 1,
              "record each register, name and constant once per check");
    }
    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "the two checks compile: " + compiled.failure);
    for (std::uint32_t room = 0; room < 2; ++room) {
        const auto fake = run(*compiled.program, {101, 203, 0, 0, 0, 0}, room);
        check_equal(fake.deopt_state, room, "the first check without room deoptimizes");
        check(fake.deopt_values.at(x) == 101 && fake.deopt_values.at(alias) == 101 &&
                  fake.deopt_values.at(y) == 203 && fake.deopt_values.at(constant) == 37,
              "both checks recover the two names for x, y and the constant");
    }
}

NEURA_TEST(jit, tier_3_recovery_only_entry_loads_stay_in_the_frame_until_a_loop_deoptimizes) {
    if (!native_runs()) return;
    for (const bool data_use : {false, true}) {
        Builder b(1);
        const auto cold = b.value(0, t3::Op::EntryLoad, 64, 0);
        const auto entry_count = b.value(0, t3::Op::EntryCounter, 64, 0);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        b.f.blocks[1].preds.push_back(1);
        b.f.blocks[1].succs.push_back(1);
        t3::Inst phi;
        phi.op = t3::Op::Phi;
        phi.type = {t3::Type::Int, 64};
        phi.extra = static_cast<std::uint32_t>(b.f.extras.size());
        phi.count = 2;
        b.f.extras.insert(b.f.extras.end(), {entry_count, t3::none});
        const auto count = b.add(1, phi);
        if (data_use) {
            t3::Inst add;
            add.op = t3::Op::Lift;
            add.type = {t3::Type::Int, 64};
            add.lifted.op = Opcode::AddWrapping;
            add.lifted.width = 64;
            add.operands[0] = cold;
            add.operands[1] = cold;
            b.add(1, add);
        }
        t3::Inst budget;
        budget.op = t3::Op::Budget;
        budget.operands[0] = count;
        budget.imm = 1;
        budget.flags = t3::Checked;
        budget.state = b.state(count, 3);
        b.f.states[budget.state].slots[0] = {t3::StateSlot::Kind::Value, cold};
        b.add(1, budget);
        const auto next = b.value(1, t3::Op::CounterAdd, 64, 1, count);
        b.f.extras[phi.extra + 1] = next;
        b.add(1, jump);
        const auto lowered = jit::native::lower(b.f, {0});
        const auto entry_loads = std::count_if(lowered.function.blocks[0].insts.begin(),
                                              lowered.function.blocks[0].insts.end(), [&](const auto& inst) {
            return lowered.steps[inst.opcode].kind == jit::native::Kind::EntryLoad;
        });
        check_equal(entry_loads, data_use ? 1L : 0L, "only an actual data use keeps the load at entry");
        const auto allocation = jit::mir::allocate(lowered.function);
        if (!data_use) {
            for (std::size_t block = 0; block < lowered.function.blocks.size(); ++block) {
                for (std::size_t index = 0; index < lowered.function.blocks[block].insts.size(); ++index) {
                    const auto& inst = lowered.function.blocks[block].insts[index];
                    if (lowered.steps[inst.opcode].kind != jit::native::Kind::Budget) continue;
                    const auto location = allocation.blocks[block].insts[index].state_uses.at(0);
                    check(location.kind == jit::mir::LocKind::FrameSlot && location.index == 0,
                          "the hot loop's recovery value stays in its original frame home");
                }
            }
        }
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "the recovery loop compiles: " + compiled.failure);
        for (const auto value : {std::uint64_t{0}, std::uint64_t{42}, ~std::uint64_t{0}}) {
            const auto fake = run(*compiled.program, {value}, 4000);
            check_equal(fake.deopt_counter, std::uint64_t{4000}, "the hot loop deoptimizes at the exact step limit");
            check_equal(fake.deopt_values.at(cold), value, "deoptimization recovers the original cold word");
        }
    }
}

NEURA_TEST(jit, tier_3_spills_no_value_into_a_slot_that_holds_another) {
    if (!native_runs()) return;
    // entry: v = slot 0, slot 1 (both read), C; block 1:
    //   w = v + 1 (wrapping); slot 0 = w, slot 1 = v (`old = x; x = x + 1`)
    //   C + 1; WriteBack {0: w, 1: v}; h = Helper(v) (clobbers every
    //   caller-saved register: v lives across it in a callee-saved register
    //   or its stack location); r = v + h; C + 1; WriteBack {0: w, 1: v,
    //   2: r}; Leave.
    // v is the entry value of slot 0, so that slot is a candidate home; but
    // slot 0 holds w at the helper, where v is live: v's home can only be
    // slot 1. Six more values live across the helper keep the callee-saved
    // registers busy, so v is spilled.
    static const nvr::Exit exit{};
    Builder b(10);
    b.f.exits.push_back(&exit);
    std::vector<std::uint32_t> loads;
    for (std::uint32_t r = 0; r < 9; ++r) loads.push_back(b.value(0, t3::Op::EntryLoad, 64, r == 1 ? 0 : r));
    const auto v = loads[0];
    const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    lift::Instruction add;
    add.op = Opcode::AddWrapping;
    add.width = 64;
    t3::Inst plus;
    plus.op = t3::Op::Lift;
    plus.lifted = add;
    plus.type = {t3::Type::Int, 64};
    plus.operands[0] = v;
    const auto one = b.value(1, t3::Op::Const, 1, 1);
    plus.operands[1] = one;
    const auto w = b.add(1, plus);
    const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
    const auto commit = b.state(c1, 2);
    b.f.states[commit].slots[0] = {t3::StateSlot::Kind::Value, w};
    b.f.states[commit].slots[1] = {t3::StateSlot::Kind::Value, v};
    t3::Inst back;
    back.op = t3::Op::WriteBack;
    back.state = commit;
    b.add(1, back);
    t3::Inst helper;
    helper.op = t3::Op::Helper;
    helper.type = {t3::Type::Int, 64};
    helper.operands[0] = c1;
    helper.aux = 0;
    helper.state = commit;
    helper.extra = static_cast<std::uint32_t>(b.f.extras.size());
    helper.count = 1;
    b.f.extras.push_back(v);
    const auto h = b.add(1, helper);
    // Values live across the helper: the other loads, summed after it.
    plus.operands[0] = v;
    plus.operands[1] = h;
    auto sum = b.add(1, plus);
    for (std::uint32_t k = 2; k < loads.size(); ++k) {
        plus.operands[0] = sum;
        plus.operands[1] = loads[k];
        sum = b.add(1, plus);
    }
    const auto c2 = b.value(1, t3::Op::CounterAdd, 64, 1, c1);
    const auto done = b.state(c2, 3);
    b.f.states[done].slots[0] = {t3::StateSlot::Kind::Value, w};
    b.f.states[done].slots[1] = {t3::StateSlot::Kind::Value, v};
    b.f.states[done].slots[9] = {t3::StateSlot::Kind::Value, sum};
    back.state = done;
    b.add(1, back);
    t3::Inst leave;
    leave.op = t3::Op::Leave;
    leave.operands[0] = c2;
    leave.imm = 4;
    b.add(1, leave);
    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "the function compiles: " + compiled.failure);
    const std::vector<std::uint64_t> frame{40, 0, 2, 3, 4, 5, 6, 7, 8, 0};
    const auto fake = run(*compiled.program, frame);
    check(fake.helper_slots.size() == frame.size() && fake.helper_slots[0] == 41 && fake.helper_slots[1] == 40,
          "the helper sees slot 0 = x + 1 and slot 1 = the old x");
    check_equal(fake.helper_block, 2U, "the helper sees the block of its state");
    check_equal(fake.helper_counter, std::uint64_t{1}, "the helper sees the block's step");
    check_equal(fake.left_at, 4U, "the code leaves at block 4");
    check_equal(fake.slots[0], std::uint64_t{41}, "slot 0 after the helper");
    check_equal(fake.slots[1], std::uint64_t{40}, "slot 1 after the helper");
    check_equal(fake.slots[9], std::uint64_t{40 + 1040 + 2 + 3 + 4 + 5 + 6 + 7 + 8}, "the sum read v after the helper");
}

NEURA_TEST(jit, tier_3_leaves_no_spilled_value_in_a_slot_a_later_state_calls_unchanged) {
    if (!native_runs()) return;
    // Slot 0 (`a`) holds e at entry. Block 1: v = e + 3 (`a := v`; e is
    // dead from here on, so slot 0 is free for v). Block 2: a check whose
    // state says slot 0 = v, so slot 0 is a home v may have; then 20 values
    // made and summed, while v (used last) is live: v is spilled; then
    // w = v + the sum, and `a := e` again (the program's copy of it, which no
    // state names). Block 3: a check that fails, whose state says slot 0 is
    // unchanged (the frame holds e) and slot 1 = w. v is dead at block 3, so
    // only the slot's later state forbids the home: a spill of v there would
    // leave v's bits in slot 0 at the deoptimization.
    constexpr std::uint32_t fillers = 20;
    Builder b(2 + fillers);
    b.f.blocks.resize(4);
    b.f.blocks[1].succs = {2};
    b.f.blocks[2].preds = {1};
    b.f.blocks[2].succs = {3};
    b.f.blocks[3].preds = {2};
    const auto e = b.value(0, t3::Op::EntryLoad, 64, 0);
    std::vector<std::uint32_t> loads;
    for (std::uint32_t r = 0; r < fillers; ++r) loads.push_back(b.value(0, t3::Op::EntryLoad, 64, 2 + r));
    const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    lift::Instruction add;
    add.op = Opcode::AddWrapping;
    add.width = 64;
    t3::Inst plus;
    plus.op = t3::Op::Lift;
    plus.lifted = add;
    plus.type = {t3::Type::Int, 64};
    plus.operands[0] = e;
    plus.operands[1] = b.value(1, t3::Op::Const, 2, 3);
    const auto v = b.add(1, plus);
    const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
    b.add(1, jump);
    // Block 2.
    const auto entry2 = b.state(c1, 2);
    b.f.states[entry2].slots[0] = {t3::StateSlot::Kind::Value, v};
    t3::Inst guard;
    guard.op = t3::Op::Guard;
    guard.flags = t3::Checked;
    guard.operands[0] = b.value(2, t3::Op::Const, 1, 1);
    guard.state = entry2;
    b.add(2, guard);
    // Twenty values live at once, each needing a register, none with a
    // frame slot of its own.
    const auto seven = b.value(2, t3::Op::Const, 3, 7);
    std::vector<std::uint32_t> values;
    for (const auto load : loads) {
        plus.operands[0] = load;
        plus.operands[1] = seven;
        values.push_back(b.add(2, plus));
    }
    auto sum = values[0];
    for (std::uint32_t k = 1; k < values.size(); ++k) {
        plus.operands[0] = sum;
        plus.operands[1] = values[k];
        sum = b.add(2, plus);
    }
    plus.operands[0] = v;
    plus.operands[1] = sum;
    const auto w = b.add(2, plus);
    const auto c2 = b.value(2, t3::Op::CounterAdd, 64, 1, c1);
    b.add(2, jump);
    // Block 3.
    const auto entry3 = b.state(c2, 3);
    b.f.states[entry3].slots[1] = {t3::StateSlot::Kind::Value, w};
    guard.operands[0] = b.value(3, t3::Op::Const, 1, 0);
    guard.state = entry3;
    b.add(3, guard);
    t3::Inst leave;
    leave.op = t3::Op::Leave;
    leave.operands[0] = c2;
    leave.imm = 4;
    b.add(3, leave);
    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "the function compiles: " + compiled.failure);
    std::vector<std::uint64_t> frame(2 + fillers, 0);
    frame[0] = 100;
    std::uint64_t total = 0;
    for (std::uint32_t r = 0; r < fillers; ++r) {
        frame[2 + r] = 1000 + r;
        total += 1000 + r + 7;
    }
    const auto fake = run(*compiled.program, frame);
    check_equal(fake.deopt_state, entry3, "the run deoptimizes at block 3");
    check_equal(fake.deopt_values.at(w), std::uint64_t{103} + total, "the state's w");
    check_equal(fake.slots[0], std::uint64_t{100}, "slot 0 still holds its entry value");
}

// entry: a = slot 0, b = slot 1, C; then block 1: r = Gather of `lanes`
// ((0: a, 1: b), bit) pairs; C + 1; WriteBack slot 2 = r; Leave at block 9.
t3::Function gather_function(const std::vector<std::pair<unsigned, unsigned>>& lanes) {
    Builder b(3);
    const std::uint32_t sources[] = {b.value(0, t3::Op::EntryLoad, 64, 0), b.value(0, t3::Op::EntryLoad, 64, 1)};
    const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    t3::Inst gather;
    gather.op = t3::Op::Gather;
    gather.imm = lanes.size();
    gather.type = {t3::Type::Int, static_cast<std::uint8_t>(lanes.size())};
    gather.extra = static_cast<std::uint32_t>(b.f.extras.size());
    gather.count = static_cast<std::uint32_t>(2 * lanes.size());
    for (const auto& [source, bit] : lanes) {
        b.f.extras.push_back(sources[source]);
        b.f.extras.push_back(bit);
    }
    const auto r = b.add(1, gather);
    const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
    const auto commit = b.state(c1, 3);
    b.f.states[commit].slots[2] = {t3::StateSlot::Kind::Value, r};
    b.f.states[commit].flags[2] = {t3::StateFlag::Kind::One, 0};
    t3::Inst back;
    back.op = t3::Op::WriteBack;
    back.flags = t3::Effect;
    back.state = commit;
    b.add(1, back);
    t3::Inst leave;
    leave.op = t3::Op::Leave;
    leave.operands[0] = c1;
    leave.imm = 9;
    b.add(1, leave);
    return std::move(b.f);
}

// A Gather is compiled as runs of one source's bits in order, each with its
// last bit repeated (src/jit/gather_runs.hpp): sign extensions, shifts by a
// constant, bit tests and fields take shifts. Every shape gives the lanes of
// the bit-by-bit definition, and one of several sources does too.
NEURA_TEST(jit, tier_3_gathers_match_the_bit_by_bit_definition) {
    if (!native_runs()) return;
    using Lanes = std::vector<std::pair<unsigned, unsigned>>;
    const auto run_of = [](Lanes& lanes, unsigned source, unsigned first, unsigned length, unsigned repeat) {
        for (unsigned i = 0; i < length; ++i) lanes.emplace_back(source, first + i);
        for (unsigned i = 0; i < repeat; ++i) lanes.emplace_back(source, first + length - 1);
    };
    std::vector<std::pair<std::string, Lanes>> shapes;
    const auto shape = [&](const std::string& name, std::initializer_list<std::array<unsigned, 4>> runs) {
        Lanes lanes;
        for (const auto& r : runs) run_of(lanes, r[0], r[1], r[2], r[3]);
        shapes.emplace_back(name, std::move(lanes));
    };
    // Sign extensions from every width class, to 64 lanes and to fewer.
    for (const unsigned from : {1U, 2U, 8U, 16U, 17U, 31U, 32U, 33U, 63U}) {
        shape("sign extension of " + std::to_string(from) + " to 64", {{0, 0, from, 64 - from}});
        if (from < 40) shape("sign extension of " + std::to_string(from) + " to 40", {{0, 0, from, 40 - from}});
    }
    // Arithmetic and logical shifts by a constant, and one bit.
    for (const unsigned k : {1U, 7U, 31U, 32U, 33U, 63U}) {
        shape("arithmetic shift by " + std::to_string(k), {{0, k, 64 - k, k}});
        shape("logical shift by " + std::to_string(k), {{0, k, 64 - k, 0}});
        shape("bit " + std::to_string(k), {{0, k, 1, 0}});
        shape("bit " + std::to_string(k) + " in every lane", {{0, k, 1, 63}});
    }
    // Fields inside a register, with and without their sign.
    shape("a field of 12 from bit 20", {{0, 20, 12, 0}});
    shape("a signed field of 12 from bit 20", {{0, 20, 12, 21}});
    shape("a field of 40 from bit 8", {{0, 8, 40, 0}});
    shape("a signed field of 40 from bit 8, 50 lanes", {{0, 8, 40, 10}});
    // Several runs, of one source and of two.
    shape("two halves exchanged", {{0, 32, 32, 0}, {0, 0, 32, 0}});
    shape("halves of two sources", {{0, 0, 32, 0}, {1, 0, 32, 0}});
    shape("bytes of two sources with their signs", {{1, 0, 8, 8}, {0, 8, 8, 8}, {1, 56, 8, 24}});
    shape("bits out of order", {{0, 5, 1, 0}, {0, 3, 1, 0}, {1, 63, 1, 0}, {0, 0, 1, 0}, {1, 1, 1, 0}});
    shape("a bit of each source in turn", {{0, 63, 1, 0}, {1, 63, 1, 0}, {0, 0, 1, 0}, {1, 0, 1, 0}});
    const auto values = boundary_values(64, false);
    std::size_t cases = 0;
    std::size_t failures = 0;
    std::string first;
    for (const auto& [name, lanes] : shapes) {
        const auto compiled = compile(gather_function(lanes));
        check(compiled.program != nullptr, name + " compiles: " + compiled.failure);
        if (!compiled.program) continue;
        for (const auto a : values) {
            for (const std::uint64_t b : std::initializer_list<std::uint64_t>{a, ~a, 0x8000000080008081ULL, 0x0123456789ABCDEFULL}) {
                const std::uint64_t sources[] = {a, b};
                std::uint64_t expected = 0;
                for (std::size_t i = 0; i < lanes.size(); ++i) {
                    expected |= ((sources[lanes[i].first] >> lanes[i].second) & 1U) << i;
                }
                const auto fake = run(*compiled.program, {a, b, 0x77});
                ++cases;
                if (fake.left_at == 9 && fake.slots[2] == expected && fake.slots[0] == a && fake.slots[1] == b) continue;
                if (failures++ == 0) {
                    first = name + " a=" + std::to_string(a) + " b=" + std::to_string(b) + ": result " +
                            std::to_string(fake.slots[2]) + ", the lanes give " + std::to_string(expected);
                }
            }
        }
    }
    check(failures == 0, "every gather gives its lanes: " + first);
    check(cases > 2000, "the shapes ran");
}

// NEURA_TIER3_CPU=baseline leaves out what the code would take from the
// processor, and unset takes AVX where the processor has it. The setting is
// read once in a process, so this test runs itself again for each.
NEURA_TEST(jit, tier_3_the_baseline_setting_leaves_the_processors_features_out) {
#if defined(__linux__) && defined(__x86_64__)
    if (!native_runs()) return;
    constexpr const char* name = "tier_3_the_baseline_setting_leaves_the_processors_features_out";
    constexpr const char* marker = "NEURA_TEST_CPU_SETTING";
    if (const char* setting = std::getenv(marker)) {
        const bool baseline = std::string_view(setting) == "baseline";
        __builtin_cpu_init();
        const bool avx = !baseline && __builtin_cpu_supports("avx") != 0;
        const bool bmi = !baseline && __builtin_cpu_supports("bmi") != 0 && __builtin_cpu_supports("bmi2") != 0;
        const bool ssse3 = !baseline && __builtin_cpu_supports("ssse3") != 0;
        check_equal(jit::native::features().avx, avx, "AVX");
        check_equal(jit::native::features().ssse3, ssse3, "SSSE3");
        check_equal(jit::native::features().bmi, bmi, "BMI1 and BMI2");
        // a + b with a in the frame state after it, so that the sum cannot
        // take the register of a: vaddsd with AVX, a move and addsd without.
        Builder b(3);
        const auto real = [&](std::uint32_t id) { b.f.insts[id].type = {t3::Type::F64, 64}; return id; };
        const auto x = real(b.value(0, t3::Op::EntryLoad, 64, 0));
        const auto y = real(b.value(0, t3::Op::EntryLoad, 64, 1));
        const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
        t3::Inst jump;
        jump.op = t3::Op::Jump;
        b.add(0, jump);
        const auto lifted = [&](Opcode op, std::uint32_t first, std::uint32_t second) {
            t3::Inst in;
            in.op = t3::Op::Lift;
            in.type = {t3::Type::F64, 64};
            in.lifted.op = op;
            in.lifted.width = 64;
            in.lifted.format = lift::FloatType::Binary64;
            in.operands[0] = first;
            in.operands[1] = second;
            return b.add(1, in);
        };
        const auto sum = lifted(Opcode::FloatAdd, x, y);
        const auto product = lifted(Opcode::FloatMultiply, sum, x);
        const auto last = lifted(Opcode::FloatSubtract, product, sum);
        const auto c1 = b.value(1, t3::Op::CounterAdd, 64, 1, c);
        t3::Inst back;
        back.op = t3::Op::WriteBack;
        back.flags = t3::Effect;
        back.state = b.state(c1, 3);
        b.f.states[back.state].slots[0] = {t3::StateSlot::Kind::Value, sum};
        b.f.states[back.state].slots[1] = {t3::StateSlot::Kind::Value, product};
        b.f.states[back.state].slots[2] = {t3::StateSlot::Kind::Value, last};
        b.add(1, back);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = c1;
        leave.imm = 9;
        b.add(1, leave);
        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "the function compiles: " + compiled.failure);
        // VEX in two bytes (C5), then R.vvvv.L.pp with pp = F2, then the
        // opcode of an addition, a multiplication or a subtraction.
        unsigned found = 0;
        for (std::size_t i = 0; i + 2 < compiled.bytes.size(); ++i) {
            const auto opcode = compiled.bytes[i + 2];
            found += compiled.bytes[i] == 0xC5 && (compiled.bytes[i + 1] & 7U) == 3 &&
                     (opcode == 0x58 || opcode == 0x59 || opcode == 0x5C);
        }
        check(avx ? found != 0 : found == 0, "three-operand floats in the code: " + std::to_string(found));
        const auto word = [](double value) { return std::bit_cast<std::uint64_t>(value); };
        const auto fake = run(*compiled.program, {word(1.5), word(2.25), 0});
        check_equal(fake.slots[0], word(3.75), "the sum");
        check_equal(fake.slots[1], word(5.625), "the product");
        check_equal(fake.slots[2], word(1.875), "the difference");
        return;
    }
    const auto source = environment.source_dir.string();
    for (const auto* setting : {"unset", "baseline"}) {
        const auto child = ::fork();
        check(child >= 0, "fork");
        if (child == 0) {
            if (std::string_view(setting) == "unset") ::unsetenv("NEURA_TIER3_CPU");
            else ::setenv("NEURA_TIER3_CPU", setting, 1);
            ::setenv(marker, setting, 1);
            ::execl("/proc/self/exe", "neura_backend_tests", "jit", source.c_str(), name, static_cast<char*>(nullptr));
            ::_exit(127);
        }
        int status = 0;
        check(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              std::string("NEURA_TIER3_CPU ") + setting);
    }
#endif
}

// The hash of a text of every length up to 300 bytes at every alignment, and
// with its last byte the last before a page that cannot be read, on the code
// for this processor and on the baseline's.
NEURA_TEST(jit, tier_3_the_hash_of_a_text_reads_its_bytes_and_no_others) {
#if defined(__linux__) && defined(__x86_64__)
    using H = nvm::Heap;
    if (!native_runs()) return;
    Builder b(2);
    const auto text = b.value(0, t3::Op::EntryLoad, 64, 0);
    b.f.insts[text].type = b.f.slot_types[0] = {t3::Type::Ptr, 0};
    const auto counter = b.value(0, t3::Op::EntryCounter, 64, 0);
    const auto kernel_steps = b.value(0, t3::Op::EntryCounter, 64, 1);
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    t3::Inst hash;
    hash.op = t3::Op::TextKernel;
    hash.type = {t3::Type::Int, 32};
    hash.flags = t3::Checked;
    hash.imm = static_cast<std::uint64_t>(t3::TextKernelKind::HashString);
    hash.aux = 1;
    hash.state = b.state(counter, 0);
    hash.operands[0] = counter;
    hash.operands[1] = text;
    hash.operands[2] = kernel_steps;
    const auto hashed = b.add(1, hash);
    t3::Inst back;
    back.op = t3::Op::WriteBack;
    back.flags = t3::Effect;
    back.state = b.state(counter, 3);
    b.f.states[back.state].slots[1] = {t3::StateSlot::Kind::Value, hashed};
    b.add(1, back);
    t3::Inst leave;
    leave.op = t3::Op::Leave;
    leave.operands[0] = counter;
    leave.imm = 9;
    b.add(1, leave);
    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "the hash compiles: " + compiled.failure);

    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    auto* const pages = static_cast<unsigned char*>(
        ::mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(pages != MAP_FAILED && ::mprotect(pages + page, page, PROT_NONE) == 0, "two pages");
    std::uint32_t random = 7;
    for (std::uint64_t length = 0; length <= 300; ++length) {
        // `after` bytes follow the text: none, then one more at a time.
        for (std::size_t after = 0; after < 16; ++after) {
            auto* const entry = pages + page - after - length - H::inline_data_offset();
            std::memset(pages, 0xA5, page);
            std::memcpy(entry + H::length_offset(), &length, sizeof(length));
            std::uint32_t expected = 0;
            for (std::uint64_t i = 0; i < length; ++i) {
                random = random * 1103515245U + 12345U;
                const auto byte = static_cast<unsigned char>(after == 1 ? 0xFF : random >> 16);
                entry[H::inline_data_offset() + i] = byte;
                expected = expected * 31U + byte;
            }
            const auto fake = run(*compiled.program, {reinterpret_cast<std::uintptr_t>(entry), 0});
            check_equal(fake.left_at, 9U, "the frame leaves");
            check_equal(fake.slots[1], std::uint64_t{expected},
                        "the hash of " + std::to_string(length) + " bytes, " + std::to_string(after) + " before the page's end");
        }
    }
    ::munmap(pages, 2 * page);

    const char* setting = std::getenv("NEURA_TIER3_CPU");
    if (setting != nullptr && std::string_view(setting) == "baseline") return;
    const auto source = environment.source_dir.string();
    const auto child = ::fork();
    check(child >= 0, "fork");
    if (child == 0) {
        ::setenv("NEURA_TIER3_CPU", "baseline", 1);
        ::execl("/proc/self/exe", "neura_backend_tests", "jit", source.c_str(),
                "tier_3_the_hash_of_a_text_reads_its_bytes_and_no_others", static_cast<char*>(nullptr));
        ::_exit(127);
    }
    int status = 0;
    check(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "the hashes with the baseline's instructions");
#endif
}

// What the tests of a loop's code add to Builder.
struct LoopBuilder : Builder {
    using Builder::Builder;

    std::uint32_t phi(std::uint32_t block, std::initializer_list<std::uint32_t> inputs) {
        t3::Inst in;
        in.op = t3::Op::Phi;
        in.type = {t3::Type::Int, 64};
        in.extra = static_cast<std::uint32_t>(f.extras.size());
        in.count = static_cast<std::uint32_t>(inputs.size());
        f.extras.insert(f.extras.end(), inputs);
        return add(block, in);
    }

    void set_input(std::uint32_t phi, std::uint32_t at, std::uint32_t value) { f.extras[f.insts[phi].extra + at] = value; }

    std::uint32_t lift(std::uint32_t block, Opcode op, unsigned width, std::uint32_t x, std::uint32_t y) {
        t3::Inst in;
        in.op = t3::Op::Lift;
        in.type = {t3::Type::Int, static_cast<std::uint8_t>(width)};
        in.lifted.op = op;
        in.lifted.width = static_cast<std::uint8_t>(width);
        in.operands[0] = x;
        in.operands[1] = y;
        return add(block, in);
    }

    void branch(std::uint32_t block, std::uint32_t condition) {
        t3::Inst in;
        in.op = t3::Op::Branch;
        in.operands[0] = condition;
        add(block, in);
    }

    void jump(std::uint32_t block) {
        t3::Inst in;
        in.op = t3::Op::Jump;
        add(block, in);
    }

    // Writes `value` to slot 2 and leaves at block 9.
    void leave_with(std::uint32_t block, std::uint32_t value, std::uint32_t counter) {
        const auto next = this->value(block, t3::Op::CounterAdd, 64, 1, counter);
        const auto commit = state(next, 3);
        f.states[commit].slots[2] = {t3::StateSlot::Kind::Value, value};
        f.states[commit].flags[2] = {t3::StateFlag::Kind::One, 0};
        t3::Inst back;
        back.op = t3::Op::WriteBack;
        back.flags = t3::Effect;
        back.state = commit;
        add(block, back);
        t3::Inst leave;
        leave.op = t3::Op::Leave;
        leave.operands[0] = next;
        leave.imm = 9;
        add(block, leave);
    }
};

// for (i = 0, a = 0;; ++i, a += 3) with a way out in each of its three
// blocks: at i == slot 0 with i, at a == slot 1 with a, and at the end, where
// i == 9, with 77. The edges out of the first two blocks carry a move, and
// the loop goes on behind them: their code comes behind every other block's.
// The last block's edge out stays, as nothing of the loop is behind it.
NEURA_TEST(jit, tier_3_lays_the_ways_out_of_a_loops_middle_behind_its_code) {
    if (!native_runs()) return;
    LoopBuilder b(3);
    b.f.blocks.resize(5);
    b.f.blocks[1].preds = {0, 3};
    b.f.blocks[1].succs = {4, 2};
    b.f.blocks[2].preds = {1};
    b.f.blocks[2].succs = {4, 3};
    b.f.blocks[3].preds = {2};
    b.f.blocks[3].succs = {1, 4};
    b.f.blocks[4].preds = {1, 2, 3};
    const auto first = b.value(0, t3::Op::EntryLoad, 64, 0);
    const auto second = b.value(0, t3::Op::EntryLoad, 64, 1);
    const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
    const auto zero = b.value(0, t3::Op::Const, 64, 0);
    t3::Inst jump;
    jump.op = t3::Op::Jump;
    b.add(0, jump);
    const auto i = b.phi(1, {zero, t3::none});
    const auto a = b.phi(1, {zero, t3::none});
    b.branch(1, b.lift(1, Opcode::Equal, 1, i, first));
    b.branch(2, b.lift(2, Opcode::Equal, 1, a, second));
    const auto one = b.value(3, t3::Op::Const, 64, 1);
    const auto three = b.value(3, t3::Op::Const, 64, 3);
    const auto nine = b.value(3, t3::Op::Const, 64, 9);
    const auto last = b.value(3, t3::Op::Const, 64, 77);
    b.f.extras[b.f.insts[i].extra + 1] = b.lift(3, Opcode::AddWrapping, 64, i, one);
    b.f.extras[b.f.insts[a].extra + 1] = b.lift(3, Opcode::AddWrapping, 64, a, three);
    b.branch(3, b.lift(3, Opcode::NotEqual, 1, i, nine));
    const auto out = b.phi(4, {i, a, last});
    b.leave_with(4, out, c);

    const auto lowered = jit::native::lower(b.f, {0});
    const auto& blocks = lowered.function.blocks;
    check_equal(blocks.size(), std::size_t{9}, "five blocks and four edges of their own");
    auto sorted = lowered.code_order;
    std::ranges::sort(sorted);
    for (std::uint32_t k = 0; k < 9; ++k) check_equal(sorted.at(k), k, "every block has its place once");
    // The heads of the loop's blocks, by their steps: 1, 3 and 5 in the
    // order of `blocks`, each with the edges that need code behind it.
    const auto place = [&](std::uint32_t block) {
        return std::ranges::find(lowered.code_order, block) - lowered.code_order.begin();
    };
    const auto exit = blocks[2].succs.at(0);
    check_equal(blocks[1].succs.at(0), 2U, "the first way out is an edge of its own");
    check_equal(blocks[3].succs.at(0), 4U, "the second way out is an edge of its own");
    check_equal(blocks[4].succs.at(0), exit, "both lead to one block");
    check_equal(place(3), place(1) + 1, "the second test follows the first");
    check_equal(place(5), place(3) + 1, "the loop's end follows the second test");
    check_equal(place(2), std::ptrdiff_t{7}, "the first way out comes behind the code");
    check_equal(place(4), std::ptrdiff_t{8}, "the second way out comes last");
    check_equal(place(7), place(6) + 1, "the edges of the loop's end stay behind it");
    check_equal(place(6), place(5) + 1, "the edges of the loop's end stay behind it");

    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "the loop compiles: " + compiled.failure);
    for (std::uint64_t x = 0; x < 12; ++x) {
        for (std::uint64_t y = 0; y < 34; ++y) {
            std::uint64_t expected = 77;
            for (std::uint64_t n = 0; n < 10; ++n) {
                if (n == x) expected = n;
                else if (3 * n == y) expected = y;
                else continue;
                break;
            }
            const auto fake = run(*compiled.program, {x, y, 0x55});
            check_equal(fake.left_at, 9U, "the loop ends");
            check_equal(fake.slots[2], expected, "with the value of the way out it took");
        }
    }
}

// for (o = 0;; ++o) { if (o == slot 0) -> 5 (50);
//     for (i = 0;;) { if (i == slot 1) -> 5 (60, or o); if (++i == 3) break; } }
// 5: slot 2 = 5's value. The second way out leaves both loops, and both go on
// behind it: its block belongs behind the outer one, unless it carries o.
NEURA_TEST(jit, tier_3_puts_a_way_out_of_two_loops_behind_both) {
    if (!native_runs()) return;
    for (const bool carry : {false, true}) {
        LoopBuilder b(3);
        b.f.blocks.resize(6);
        const auto edges = [&](std::uint32_t block, std::vector<std::uint32_t> preds, std::vector<std::uint32_t> succs) {
            b.f.blocks[block].preds.assign(preds.begin(), preds.end());
            b.f.blocks[block].succs.assign(succs.begin(), succs.end());
        };
        edges(1, {0, 4}, {5, 2});
        edges(2, {1, 3}, {5, 3});
        edges(3, {2}, {4, 2});
        edges(4, {3}, {1});
        edges(5, {1, 2}, {});
        const auto n = b.value(0, t3::Op::EntryLoad, 64, 0);
        const auto m = b.value(0, t3::Op::EntryLoad, 64, 1);
        const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
        const auto zero = b.value(0, t3::Op::Const, 64, 0);
        const auto one = b.value(0, t3::Op::Const, 64, 1);
        const auto fifty = b.value(0, t3::Op::Const, 64, 50);
        b.jump(0);
        const auto o = b.phi(1, {zero, t3::none});
        b.branch(1, b.lift(1, Opcode::Equal, 1, o, n));
        const auto i = b.phi(2, {zero, t3::none});
        // A constant of the loop is no value it carries out.
        const auto sixty = b.value(2, t3::Op::Const, 64, 60);
        b.branch(2, b.lift(2, Opcode::Equal, 1, i, m));
        const auto next = b.lift(3, Opcode::AddWrapping, 64, i, one);
        b.set_input(i, 1, next);
        b.branch(3, b.lift(3, Opcode::Equal, 1, next, b.value(3, t3::Op::Const, 64, 3)));
        b.set_input(o, 1, b.lift(4, Opcode::AddWrapping, 64, o, one));
        b.jump(4);
        b.leave_with(5, b.phi(5, {fifty, carry ? o : sixty}), c);

        const auto lowered = jit::native::lower(b.f, {0});
        const auto& blocks = lowered.function.blocks;
        const auto outer = blocks[0].succs.at(0);
        const auto inner = blocks[blocks[outer].succs.at(1)].succs.at(0);  // through the edge's own block
        const auto outer_last = *std::ranges::max_element(blocks[outer].preds);
        check(blocks[outer].succs.at(0) > outer_last, "the way out of the outer loop is behind it");
        check_equal(blocks[inner].succs.at(0) > outer_last, !carry, "the way out of both loops is behind the outer one");
        if (carry) check_equal(blocks[inner].succs.at(0), inner + 1, "a way out that carries a value stays at its test");
        check_equal(blocks[0].loop_depth, 0U, "the entry is in no loop");
        check_equal(blocks[outer].loop_depth, 1U, "the outer head is in one loop");
        check_equal(blocks[blocks[outer].succs.at(1)].loop_depth, 1U, "the edge to the inner loop is in one");
        check_equal(blocks[inner].loop_depth, 2U, "the inner head is in two loops");
        check_equal(blocks[blocks[inner].succs.at(0)].loop_depth, 0U, "the way out of both is in none");

        const auto compiled = compile(std::move(b.f));
        check(compiled.program != nullptr, "the loops compile: " + compiled.failure);
        for (std::uint64_t x = 0; x < 5; ++x) {
            for (std::uint64_t y = 0; y < 5; ++y) {
                const auto fake = run(*compiled.program, {x, y, 0x55});
                check_equal(fake.left_at, 9U, "the loops end");
                check_equal(fake.slots[2], x != 0 && y < 3 ? std::uint64_t{carry ? 0U : 60U} : std::uint64_t{50}, "the way out it took");
            }
        }
    }
}

// for (o = 0, s = 0; o != slot 0; ++o) {
//     for (i = 0, k = 60; i != slot 1;) { if (++i == 3) { k = 1; break; } }
//     s += k; }
// slot 2 = s. The way out in the inner loop's middle carries a constant: its
// block belongs behind the inner loop, and still in the outer one.
NEURA_TEST(jit, tier_3_puts_a_way_out_of_an_inner_loop_right_behind_it) {
    if (!native_runs()) return;
    LoopBuilder b(3);
    b.f.blocks.resize(6);
    const auto edges = [&](std::uint32_t block, std::vector<std::uint32_t> preds, std::vector<std::uint32_t> succs) {
        b.f.blocks[block].preds.assign(preds.begin(), preds.end());
        b.f.blocks[block].succs.assign(succs.begin(), succs.end());
    };
    edges(1, {0, 4}, {5, 2});
    edges(2, {1, 3}, {4, 3});
    edges(3, {2}, {4, 2});
    edges(4, {2, 3}, {1});
    edges(5, {1}, {});
    const auto n = b.value(0, t3::Op::EntryLoad, 64, 0);
    const auto m = b.value(0, t3::Op::EntryLoad, 64, 1);
    const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
    const auto zero = b.value(0, t3::Op::Const, 64, 0);
    const auto one = b.value(0, t3::Op::Const, 64, 1);
    const auto sixty = b.value(0, t3::Op::Const, 64, 60);
    b.jump(0);
    const auto o = b.phi(1, {zero, t3::none});
    const auto s = b.phi(1, {zero, t3::none});
    b.branch(1, b.lift(1, Opcode::Equal, 1, o, n));
    const auto i = b.phi(2, {zero, t3::none});
    b.branch(2, b.lift(2, Opcode::Equal, 1, i, m));
    const auto next = b.lift(3, Opcode::AddWrapping, 64, i, one);
    b.set_input(i, 1, next);
    b.branch(3, b.lift(3, Opcode::Equal, 1, next, b.value(3, t3::Op::Const, 64, 3)));
    const auto k = b.phi(4, {sixty, one});
    b.set_input(s, 1, b.lift(4, Opcode::AddWrapping, 64, s, k));
    b.set_input(o, 1, b.lift(4, Opcode::AddWrapping, 64, o, one));
    b.jump(4);
    b.leave_with(5, s, c);

    const auto lowered = jit::native::lower(b.f, {0});
    const auto& blocks = lowered.function.blocks;
    const auto outer = blocks[0].succs.at(0);
    auto inner = blocks[outer].succs.at(1);
    if (blocks[inner].succs.size() == 1) inner = blocks[inner].succs.at(0);  // through the edge's own block
    const auto inner_last = *std::ranges::max_element(blocks[inner].preds);
    const auto outer_last = *std::ranges::max_element(blocks[outer].preds);
    const auto way = blocks[inner].succs.at(0);
    check(way > inner_last, "the inner loop is in one piece");
    check(way < outer_last, "the way out of the inner loop is in the outer one");
    check_equal(lowered.code_order.back(), way, "its code comes last");

    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "the loops compile: " + compiled.failure);
    for (std::uint64_t x = 0; x < 5; ++x) {
        for (std::uint64_t y = 0; y < 5; ++y) {
            const auto fake = run(*compiled.program, {x, y, 0x55});
            check_equal(fake.left_at, 9U, "the loops end");
            check_equal(fake.slots[2], x * (y < 3 ? 60U : 1U), "what each way out adds");
        }
    }
}

// A loop in a loop, with n = slot 0 and m = slot 1:
//
//     1: if (n == 0) -> 8 (100)
//     2: for (o = 0, s = 0;; ++o) { if (o == n) -> 8 (s)
//     3:     for (i = 0;;) { if (i == m) -> 5 (i)
//     4:         if (++i == 7) -> 5 (50) }
//     5:     t = s + (5's value); if (t is even) -> 7 (t)
//     6:     t += 3
//     7:     s = t }
//     8: slot 2 = 8's value
//
// Only 2 -> 8 and 3 -> 5 leave a loop that goes on behind them. 1 -> 8 leaves
// none, 4 -> 5 is at its loop's end, and 5 -> 7 stays in the outer loop.
NEURA_TEST(jit, tier_3_keeps_every_other_edge_of_nested_loops_in_its_place) {
    if (!native_runs()) return;
    LoopBuilder b(3);
    b.f.blocks.resize(9);
    const auto edges = [&](std::uint32_t block, std::vector<std::uint32_t> preds, std::vector<std::uint32_t> succs) {
        b.f.blocks[block].preds.assign(preds.begin(), preds.end());
        b.f.blocks[block].succs.assign(succs.begin(), succs.end());
    };
    edges(1, {0}, {8, 2});
    edges(2, {1, 7}, {8, 3});
    edges(3, {2, 4}, {5, 4});
    edges(4, {3}, {5, 3});
    edges(5, {3, 4}, {7, 6});
    edges(6, {5}, {7});
    edges(7, {5, 6}, {2});
    edges(8, {1, 2}, {});
    const auto n = b.value(0, t3::Op::EntryLoad, 64, 0);
    const auto m = b.value(0, t3::Op::EntryLoad, 64, 1);
    const auto c = b.value(0, t3::Op::EntryCounter, 64, 0);
    const auto zero = b.value(0, t3::Op::Const, 64, 0);
    const auto one = b.value(0, t3::Op::Const, 64, 1);
    const auto fifty = b.value(0, t3::Op::Const, 64, 50);
    const auto hundred = b.value(0, t3::Op::Const, 64, 100);
    b.jump(0);
    b.branch(1, b.lift(1, Opcode::Equal, 1, n, zero));
    const auto o = b.phi(2, {zero, t3::none});
    const auto s = b.phi(2, {zero, t3::none});
    b.branch(2, b.lift(2, Opcode::Equal, 1, o, n));
    const auto i = b.phi(3, {zero, t3::none});
    b.branch(3, b.lift(3, Opcode::Equal, 1, i, m));
    const auto i2 = b.lift(4, Opcode::AddWrapping, 64, i, one);
    b.set_input(i, 1, i2);
    b.branch(4, b.lift(4, Opcode::Equal, 1, i2, b.value(4, t3::Op::Const, 64, 7)));
    const auto k = b.phi(5, {i, fifty});
    const auto t = b.lift(5, Opcode::AddWrapping, 64, s, k);
    b.branch(5, b.lift(5, Opcode::Equal, 1, b.lift(5, Opcode::BitAnd, 64, t, one), zero));
    const auto u = b.lift(6, Opcode::AddWrapping, 64, t, b.value(6, t3::Op::Const, 64, 3));
    b.jump(6);
    b.set_input(s, 1, b.phi(7, {t, u}));
    b.set_input(o, 1, b.lift(7, Opcode::AddWrapping, 64, o, one));
    b.jump(7);
    b.leave_with(8, b.phi(8, {hundred, s}), c);

    const auto lowered = jit::native::lower(b.f, {0});
    const auto& blocks = lowered.function.blocks;
    // Each edge between 1, 2 and 3 has a block of its own.
    const auto first = blocks[0].succs.at(0);
    const auto outer = blocks[blocks[first].succs.at(1)].succs.at(0);
    const auto inner = blocks[blocks[outer].succs.at(1)].succs.at(0);
    std::vector<std::uint32_t> expected;
    for (std::uint32_t block = 0; block < blocks.size(); ++block) {
        if (block != blocks[outer].succs.at(0) && block != blocks[inner].succs.at(0)) expected.push_back(block);
    }
    expected.push_back(blocks[outer].succs.at(0));
    expected.push_back(blocks[inner].succs.at(0));
    check(lowered.code_order == expected, "two edges come last, the other blocks keep their order");

    const auto compiled = compile(std::move(b.f));
    check(compiled.program != nullptr, "the loops compile: " + compiled.failure);
    for (std::uint64_t x = 0; x < 6; ++x) {
        for (std::uint64_t y = 0; y < 10; ++y) {
            std::uint64_t sum = 0;
            for (std::uint64_t turn = 0; turn < x; ++turn) {
                sum += y < 7 ? y : 50;
                if ((sum & 1U) != 0) sum += 3;
            }
            const auto fake = run(*compiled.program, {x, y, 0x55});
            check_equal(fake.left_at, 9U, "the loops end");
            check_equal(fake.slots[2], x == 0 ? 100 : sum, "with the sum");
        }
    }
}

NEURA_TEST(jit, tier_3_code_is_the_same_for_the_same_ir) {
    if (!native_runs()) return;
    lift::Instruction in;
    in.op = Opcode::Multiply;
    in.width = 33;
    in.is_signed = true;
    const auto first = compile(lift_function(in, 64, 64, false, 0));
    const auto second = compile(lift_function(in, 64, 64, false, 0));
    check(first.program != nullptr && second.program != nullptr, "the function compiles");
    check(first.bytes == second.bytes && !first.bytes.empty(), "the same bytes");
}

} // namespace neura::testing
