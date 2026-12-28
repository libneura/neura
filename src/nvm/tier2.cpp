#include "tier2.hpp"

#include "tier1.hpp"
#include "jit/jit.hpp"
#include "lift/evaluate.hpp"

#ifndef NEURA_WASM_RUNTIME
#include "tier3.hpp"
#include "loop_program.hpp"
#include "tier3_frame_liveness.hpp"
#endif

#include <algorithm>
#include <cassert>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace neura::nvm::tier2 {
namespace {

constexpr std::uint32_t none = nvr::absent;

// The slots a call's result fills: the result slot, then one more per extra
// result word of a multi-word callee (NVR 1.7).
std::uint32_t result_slot_count(const nvr::Image& image, const nvr::Exit& exit) {
    return exit.kind == nvr::ExitKind::Call
               ? 1U + static_cast<std::uint32_t>(image.functions[exit.target].more_results.size())
               : 1U;
}

// Whether `exit` is a state operation that runs inside a region or program
// as an inline operation. A storage region operation never does (NVR 1.7):
// a function program runs it as a helper, through the reference state, and
// a region ends there.
bool internal_exit(const nvr::Exit& exit) {
    return exit.kind == nvr::ExitKind::Continue ||
           (exit.kind == nvr::ExitKind::State && inline_state_operation(exit) &&
            !nvr::is_region_operation(exit.operation) && !nvr::is_hook_operation(exit.operation));
}

// --- Region optimization (tier2.hpp, "Optimization") ---------------------
//
// Every rewrite here keeps the region's effect on every input exactly the
// same; each is justified by a fact that holds on every path through the
// region, and when one cannot be shown the op stays as it is.

bool instruction_can_fail(const lift::Instruction& in) {
    switch (in.op) {
    case lift::Opcode::Add:
    case lift::Opcode::Subtract:
    case lift::Opcode::Negate:
    case lift::Opcode::Multiply:
    case lift::Opcode::Divide:
    case lift::Opcode::Remainder:
    case lift::Opcode::ShiftLeft:
    case lift::Opcode::ShiftRight:
    case lift::Opcode::Index:
    case lift::Opcode::ConvertInteger:
    case lift::Opcode::FloatToInteger:
        return true;
    default:
        return false;
    }
}

// Operands an instruction reads: 0, 1 (a), or 2 (a and b).
unsigned instruction_arity(const lift::Instruction& in) {
    switch (in.op) {
    case lift::Opcode::Constant:
        return 0;
    case lift::Opcode::Negate:
    case lift::Opcode::Not:
    case lift::Opcode::BitNot:
    case lift::Opcode::Index:
    case lift::Opcode::ConvertInteger:
    case lift::Opcode::ValueHash:
    case lift::Opcode::FloatNegate:
    case lift::Opcode::FloatFromInteger:
    case lift::Opcode::FloatToInteger:
    case lift::Opcode::FloatConvert:
        return 1;
    default:
        return 2;
    }
}

unsigned float_bits(lift::FloatType type) {
    switch (type) {
    case lift::FloatType::Binary16:
    case lift::FloatType::BFloat16: return 16;
    case lift::FloatType::Binary32: return 32;
    default: return 64;
    }
}

unsigned bits_of(std::uint64_t value) {
    unsigned bits = 0;
    while (bits < 64 && (value >> bits) != 0) ++bits;
    return bits;
}

// The most significant bit an instruction's result can have set, as a
// width, given its operands' widths (lift/evaluate.hpp).
unsigned result_bits(const lift::Instruction& in, unsigned a, unsigned b) {
    using lift::Opcode;
    switch (in.op) {
    case Opcode::Constant: return bits_of(in.immediate);
    case Opcode::Add:
    case Opcode::AddWrapping:
    case Opcode::Subtract:
    case Opcode::SubtractWrapping:
    case Opcode::Negate:
    case Opcode::Multiply:
    case Opcode::BitNot:
    case Opcode::ShiftLeft:
    case Opcode::ShiftRight:
        return std::min(in.width, std::uint8_t{64});
    case Opcode::Divide:
    case Opcode::Remainder:
        // Signed results are masked; an unsigned quotient or remainder is
        // at most the dividend.
        return in.is_signed ? std::min(in.width, std::uint8_t{64}) : a;
    case Opcode::Equal:
    case Opcode::NotEqual:
    case Opcode::Less:
    case Opcode::LessEqual:
    case Opcode::Greater:
    case Opcode::GreaterEqual:
    case Opcode::And:
    case Opcode::Or:
    case Opcode::Not:
    case Opcode::FloatEqual:
    case Opcode::FloatNotEqual:
    case Opcode::FloatLess:
    case Opcode::FloatLessEqual:
    case Opcode::FloatGreater:
    case Opcode::FloatGreaterEqual:
        return 1;
    case Opcode::BitAnd: return std::min(a, b);
    case Opcode::BitOr:
    case Opcode::BitXor: return std::max(a, b);
    case Opcode::Index: return a;
    case Opcode::ValueHash: return 32;
    case Opcode::ConvertInteger:
    case Opcode::FloatToInteger: return std::min(in.to_width, std::uint8_t{64});
    case Opcode::FloatAdd:
    case Opcode::FloatSubtract:
    case Opcode::FloatMultiply:
    case Opcode::FloatDivide: return float_bits(in.format);
    case Opcode::FloatNegate: return std::max(a, float_bits(in.format));
    case Opcode::FloatFromInteger:
    case Opcode::FloatConvert: return float_bits(in.to_format);
    }
    return 64;
}

class Optimizer {
public:
    Optimizer(const nvr::Image& image, Region& region, std::vector<std::uint8_t> slot_widths)
        : image_(image), region_(region), slot_widths_(std::move(slot_widths)) {}

    void run() {
        for (const auto& [reg, value] : region_.immediates) immediate_values_[reg] = value;
        fold_completes();
        hoist_constants();
        // The entry check that every slot register fits its type. A
        // function program checks the slots that the entry reads at each
        // dispatcher entry instead (entry_reads_hold).
        for (std::uint32_t r = 0; r < region_.slots.size() && !region_.program; ++r) {
            if (slot_widths_[r] < 64) region_.entry_canonical.emplace_back(r, slot_widths_[r]);
        }
        analyse_widths();
        drop_masks();
        analyse_widths();
        eliminate_checks();
        drop_dead();
        write_directly();
        compact();
    }

private:
    const nvr::Image& image_;
    std::size_t size() const { return region_.code.size(); }
    bool is_slot(std::uint32_t reg) const { return reg < region_.slots.size(); }

    // Where the analyses start: the entry, or every entry of a function
    // program.
    std::vector<std::uint32_t> roots() const {
        if (!region_.program) return {0};
        std::vector<std::uint32_t> labels;
        for (const auto& entry : region_.entries) labels.push_back(entry.label);
        return labels;
    }

    bool can_fail(const Op& op) const {
        switch (op.code) {
        case Code::Budget:
        case Code::CheckRef:
        case Code::State:
        case Code::Switch:
        case Code::Deopt:
        case Code::Call:
        case Code::Helper:
        case Code::Return:
        case Code::Dispatch:
        case Code::HostReady:
        case Code::Host:
            return true;
        case Code::Lift:
            return instruction_can_fail(region_.instructions[op.index]);
        default:
            return false;
        }
    }

    // The registers an op reads.
    template <typename F>
    void each_use(Op& op, F&& use) {
        switch (op.code) {
        case Code::Lift: {
            const auto arity = instruction_arity(region_.instructions[op.index]);
            if (arity >= 1) use(op.a);
            if (arity >= 2) use(op.b);
            break;
        }
        case Code::Mask:
        case Code::Move:
        case Code::Store:
        case Code::Branch:
        case Code::Switch:
        case Code::CheckRef:
            use(op.a);
            break;
        case Code::Gather:
            for (unsigned i = 0; i < op.width; ++i) use(region_.gathers[op.index + i].reg);
            break;
        case Code::State:
        case Code::Call:
        case Code::Helper:
        case Code::Host:
            for (unsigned i = 0; i < op.width; ++i) use(region_.operands[op.other + i]);
            break;
        case Code::Return:
            // One register per result word (NVR 1.7): operands[other, other +
            // width); a single word is also `a`.
            if (op.width > 1) {
                for (unsigned i = 0; i < op.width; ++i) use(region_.operands[op.other + i]);
            } else if (op.a != none) {
                use(op.a);
            }
            break;
        case Code::Dispatch:
            use(op.a);
            break;
        default:
            break;
        }
    }

    std::optional<std::uint32_t> definition(const Op& op) const {
        switch (op.code) {
        case Code::Lift:
        case Code::Mask:
        case Code::Move:
        case Code::Gather:
        case Code::Store:
            return op.dst;
        case Code::State:
        case Code::Call:
        case Code::Helper:
            // A call's result slot is written by the callee's return, a
            // helper's by the helper itself.
            if (op.dst != none) return op.dst;
            return std::nullopt;
        default:
            return std::nullopt;
        }
    }

    // The registers an op writes: the definition, and for a call of a function
    // with several result words (NVR 1.7) the consecutive slots after the
    // result slot, which the callee's return writes too. A host request has
    // no single definition.
    template <typename F>
    void each_definition(const Op& op, F&& define) const {
        if (op.code == Code::Host) {
            // The answer and the error: one of them is written.
            if (op.dst != none) define(op.dst);
            if (op.a != none) define(op.a);
            return;
        }
        const auto first = definition(op);
        if (!first) return;
        define(*first);
        if (op.code != Code::Call) return;
        const auto& more = image_.functions[op.a].more_results;
        for (std::uint32_t word = 1; word <= more.size(); ++word) {
            if (*first + word < region_.register_count) define(*first + word);
        }
    }

    // The ops that can run after `pc` inside the region.
    std::vector<std::uint32_t> successors(std::uint32_t pc) const {
        const auto& op = region_.code[pc];
        switch (op.code) {
        case Code::Branch:
        case Code::HostReady: return {op.target, op.other};
        case Code::Host: return {op.target, op.b};
        case Code::Switch: {
            std::vector<std::uint32_t> next;
            for (unsigned i = 0; i < op.width; ++i) next.push_back(region_.operands[op.index + i]);
            return next;
        }
        case Code::Jump: return {op.target};
        // The caller goes on at the resume block once the callee returns.
        case Code::Call:
        // A helper goes on at the exit's resume block.
        case Code::Helper: return {op.target};
        case Code::Dispatch: {
            std::vector<std::uint32_t> next;
            for (unsigned i = 0; i < op.width; ++i) next.push_back(region_.operands[op.other + i]);
            return next;
        }
        case Code::Leave:
        case Code::Return:
        case Code::Deopt: return {};
        default: return {pc + 1};
        }
    }

    // Each Complete precedes the Jump or Leave of its exit: fold it in.
    void fold_completes() {
        for (std::uint32_t pc = 0; pc + 1 < size(); ++pc) {
            auto& op = region_.code[pc];
            auto& next = region_.code[pc + 1];
            if (op.code == Code::Complete && (next.code == Code::Jump || next.code == Code::Leave)) {
                next.flags |= completes;
                deleted_.insert(pc);
            }
        }
    }

    // A constant instruction's value is known: load it at entry.
    void hoist_constants() {
        for (std::uint32_t pc = 0; pc < size(); ++pc) {
            const auto& op = region_.code[pc];
            if (op.code != Code::Lift || region_.instructions[op.index].op != lift::Opcode::Constant) continue;
            region_.immediates.emplace_back(op.dst, region_.instructions[op.index].immediate);
            immediate_values_[op.dst] = region_.instructions[op.index].immediate;
            deleted_.insert(pc);
        }
    }

    // For every op, the most significant bit each register can have set
    // when the op runs (a width; registers not yet written count as 64).
    void analyse_widths() {
        const auto count = region_.register_count;
        std::vector<std::uint8_t> start(count, 64);
        for (std::uint32_t r = 0; r < region_.slots.size(); ++r) start[r] = slot_widths_[r];
        for (const auto& constant : region_.constants) start[constant.reg] = constant.width;
        for (const auto& [reg, value] : region_.immediates) start[reg] = static_cast<std::uint8_t>(bits_of(value));
        // `reached_` marks the ops some path reaches: a region with no
        // registers has empty states that are still states.
        widths_.assign(size(), {});
        reached_.assign(size(), 0);
        std::vector<std::uint32_t> work;
        std::vector<std::uint8_t> queued(size(), 0);
        for (const auto root : roots()) {
            widths_[root] = start;
            reached_[root] = 1;
            if (!queued[root]) work.push_back(root);
            queued[root] = 1;
        }
        while (!work.empty()) {
            const auto pc = work.back();
            work.pop_back();
            queued[pc] = 0;
            auto out = widths_[pc];
            const auto& op = region_.code[pc];
            if (!deleted_.contains(pc)) {
                if (const auto dst = definition(op)) out[*dst] = width_of(op, widths_[pc]);
                if (op.code == Code::Call) {
                    each_definition(op, [&](std::uint32_t reg) {
                        if (reg != *definition(op)) out[reg] = 64;
                    });
                } else if (op.code == Code::Host) {
                    each_definition(op, [&](std::uint32_t reg) { out[reg] = 64; });
                }
            }
            for (const auto next : successors(pc)) {
                if (next >= size()) continue;
                auto& in = widths_[next];
                bool changed = false;
                if (!reached_[next]) {
                    in = out;
                    reached_[next] = 1;
                    changed = true;
                } else {
                    for (std::uint32_t r = 0; r < count; ++r) {
                        if (out[r] > in[r]) {
                            in[r] = out[r];
                            changed = true;
                        }
                    }
                }
                if (changed && !queued[next]) {
                    queued[next] = 1;
                    work.push_back(next);
                }
            }
        }
    }

    std::uint8_t width_of(const Op& op, const std::vector<std::uint8_t>& in) const {
        switch (op.code) {
        case Code::Lift: {
            const auto& instruction = region_.instructions[op.index];
            return static_cast<std::uint8_t>(result_bits(instruction, in[op.a], in[op.b]));
        }
        case Code::Mask: return std::min(op.width, in[op.a]);
        case Code::Move:
        case Code::Store: return in[op.a];
        case Code::Gather: return op.width;
        default: return 64;
        }
    }

    // A Mask whose operand already fits its width changes nothing: its
    // readers read the operand instead.
    void drop_masks() {
        std::map<std::uint32_t, std::uint32_t> renamed;
        for (std::uint32_t pc = 0; pc < size(); ++pc) {
            const auto& op = region_.code[pc];
            if (op.code != Code::Mask || deleted_.contains(pc) || !reached_[pc]) continue;
            if (widths_[pc][op.a] <= op.width) {
                renamed[op.dst] = op.a;
                deleted_.insert(pc);
            }
        }
        if (renamed.empty()) return;
        for (auto& op : region_.code) {
            each_use(op, [&](std::uint32_t& reg) {
                if (const auto it = renamed.find(reg); it != renamed.end()) reg = it->second;
            });
        }
    }

    // Overflow checks a comparison on every path shows cannot fail. A fact
    // says that a slot register, as a `width`-bit integer of the stated
    // signedness, is not the type's largest value (it was found less than
    // another) or not its smallest (found greater). Facts hold from the
    // comparison's branch until the register is written; at a join, only
    // facts every incoming path has survive.
    struct Fact {
        std::uint8_t width = 0;
        bool is_signed = false;
        bool below_max = false;
        bool above_min = false;
        bool operator==(const Fact&) const = default;
    };
    using Facts = std::map<std::uint32_t, Fact>;

    void eliminate_checks() {
        // The comparison that defines each temporary, if any.
        std::map<std::uint32_t, std::uint32_t> compare_of;
        for (std::uint32_t pc = 0; pc < size(); ++pc) {
            const auto& op = region_.code[pc];
            if (op.code == Code::Lift && !deleted_.contains(pc)) compare_of[op.dst] = pc;
        }
        std::vector<std::optional<Facts>> facts(size());
        std::vector<std::uint32_t> work;
        for (const auto root : roots()) {
            facts[root] = Facts{};
            work.push_back(root);
        }
        const auto merge = [&](std::uint32_t next, const Facts& out) {
            if (next >= size()) return;
            auto& in = facts[next];
            if (!in) {
                in = out;
                work.push_back(next);
                return;
            }
            Facts kept;
            for (const auto& [reg, fact] : *in) {
                const auto it = out.find(reg);
                if (it == out.end() || it->second.width != fact.width || it->second.is_signed != fact.is_signed) {
                    continue;
                }
                Fact both = fact;
                both.below_max = fact.below_max && it->second.below_max;
                both.above_min = fact.above_min && it->second.above_min;
                if (both.below_max || both.above_min) kept.emplace(reg, both);
            }
            if (kept != *in) {
                in = kept;
                work.push_back(next);
            }
        };
        while (!work.empty()) {
            const auto pc = work.back();
            work.pop_back();
            auto out = *facts[pc];
            const auto& op = region_.code[pc];
            if (!deleted_.contains(pc)) {
                each_definition(op, [&](std::uint32_t reg) { out.erase(reg); });
            }
            if (op.code == Code::Branch && !deleted_.contains(pc)) {
                auto when_true = out;
                auto when_false = out;
                if (const auto it = compare_of.find(op.a); it != compare_of.end()) {
                    learn(it->second, pc, when_true, when_false);
                }
                merge(op.target, when_true);
                merge(op.other, when_false);
                continue;
            }
            for (const auto next : successors(pc)) merge(next, out);
        }
        // Rewrite the checked additions and subtractions of 1 the facts
        // cover.
        for (std::uint32_t pc = 0; pc < size(); ++pc) {
            auto& op = region_.code[pc];
            if (op.code != Code::Lift || deleted_.contains(pc) || !facts[pc]) continue;
            auto instruction = region_.instructions[op.index];
            if (instruction.op != lift::Opcode::Add && instruction.op != lift::Opcode::Subtract) continue;
            const auto one = [&](std::uint32_t reg) {
                const auto it = immediate_values_.find(reg);
                return it != immediate_values_.end() && it->second == 1;
            };
            std::optional<std::uint32_t> counter;
            if (instruction.op == lift::Opcode::Add && one(op.b)) counter = op.a;
            if (instruction.op == lift::Opcode::Add && !counter && one(op.a)) counter = op.b;
            if (instruction.op == lift::Opcode::Subtract && one(op.b)) counter = op.a;
            if (!counter || !is_slot(*counter)) continue;
            const auto it = facts[pc]->find(*counter);
            if (it == facts[pc]->end() || it->second.width != instruction.width ||
                it->second.is_signed != instruction.is_signed) {
                continue;
            }
            // An unsigned check compares the whole register: it must fit.
            if (!instruction.is_signed && widths_[pc][*counter] > instruction.width) continue;
            if (instruction.width < 2) continue;
            const bool safe = instruction.op == lift::Opcode::Add ? it->second.below_max : it->second.above_min;
            if (!safe) continue;
            if (instruction.op == lift::Opcode::Subtract) {
                // a - 1 is a + (2^width - 1), wrapped.
                const auto all_ones = lift::mask_of(instruction.width);
                const auto reg = region_.register_count++;
                region_.immediates.emplace_back(reg, all_ones);
                immediate_values_[reg] = all_ones;
                op.a = *counter;
                op.b = reg;
            }
            instruction.op = lift::Opcode::AddWrapping;
            instruction.reason = 0;
            instruction.trap_exit = lift::no_exit;
            op.index = static_cast<std::uint32_t>(region_.instructions.size());
            region_.instructions.push_back(instruction);
            ++region_.eliminated_checks;
        }
    }

    // What the branch at `branch` on the comparison at `compare` tells about
    // its operands on each side.
    void learn(std::uint32_t compare, std::uint32_t branch, Facts& when_true, Facts& when_false) {
        const auto& op = region_.code[compare];
        const auto& in = region_.instructions[op.index];
        // The operands must be the slot registers' values at the branch:
        // nothing between the comparison and the branch writes them.
        for (auto pc = compare + 1; pc < branch; ++pc) {
            if (deleted_.contains(pc)) continue;
            bool written = false;
            each_definition(region_.code[pc], [&](std::uint32_t reg) { written = written || reg == op.a || reg == op.b; });
            if (written) return;
        }
        // An unsigned comparison compares whole registers: both must fit
        // its width for the facts to be about `width`-bit values.
        if (!in.is_signed && (widths_[compare][op.a] > in.width || widths_[compare][op.b] > in.width)) return;
        const auto note = [&](Facts& facts, std::uint32_t reg, bool below_max) {
            if (!is_slot(reg)) return;
            auto& fact = facts[reg];
            if (fact.width != in.width || fact.is_signed != in.is_signed) fact = Fact{in.width, in.is_signed};
            (below_max ? fact.below_max : fact.above_min) = true;
        };
        // x < y: x is not the largest value, y not the smallest.
        const auto less = [&](Facts& facts, std::uint32_t x, std::uint32_t y) {
            note(facts, x, true);
            note(facts, y, false);
        };
        switch (in.op) {
        case lift::Opcode::Less: less(when_true, op.a, op.b); break;
        case lift::Opcode::GreaterEqual: less(when_false, op.a, op.b); break;
        case lift::Opcode::Greater: less(when_true, op.b, op.a); break;
        case lift::Opcode::LessEqual: less(when_false, op.b, op.a); break;
        default: break;
        }
    }

    // Pure ops whose results nothing reads.
    void drop_dead() {
        for (bool changed = true; changed;) {
            changed = false;
            std::vector<std::uint32_t> uses(region_.register_count, 0);
            for (std::uint32_t pc = 0; pc < size(); ++pc) {
                if (deleted_.contains(pc)) continue;
                each_use(region_.code[pc], [&](std::uint32_t& reg) { ++uses[reg]; });
            }
            for (std::uint32_t pc = 0; pc < size(); ++pc) {
                const auto& op = region_.code[pc];
                if (deleted_.contains(pc) || can_fail(op)) continue;
                const bool pure = op.code == Code::Lift || op.code == Code::Mask || op.code == Code::Move ||
                                  op.code == Code::Gather;
                if (pure && !is_slot(op.dst) && uses[op.dst] == 0) {
                    deleted_.insert(pc);
                    changed = true;
                }
            }
        }
    }

    // `t = lift ...; ...; store slot = t` becomes `slot = lift ...` when t
    // has no other reader and nothing in between can deoptimize (a
    // deoptimization needs the slot's old value), reads or writes the
    // slot, or is a branch target.
    void write_directly() {
        std::set<std::uint32_t> targets;
        for (std::uint32_t pc = 0; pc < size(); ++pc) {
            for (const auto next : successors(pc)) {
                if (next != pc + 1) targets.insert(next);
            }
        }
        std::vector<std::uint32_t> uses(region_.register_count, 0);
        std::map<std::uint32_t, std::uint32_t> defined_at;
        for (std::uint32_t pc = 0; pc < size(); ++pc) {
            if (deleted_.contains(pc)) continue;
            each_use(region_.code[pc], [&](std::uint32_t& reg) { ++uses[reg]; });
            if (const auto dst = definition(region_.code[pc]); dst && !is_slot(*dst)) defined_at[*dst] = pc;
        }
        for (std::uint32_t pc = 0; pc < size(); ++pc) {
            auto& store = region_.code[pc];
            if (store.code != Code::Store || deleted_.contains(pc) || is_slot(store.a) || uses[store.a] != 1) continue;
            const auto def = defined_at.find(store.a);
            if (def == defined_at.end() || region_.code[def->second].code != Code::Lift) continue;
            const auto slot = store.dst;
            bool clear = true;
            for (auto between = def->second + 1; between <= pc && clear; ++between) {
                if (targets.contains(between)) clear = false;
                if (between == pc || deleted_.contains(between)) continue;
                auto& op = region_.code[between];
                if (can_fail(op) || op.code == Code::Branch || op.code == Code::Jump || op.code == Code::Leave) {
                    clear = false;
                }
                each_use(op, [&](std::uint32_t& reg) { clear = clear && reg != slot; });
                each_definition(op, [&](std::uint32_t reg) { clear = clear && reg != slot; });
            }
            if (!clear) continue;
            auto& lift = region_.code[def->second];
            lift.dst = slot;
            lift.flags |= defines;
            deleted_.insert(pc);
        }
    }

    // Removes deleted ops and renumbers the targets.
    void compact() {
        std::vector<std::uint32_t> moved(size() + 1, 0);
        std::vector<Op> kept;
        for (std::uint32_t pc = 0; pc < size(); ++pc) {
            moved[pc] = static_cast<std::uint32_t>(kept.size());
            if (!deleted_.contains(pc)) kept.push_back(region_.code[pc]);
        }
        moved[size()] = static_cast<std::uint32_t>(kept.size());
        for (auto& op : kept) {
            if (op.code == Code::Jump || op.code == Code::Call || op.code == Code::Helper) op.target = moved[op.target];
            if (op.code == Code::Dispatch) {
                for (unsigned i = 0; i < op.width; ++i) {
                    auto& target = region_.operands[op.other + i];
                    target = moved[target];
                }
            }
            if (op.code == Code::Branch || op.code == Code::HostReady) {
                op.target = moved[op.target];
                op.other = moved[op.other];
            }
            if (op.code == Code::Host) {
                op.target = moved[op.target];
                op.b = moved[op.b];
            }
            if (op.code == Code::Switch) {
                for (unsigned i = 0; i < op.width; ++i) {
                    auto& target = region_.operands[op.index + i];
                    target = moved[target];
                }
            }
        }
        region_.code = std::move(kept);
        for (auto& entry : region_.entries) entry.label = moved[entry.label];
        for (auto& label : region_.block_labels) {
            if (label != none) label = moved[label];
        }
    }

    Region& region_;
    std::vector<std::uint8_t> slot_widths_;
    std::set<std::uint32_t> deleted_;
    std::map<std::uint32_t, std::uint64_t> immediate_values_;
    std::vector<std::vector<std::uint8_t>> widths_;
    std::vector<std::uint8_t> reached_;
};

class Compiler {
public:
    Compiler(const nvr::Image& image, std::uint32_t function, const std::vector<std::uint32_t>& blocks,
             const std::vector<BlockForm>& forms, bool program = false, bool checkable = false,
             bool channels_wait = false, bool loop = false)
        : image_(image), function_(image.functions[function]), blocks_(blocks), forms_(forms), program_(program),
          checkable_(checkable), channels_wait_(channels_wait), loop_(loop) {
        region_.function = function;
        const auto uses = [&](nvr::StateOp operation) {
            return std::ranges::any_of(function_.blocks, [&](const nvr::Block& block) {
                return std::ranges::any_of(block.exits, [&](const nvr::Exit& exit) {
                    return exit.kind == nvr::ExitKind::State && exit.operation == operation;
                });
            });
        };
        opens_hook_ = uses(nvr::StateOp::HookEnter);
        region_.enters_region = opens_hook_ || uses(nvr::StateOp::EnterRegion);
        region_.returns_open = opens_hook_ || (region_.enters_region && returns_in_region(image_, function_));
        region_.entry = blocks.front();
        region_.blocks = blocks;
        region_.program = program;
        for (std::uint32_t i = 0; i < blocks.size(); ++i) local_[blocks[i]] = i;
    }

    std::shared_ptr<const Region> compile() {
        collect_slots();
        if (program_) {
            find_entries();
            analyse_entries();
#ifndef NEURA_WASM_RUNTIME
            // Only the native Tier 3 entry guards consume flag facts.
            // Enumerating reaching flag vectors on every deferred proof
            // refresh can dominate a browser slice. Tier 2 checks actual
            // initialization at execution, including after a deopt.
            // Over the whole function they take longer than all else a loop
            // needs, and its entry check already finds its reads initialized:
            // no read of a loop's entry is left out as one no run makes.
            if (loop_) {
                assume_reads();
            } else {
                analyse_flags();
                analyse_unset_reads();
            }
#endif
        } else {
            analyse_assignments();
        }
        find_checkpoints();
        for (std::uint32_t i = 0; i < blocks_.size(); ++i) emit_block(i);
        // Resolve the block labels of jumps and calls (branches and
        // switches name exit code, whose addresses are known when it is
        // emitted).
        for (auto& op : region_.code) {
            if (op.code == Code::Jump || op.code == Code::Call || op.code == Code::Helper) {
                op.target = labels_.at(op.target - label_base);
            }
        }
        if (program_) {
            region_.block_labels.assign(function_.blocks.size(), none);
            for (std::uint32_t i = 0; i < blocks_.size(); ++i) region_.block_labels[blocks_[i]] = labels_[i];
            for (auto& entry : region_.entries) entry.label = region_.block_labels[entry.block];
            region_.parameter_count = function_.parameter_count;
            for (const auto type : function_.frame_types) {
                const auto width = static_cast<std::uint8_t>(std::min(nvr::lane_count(image_.types[type]), 64U));
                region_.slot_widths.push_back(width);
            }
        }
        region_.register_count = next_register_;
        std::vector<std::uint8_t> widths;
        for (const auto slot : region_.slots) {
            widths.push_back(static_cast<std::uint8_t>(
                std::min(nvr::lane_count(image_.types[function_.frame_types[slot]]), 64U)));
        }
        // NEURA_TIER2_NO_OPTIMIZE=1 keeps the program as compiled, to
        // compare against the optimized one when debugging.
#ifdef NEURA_WASM_RUNTIME
        Optimizer(image_, region_, std::move(widths)).run();
#else
        if (!std::getenv("NEURA_TIER2_NO_OPTIMIZE")) Optimizer(image_, region_, std::move(widths)).run();
#endif
        return std::make_shared<const Region>(std::move(region_));
    }

private:
    // Branch and Jump targets name a block's label as label_base + local
    // index until the labels are known.
    static constexpr std::uint32_t label_base = 0x40000000U;

    // The largest operand or lane count Op::width holds.
    static constexpr std::size_t max_count = 255;

    // A count as an Op::width. Formation never stores one that does not fit:
    // takes() declines an exit with too many arguments.
    static std::uint8_t width_of_count(std::size_t count) {
        assert(count <= max_count);
        return static_cast<std::uint8_t>(count);
    }

    const nvr::Block& block(std::uint32_t local) const { return function_.blocks[blocks_[local]]; }
    bool in_region(std::uint32_t image_block) const { return local_.contains(image_block); }

    // The exits the program runs itself: continue exits and inline state
    // operations, and in a function program calls and returns too (as
    // deoptimizations under the region check of NEURA_TIER_CHECK=1, which
    // cannot follow a run into another frame).
    //
    // An exit with more arguments than Op::width holds is not taken: it is a
    // deoptimization, and the interpreter runs the block.
    bool takes(std::uint32_t local, const nvr::Exit& exit) const {
        if (stub(local)) return false;
        if (exit.arguments.size() > max_count) return false;
        // Class hook events and their frame returns run at tier 1.
        if (exit.kind == nvr::ExitKind::State && nvr::is_hook_operation(exit.operation)) return false;
        if (exit.kind == nvr::ExitKind::Return && opens_hook_) return false;
        // Storage regions (NVR 1.7): a region operation is not internal, so a
        // function program runs it as a helper (the reference state keeps the
        // task's regions beside its frames), and its Return releases what the
        // frame left open (tier2_steps.inc, run_program).
        if (internal_exit(exit)) return true;
        if (!program_ || checkable_) return false;
        // Deopt before the caller commits. The dispatcher charges the call
        // and starts its budget, even for a target chosen by dispatch.
        if (exit.kind == nvr::ExitKind::Call && image_.functions[exit.target].max_steps) return false;
        if (exit.kind == nvr::ExitKind::Host) {
#ifdef NEURA_WASM_RUNTIME
            return false;  // no native code to serve it
#else
            return host_request(exit);
#endif
        }
        return exit.kind == nvr::ExitKind::Call || exit.kind == nvr::ExitKind::Return ||
               exit.kind == nvr::ExitKind::State || scheduler_read(exit) || channel_transfer(exit);
    }

    // A host request a program can make itself, in a run that serves its
    // import in place (HostReady); in any other run it is the deoptimization
    // it always was. A direct binary float answer stays with the reference,
    // which writes the word the host gave, whatever its NaN payload.
    bool host_request(const nvr::Exit& exit) const {
        const auto& import = image_.imports[exit.target];
        const auto serves = [&](std::uint32_t type, std::uint32_t slot) {
            const auto kind = image_.types[type].kind;
            if (kind == nvr::TypeKind::Void) return true;
            return kind != nvr::TypeKind::Float && slot < function_.frame_types.size();
        };
        return serves(import.success_type, exit.result_slot) && serves(import.error_type, exit.error_slot);
    }

    // A block of a function program that tier 1 does not run lifted, wired,
    // or empty: its code is a deoptimization, and none of its exits is an
    // edge of the program.
    bool stub(std::uint32_t local) const { return program_ && forms_[local].kind == BlockForm::Kind::None; }

    // Whether the function, or one it calls, takes a received reference. The
    // operand of a receive has the same type for every channel, and a channel
    // of references refuses the plain operation each time. The standard
    // library takes the value in the function that receives it or in a callee
    // of that one. A wrong guess costs time only: the operation itself checks
    // the channel's type.
    bool takes_reference() const {
        if (!takes_reference_) {
            const auto takes = [&](const nvr::Function& function) {
                return std::ranges::any_of(function.blocks, [&](const nvr::Block& block) {
                    return std::ranges::any_of(block.exits, [&](const nvr::Exit& exit) {
                        return exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::Take &&
                               exit.result_slot < function.frame_types.size() &&
                               nvr::is_reference(image_.types[function.frame_types[exit.result_slot]].kind);
                    });
                });
            };
            takes_reference_ = takes(function_) || std::ranges::any_of(function_.blocks, [&](const nvr::Block& block) {
                return std::ranges::any_of(block.exits, [&](const nvr::Exit& exit) {
                    return exit.kind == nvr::ExitKind::Call && takes(image_.functions[exit.target]);
                });
            });
        }
        return *takes_reference_;
    }

    // The native task variant can do these operations without switching tasks
    // or leaving a poll behind. The program does so before the block commits,
    // and deoptimizes when the operation refuses: a blocking operation goes
    // back to the scheduler before anything changes. The result slot's type is
    // kept for the check of a Take. Every other task operation is a Helper.
    bool plain_task_operation(const nvr::Exit& exit) const {
#ifdef NEURA_WASM_RUNTIME
        static_cast<void>(exit);
        return false;
#else
        if (!task_operation_in_place(exit) || exit.result_slot >= function_.frame_types.size()) return false;
        switch (exit.scheduler) {
        case nvr::SchedulerOp::ChannelSend: return !channels_wait_ && !nvr::is_reference(image_.types[exit.arguments[1].type].kind);
        case nvr::SchedulerOp::ChannelReceive: return !channels_wait_ && !takes_reference();
        case nvr::SchedulerOp::Take: {
            const auto kind = image_.types[function_.frame_types[exit.result_slot]].kind;
            return kind == nvr::TypeKind::Bool || kind == nvr::TypeKind::Unsigned || kind == nvr::TypeKind::Signed;
        }
        default: return true;
        }
#endif
    }

    // A state operation a program runs as a Helper: one that is not inline.
    bool helper(const nvr::Exit& exit) const {
        return program_ && !checkable_ && !plain_task_operation(exit) &&
               (scheduler_read(exit) || channel_transfer(exit) ||
                (exit.kind == nvr::ExitKind::State && !inline_state_operation(exit)));
    }

    // An exit after which the program goes on at its resume block in this
    // frame (for a call, once the callee has returned).
    bool edge(std::uint32_t local, const nvr::Exit& exit) const {
        return takes(local, exit) && exit.kind != nvr::ExitKind::Return && in_region(exit.resume);
    }

    // The entries of a function program: block 0, the resume blocks of
    // every exit the program does not follow in its own frame (calls,
    // host requests, scheduler operations, state operations it does not
    // run; the error resume of a host request too), and every loop head:
    // the target of a back edge of a depth-first search over the in-program
    // edges from those blocks, in ascending block order.
    void find_entries() {
        const auto n = blocks_.size();
        std::vector<std::uint8_t> entry(n, 0);
        entry[0] = 1;
        for (std::uint32_t local = 0; local < n; ++local) {
            for (const auto& exit : block(local).exits) {
                const bool resumes = exit.kind == nvr::ExitKind::Continue || exit.kind == nvr::ExitKind::Call ||
                                     exit.kind == nvr::ExitKind::State || exit.kind == nvr::ExitKind::Host ||
                                     exit.kind == nvr::ExitKind::Scheduler;
                // Helpers that charge extra steps need a checkpoint before
                // the next block, even when the program follows the resume.
                const bool charges_steps = exit.kind == nvr::ExitKind::State &&
                    (exit.operation == nvr::StateOp::Kernel || exit.operation == nvr::StateOp::AppendRun);
                // A channel operation can park the task, which goes on at the
                // resume block, or wake one, which changes the room for polls.
                const bool leaves = exit.kind == nvr::ExitKind::Call || exit.kind == nvr::ExitKind::Host ||
                                    channel_transfer(exit);
                if (!resumes || (edge(local, exit) && !leaves && !charges_steps)) continue;
                if (in_region(exit.resume)) entry[local_.at(exit.resume)] = 1;
                if (exit.kind == nvr::ExitKind::Host && in_region(exit.error_resume)) {
                    entry[local_.at(exit.error_resume)] = 1;
                }
            }
        }
        std::vector<std::uint8_t> state(n, 0);  // 0 new, 1 on the stack, 2 done
        std::vector<std::uint8_t> head(n, 0);
        for (std::uint32_t start = 0; start < n; ++start) {
            if (!entry[start] || state[start] != 0) continue;
            std::vector<std::pair<std::uint32_t, std::size_t>> stack{{start, 0}};
            state[start] = 1;
            while (!stack.empty()) {
                auto& [local, next] = stack.back();
                const auto& exits = block(local).exits;
                if (next == exits.size()) {
                    state[local] = 2;
                    stack.pop_back();
                    continue;
                }
                const auto& exit = exits[next++];
                if (!edge(local, exit) || exit.kind == nvr::ExitKind::Call || exit.kind == nvr::ExitKind::Host) continue;
                const auto target = local_.at(exit.resume);
                if (state[target] == 1) {
                    head[target] = 1;
                } else if (state[target] == 0) {
                    state[target] = 1;
                    stack.emplace_back(target, 0);
                }
            }
        }
        for (std::uint32_t local = 0; local < n; ++local) {
            if (!entry[local] && !head[local]) continue;
            auto& made = region_.entries.emplace_back();
            made.block = blocks_[local];
            made.loop_header = head[local] != 0;
        }
    }

    // A slot is needed on entry iff some path reads it before a write.
    // Compute that fact backwards once for all entries. Each edge passes
    // its target's reads through except the slots that edge assigns. Inputs
    // and assignment sources are read before any exit writes take effect.
    void analyse_entries() {
        const auto reads = early_reads(false);
        for (auto& entry : region_.entries) {
            const auto& early = reads[local_.at(entry.block)];
            for (std::uint32_t slot = 0; slot < function_.frame_types.size(); ++slot) {
                if (has_bit(early, slot)) entry.reads.push_back(slot);
            }
        }
    }

    using Bits = std::vector<std::uint64_t>;
    static bool has_bit(std::span<const std::uint64_t> bits, std::size_t at) { return ((bits[at / 64] >> (at % 64)) & 1U) != 0; }

    // By block, the slots some path from its start reads before it writes
    // them: along the edges the program follows, or, for `whole`, along every
    // exit of every block, whatever runs it.
    std::vector<Bits> early_reads(bool whole) const {
        const auto count = function_.frame_types.size();
        const auto n = blocks_.size();
        const auto words = (count + 63) / 64;
        const auto bit = [](std::size_t slot) { return std::uint64_t{1} << (slot % 64); };
        struct Incoming {
            std::uint32_t source;
            const nvr::Exit* exit;
        };
        std::vector<std::vector<Incoming>> incoming(n);
        std::vector<Bits> reads(n, Bits(words));
        std::vector<std::uint32_t> work;
        std::vector<bool> queued(n);
        const auto enqueue = [&](std::uint32_t local) {
            if (!queued[local]) work.push_back(local);
            queued[local] = true;
        };
        for (std::uint32_t local = 0; local < n; ++local) {
            if (!whole && stub(local)) continue;
            const auto read = [&](const nvr::Value& value) {
                if (value.kind != nvr::ValueKind::Slot) return;
                reads[local][value.index / 64] |= bit(value.index);
                enqueue(local);
            };
            for (const auto& input : block(local).inputs) read(input);
            for (const auto& exit : block(local).exits) {
                if (!whole && !takes(local, exit)) continue;
                for (const auto& assignment : exit.assignments) read(assignment.value);
                for (const auto& argument : exit.arguments) read(argument);
                const bool ends = exit.kind == nvr::ExitKind::Return || exit.kind == nvr::ExitKind::Trap ||
                                  exit.kind == nvr::ExitKind::MessageTrap;
                if (whole ? !ends && in_region(exit.resume) : edge(local, exit)) {
                    incoming[local_.at(exit.resume)].push_back({local, &exit});
                }
                if (exit.kind == nvr::ExitKind::Host) incoming[local_.at(exit.error_resume)].push_back({local, &exit});
            }
        }
        Bits carried(words);
        while (!work.empty()) {
            const auto target = work.back();
            work.pop_back();
            queued[target] = false;
            for (const auto& [source, exit] : incoming[target]) {
                carried = reads[target];
                const auto kill = [&](std::size_t slot) {
                    if (slot < count) carried[slot / 64] &= ~bit(slot);
                };
                // What a scheduler operation writes, and when, is its own,
                // but for one the program runs as a helper: its answer is
                // written wherever the task goes on, also after a wait.
                const bool answers = scheduler_read(*exit) || channel_transfer(*exit);
                if (exit->kind != nvr::ExitKind::Scheduler || answers) {
                    for (const auto& assignment : exit->assignments) kill(assignment.slot);
                }
                if ((exit->kind == nvr::ExitKind::Call || exit->kind == nvr::ExitKind::State || answers) &&
                    exit->result_slot != none) {
                    const auto results = result_slot_count(image_, *exit);
                    for (std::uint32_t i = 0; i < results; ++i) kill(exit->result_slot + i);
                }
                if (exit->kind == nvr::ExitKind::Host) {
                    // The slot the continuation at `target` finds written. Both
                    // can name one block: a slot either leaves unwritten stays.
                    const auto& import = image_.imports[exit->target];
                    const bool both = exit->resume == exit->error_resume;
                    const auto answered = [&](std::uint32_t type, std::uint32_t slot) {
                        if (image_.types[type].kind != nvr::TypeKind::Void) kill(slot);
                    };
                    if (!both && local_.at(exit->resume) == target) answered(import.success_type, exit->result_slot);
                    if (!both && local_.at(exit->error_resume) == target) answered(import.error_type, exit->error_slot);
                }
                for (std::size_t w = 0; w < words; ++w) {
                    if (carried[w] & ~reads[source][w]) {
                        reads[source][w] |= carried[w];
                        enqueue(source);
                    }
                }
            }
        }
        return reads;
    }

    // The flags an entry check that holds has found (entry_reads_hold).
    void assume_reads() {
        for (auto& entry : region_.entries) {
            entry.flags.assign(function_.frame_types.size(), Region::flag_unknown);
            for (const auto slot : entry.reads) entry.flags[slot] = 1;
        }
    }

    // The initialized flags of the slots at the start of each entry's block,
    // proven over every path of the function from block 0 (Region::Entry::flags).
    // The flags a frame has at a block are the slots some exit on the way
    // assigned (an assignment, and the result slot of a call or a state
    // operation, which is written before the resume block runs) and the
    // parameters, which a call initializes. The analysis collects the set of
    // flag vectors that can reach each block, to a fixed point over every exit
    // of every block, whether or not a program can take it, so that the
    // frame of an interpreter that arrives at an entry, however it got
    // there, has one of them. A slot that a host request or a scheduler
    // operation writes, its result or error slot or an assignment of its exit
    // (they may be written later, or on one of two paths), has no fact; an
    // entry's block that more than `max_flag_vectors` vectors reach has none.
    void analyse_flags() {
        constexpr std::size_t max_flag_vectors = 256;
        const auto count = function_.frame_types.size();
        const auto n = function_.blocks.size();
        const auto words = (count + 63) / 64;
        using Vector = std::vector<std::uint64_t>;
        const auto set = [](Vector& v, std::uint32_t slot) { v[slot / 64] |= std::uint64_t{1} << (slot % 64); };
        // Of the vector whose words start at `at`.
        const auto has = [](const Vector& v, std::size_t at, std::size_t slot) {
            return ((v[at + slot / 64] >> (slot % 64)) & 1U) != 0;
        };
        const auto done = [&] {
            for (auto& entry : region_.entries) entry.flags.assign(count, Region::flag_unknown);
        };
        done();
        if (count == 0 || n == 0 || function_.parameter_count > count) return;
        Vector odd(words, 0);
        for (const auto& b : function_.blocks) {
            for (const auto& exit : b.exits) {
                if (exit.kind != nvr::ExitKind::Host && exit.kind != nvr::ExitKind::Scheduler) continue;
                for (const auto& assignment : exit.assignments) {
                    if (assignment.slot < count) set(odd, assignment.slot);
                }
                if (exit.result_slot < count) set(odd, exit.result_slot);
                if (exit.error_slot < count) set(odd, exit.error_slot);
            }
        }
        // The vectors that reach each block, `words` words each, in the order
        // found, and how many of them went on through its exits: a vector
        // does so once, however often others arrive after it.
        std::vector<Vector> reaching(n);
        std::vector<std::size_t> passed(n, 0);
        std::vector<std::uint32_t> work;
        std::vector<std::uint8_t> queued(n, 0);
        bool overflow = false;
        const auto add = [&](std::uint32_t target, const Vector& v) {
            if (target >= n) {
                overflow = true;
                return;
            }
            auto& vectors = reaching[target];
            for (std::size_t at = 0; at < vectors.size(); at += words) {
                if (std::equal(v.begin(), v.end(), vectors.begin() + static_cast<std::ptrdiff_t>(at))) return;
            }
            if (vectors.size() >= max_flag_vectors * words) {
                overflow = true;
                return;
            }
            vectors.insert(vectors.end(), v.begin(), v.end());
            if (!queued[target]) {
                queued[target] = 1;
                work.push_back(target);
            }
        };
        Vector start(words, 0);
        for (std::uint32_t slot = 0; slot < function_.parameter_count; ++slot) set(start, slot);
        add(0, start);
        Vector written(words);
        Vector v(words);
        while (!work.empty() && !overflow) {
            const auto b = work.back();
            work.pop_back();
            queued[b] = 0;
            const auto first = std::exchange(passed[b], reaching[b].size());
            const auto last = passed[b];
            for (const auto& exit : function_.blocks[b].exits) {
                if (exit.kind == nvr::ExitKind::Return || exit.kind == nvr::ExitKind::Trap ||
                    exit.kind == nvr::ExitKind::MessageTrap) {
                    continue;
                }
                std::ranges::fill(written, 0);
                for (const auto& assignment : exit.assignments) {
                    if (assignment.slot < count) set(written, assignment.slot);
                }
                if ((exit.kind == nvr::ExitKind::Call || exit.kind == nvr::ExitKind::State) &&
                    exit.result_slot < count) {
                    const auto results = result_slot_count(image_, exit);
                    for (std::uint32_t word = 0; word < results; ++word) {
                        if (exit.result_slot + word < count) set(written, exit.result_slot + word);
                    }
                }
                for (auto at = first; at < last; at += words) {
                    for (std::size_t w = 0; w < words; ++w) v[w] = reaching[b][at + w] | written[w];
                    add(exit.resume, v);
                    if (exit.kind == nvr::ExitKind::Host) add(exit.error_resume, v);
                }
            }
        }
        if (overflow) return;
#ifndef NEURA_WASM_RUNTIME
        std::optional<tier3::detail::FrameLiveness> liveness;
#endif
        for (auto& entry : region_.entries) {
            const auto& vectors = reaching[entry.block];
            if (vectors.empty()) continue;
            // The first slot of each class, and whether the slot is dead at
            // the block. A native deoptimization leaves the flag of a dead
            // scalar as the frame has it (prune_dead_frame_slots), which can
            // be 0 where the path wrote the slot. Dead slots share a value
            // among themselves only: no one reads it before a write.
            std::vector<std::pair<std::uint32_t, bool>> representatives;
            for (std::uint32_t slot = 0; slot < count; ++slot) {
                if (has(odd, 0, slot)) continue;
                std::size_t ones = 0;
                for (std::size_t at = 0; at < vectors.size(); at += words) ones += has(vectors, at, slot) ? 1 : 0;
                if (ones == 0 || ones == vectors.size() / words) {
                    entry.flags[slot] = ones == 0 ? 0U : 1U;
                    continue;
                }
#ifndef NEURA_WASM_RUNTIME
                if (!liveness) liveness.emplace(image_, region_.function);
                const bool dead = liveness->dead_scalar(entry.block, slot);
#else
                const bool dead = false; // Only tier 3 and the dump of a region read these facts.
#endif
                std::size_t k = 0;
                for (; k < representatives.size(); ++k) {
                    bool same = dead == representatives[k].second;
                    for (std::size_t at = 0; at < vectors.size(); at += words) {
                        same = same && has(vectors, at, slot) == has(vectors, at, representatives[k].first);
                    }
                    if (same) break;
                }
                if (k == representatives.size()) representatives.emplace_back(slot, dead);
                entry.flags[slot] = static_cast<std::uint32_t>(k) + 2;
            }
        }
    }

#ifndef NEURA_WASM_RUNTIME
    // Takes out of Entry::reads the slots that no run reads unset
    // (Entry::unset). analyse_entries asks whether some path of the graph
    // reads a slot before it writes it. A `match` that binds a value writes a
    // number for the arm it chose and the binding together, tests the number,
    // and reads the binding: the path that chose no arm and then takes the arm
    // that reads the binding is in the graph and is never run.
    //
    // This analysis runs forwards from block 0 and keeps, for each block, the
    // combinations that can arrive there of (a) the initialized flags of the
    // slots in doubt and (b) the constants held by the slots that decide exits.
    // A block whose inputs are all known takes the one exit its compiled form
    // chooses for them; every other block takes all of them. From the reads
    // of an unset slot this finds, it then works backwards over the
    // combinations and the edges a program follows, so that each entry keeps
    // the demands of the frames that arrive at its own block.
    //
    // It gives up, and the entries keep all their reads, when more than
    // `max_combinations` arrive at one block or `max_total` at all of them.
    // A slot a scheduler operation writes counts as not written, and as
    // holding nothing known.
    void analyse_unset_reads() {
        constexpr std::size_t max_combinations = 64;
        constexpr std::size_t max_total = 4096;
        const auto count = static_cast<std::uint32_t>(function_.frame_types.size());
        const auto n = static_cast<std::uint32_t>(blocks_.size());

        std::vector<std::uint32_t> flag_of(count, none);
        std::vector<std::uint32_t> doubtful;
        for (const auto& entry : region_.entries) {
            for (const auto slot : entry.reads) {
                if (slot < function_.parameter_count || entry.flags[slot] == 1 || flag_of[slot] != none) continue;
                flag_of[slot] = static_cast<std::uint32_t>(doubtful.size());
                doubtful.push_back(slot);
            }
        }
        if (doubtful.empty() || local_.size() != function_.blocks.size()) return;

        // The slots that hold a constant after some exit, and of those the
        // ones that decide an exit.
        std::vector<std::uint8_t> constant(count, 0);
        for (const auto& b : function_.blocks) {
            for (const auto& exit : b.exits) {
                for (const auto& assignment : exit.assignments) {
                    if (assignment.slot < count && known_constant(assignment.value)) constant[assignment.slot] = 1;
                }
            }
        }
        std::vector<std::uint8_t> decides(n, 0);
        std::vector<std::uint32_t> value_of(count, none);
        std::vector<std::uint32_t> values;
        for (std::uint32_t local = 0; local < n; ++local) {
            const auto& b = block(local);
            const auto kind = forms_[local].kind;
            if (b.exits.size() < 2 || (kind != BlockForm::Kind::Lifted && kind != BlockForm::Kind::Wired)) continue;
            if (kind == BlockForm::Kind::Lifted && forms_[local].lifted->uses_float) continue;
            if (!std::ranges::all_of(b.inputs, [&](const nvr::Value& input) {
                    return input.kind == nvr::ValueKind::Slot ? input.index < count && constant[input.index]
                                                              : known_constant(input).has_value();
                })) {
                continue;
            }
            decides[local] = 1;
            for (const auto& input : b.inputs) {
                if (input.kind != nvr::ValueKind::Slot || value_of[input.index] != none) continue;
                value_of[input.index] = static_cast<std::uint32_t>(values.size());
                values.push_back(input.index);
            }
        }
        if (values.empty()) return;

        // A combination: a bit for each slot in doubt, set where the slot is
        // initialized, a bit for each deciding slot whose value is known, and
        // the values. What nothing reads any more has no part in it: the
        // binding of a match that is over does not double what follows.
        const auto live = early_reads(true);
        using Combination = Bits;
        const auto words = (doubtful.size() + 63) / 64;
        const auto known_at = words * 64;
        const auto values_at = words + (values.size() + 63) / 64;
        const auto set_bit = [](Bits& bits, std::size_t at, bool to) {
            const auto mask = std::uint64_t{1} << (at % 64);
            bits[at / 64] = to ? bits[at / 64] | mask : bits[at / 64] & ~mask;
        };
        // By block, the parts of a combination that something still reads.
        std::vector<Bits> kept(n, Bits(values_at + values.size(), 0));
        for (std::uint32_t local = 0; local < n; ++local) {
            for (std::uint32_t k = 0; k < doubtful.size(); ++k) set_bit(kept[local], k, has_bit(live[local], doubtful[k]));
            for (std::uint32_t v = 0; v < values.size(); ++v) {
                if (!has_bit(live[local], values[v])) continue;
                set_bit(kept[local], known_at + v, true);
                kept[local][values_at + v] = ~std::uint64_t{0};
            }
        }
        struct Node {
            std::uint32_t local;
            Combination at;
            std::vector<std::uint32_t> from;  // the nodes the program goes on from
            Bits bad;                         // slots in doubt some run reads unset from here
        };
        std::vector<Node> nodes;
        std::vector<std::vector<std::uint32_t>> at_block(n);
        const auto add = [&](std::uint32_t local, Combination&& at) -> std::optional<std::uint32_t> {
            for (const auto id : at_block[local]) {
                if (nodes[id].at == at) return id;
            }
            if (at_block[local].size() >= max_combinations || nodes.size() >= max_total) return std::nullopt;
            const auto id = static_cast<std::uint32_t>(nodes.size());
            nodes.push_back({local, std::move(at), {}, Bits(words, 0)});
            at_block[local].push_back(id);
            return id;
        };

        const auto value = [&](const Combination& at, const nvr::Value& of) -> std::optional<std::uint64_t> {
            if (of.kind == nvr::ValueKind::Constant) return known_constant(of);
            if (of.kind != nvr::ValueKind::Slot || of.index >= count || value_of[of.index] == none) return std::nullopt;
            const auto v = value_of[of.index];
            return has_bit(at, known_at + v) ? std::optional(at[values_at + v]) : std::nullopt;
        };
        const auto after = [&](const Combination& at, const nvr::Exit& exit, std::uint32_t target, bool error) {
            auto next = at;
            const bool scheduler = exit.kind == nvr::ExitKind::Scheduler;
            const auto write = [&](std::uint32_t slot, std::optional<std::uint64_t> to, bool certain) {
                if (slot >= count) return;
                if (certain && flag_of[slot] != none) set_bit(next, flag_of[slot], true);
                if (value_of[slot] == none) return;
                set_bit(next, known_at + value_of[slot], to.has_value());
                next[values_at + value_of[slot]] = to.value_or(0);
            };
            for (const auto& assignment : exit.assignments) {
                write(assignment.slot, scheduler ? std::nullopt : value(at, assignment.value), !scheduler);
            }
            if (exit.result_slot != none) {
                // A host request writes the slot of the answer it had.
                const bool host = exit.kind == nvr::ExitKind::Host;
                const bool both = host && exit.resume == exit.error_resume;
                const bool certain = exit.kind == nvr::ExitKind::Call || exit.kind == nvr::ExitKind::State ||
                                     (host && !both && !error &&
                                      image_.types[image_.imports[exit.target].success_type].kind != nvr::TypeKind::Void);
                for (std::uint32_t word = 0; word < result_slot_count(image_, exit); ++word) {
                    write(exit.result_slot + word, std::nullopt, certain);
                }
            }
            if (exit.error_slot != none) {
                const bool certain = exit.kind == nvr::ExitKind::Host && exit.resume != exit.error_resume && error &&
                                     image_.types[image_.imports[exit.target].error_type].kind != nvr::TypeKind::Void;
                write(exit.error_slot, std::nullopt, certain);
            }
            const auto& keep = kept[target];
            for (std::size_t w = 0; w < next.size(); ++w) next[w] &= keep[w];
            return next;
        };

        if (!add(0, Combination(values_at + values.size(), 0))) return;
        std::vector<std::uint32_t> work;
        for (std::uint32_t id = 0; id < nodes.size(); ++id) {
            const auto local = nodes[id].local;
            const auto at = nodes[id].at;  // a copy: `nodes` grows below
            const auto& b = block(local);
            const bool runs = !stub(local);
            const auto read = [&](const nvr::Value& of) {
                if (of.kind != nvr::ValueKind::Slot || of.index >= count) return;
                const auto k = flag_of[of.index];
                if (k != none && !has_bit(at, k)) set_bit(nodes[id].bad, k, true);
            };
            if (runs) std::ranges::for_each(b.inputs, read);
            const auto only = decides[local] ? decided_exit(local, [&](const nvr::Value& of) { return value(at, of); })
                                             : std::nullopt;
            for (std::uint32_t e = 0; e < b.exits.size(); ++e) {
                if (only && *only != e) continue;
                const auto& exit = b.exits[e];
                const bool taken = takes(local, exit);
                if (taken) {
                    for (const auto& assignment : exit.assignments) read(assignment.value);
                    std::ranges::for_each(exit.arguments, read);
                }
                if (exit.kind == nvr::ExitKind::Return || exit.kind == nvr::ExitKind::Trap ||
                    exit.kind == nvr::ExitKind::MessageTrap) {
                    continue;
                }
                const auto follow = [&](std::uint32_t target, bool error) {
                    if (target >= n) return false;
                    const auto next = add(target, after(at, exit, target, error));
                    if (next && taken) nodes[*next].from.push_back(id);
                    return next.has_value();
                };
                if (!follow(exit.resume, false)) return;
                if (exit.kind == nvr::ExitKind::Host && !follow(exit.error_resume, true)) return;
            }
            if (std::ranges::any_of(nodes[id].bad, [](std::uint64_t bits) { return bits != 0; })) work.push_back(id);
        }
        while (!work.empty()) {
            const auto id = work.back();
            work.pop_back();
            for (const auto from : nodes[id].from) {
                bool grew = false;
                for (std::size_t w = 0; w < words; ++w) {
                    const auto more = nodes[id].bad[w] & ~nodes[from].bad[w];
                    nodes[from].bad[w] |= more;
                    grew |= more != 0;
                }
                if (grew) work.push_back(from);
            }
        }

        const bool verify = tier3::verify_enabled();
        for (auto& entry : region_.entries) {
            const auto& arriving = at_block[local_.at(entry.block)];
            std::vector<std::uint32_t> reads;
            for (const auto slot : entry.reads) {
                const auto k = flag_of[slot];
                bool unset = false;
                bool bad = false;
                for (const auto id : arriving) {
                    unset = unset || (k != none && !has_bit(nodes[id].at, k));
                    bad = bad || (k != none && has_bit(nodes[id].bad, k));
                }
                (unset && !bad ? entry.unset : reads).push_back(slot);
            }
            entry.reads = std::move(reads);
            if (!verify) continue;
            const auto& read_on = live[local_.at(entry.block)];
            for (const auto id : arriving) {
                const auto& at = nodes[id].at;
                Bits has;
                for (std::uint32_t k = 0; k < doubtful.size(); ++k) {
                    has.push_back(has_bit(read_on, doubtful[k]) ? has_bit(at, k) : Region::no_value);
                }
                for (std::uint32_t v = 0; v < values.size(); ++v) {
                    has.push_back(has_bit(at, known_at + v) ? at[values_at + v] : Region::no_value);
                }
                entry.arrivals.push_back(std::move(has));
            }
        }
        if (!verify) return;
        for (const auto slot : doubtful) region_.tracked.push_back({slot, true});
        for (const auto slot : values) region_.tracked.push_back({slot, false});
        const auto refuted = check_unset_reads(image_, region_, [&](std::uint32_t b, const nvr::Exit* exit) {
            return exit ? !takes(local_.at(b), *exit) : stub(local_.at(b));
        });
        if (refuted.refuted) {
            std::fprintf(stderr,
                         "neura: NEURA_TIER3_VERIFY: function %u reads slot %u unset at block %u after its entry at block %u, "
                         "against the entry analysis\n",
                         region_.function, refuted.slot, refuted.block, refuted.entry);
            std::abort();
        }
        if (std::ranges::all_of(region_.entries, [](const auto& entry) { return entry.unset.empty(); })) return;
        region_.unset_check = refuted.gave_up ? Region::UnsetCheck::GaveUp : Region::UnsetCheck::Agreed;
        if (refuted.gave_up) {
            std::fprintf(stderr,
                         "neura: NEURA_TIER3_VERIFY: function %u has too many combinations for the second walk over its unset "
                         "reads; the entry analysis is not checked there\n",
                         region_.function);
        }
    }

    // The bits of a constant that every run gives the same word: not a text,
    // bytes or static object, which the run gives a handle.
    std::optional<std::uint64_t> known_constant(const nvr::Value& value) const {
        if (value.kind != nvr::ValueKind::Constant) return std::nullopt;
        const auto& constant = image_.constants[value.index];
        const auto& type = image_.types[constant.type];
        if (type.kind == nvr::TypeKind::Text || type.kind == nvr::TypeKind::Bytes ||
            nvr::is_static_object_constant(type, constant) || constant.payload.size() > 8) {
            return std::nullopt;
        }
        std::uint64_t bits = 0;
        for (std::size_t b = 0; b < constant.payload.size(); ++b) bits |= std::uint64_t{constant.payload[b]} << (8 * b);
        return bits;
    }

    // The exit the compiled form of a block takes for its inputs, when `value`
    // knows them all.
    std::optional<std::uint32_t> decided_exit(std::uint32_t local, const auto& value) const {
        const auto& b = block(local);
        std::vector<std::uint64_t> inputs;
        for (const auto& input : b.inputs) {
            const auto bits = value(input);
            if (!bits) return std::nullopt;
            inputs.push_back(*bits);
        }
        std::optional<std::uint32_t> chosen;
        if (forms_[local].kind == BlockForm::Kind::Lifted) {
            const auto& lowered = *forms_[local].lifted;
            std::vector<std::uint64_t> outputs(lowered.outputs.size());
            chosen = lift::execute(lowered, inputs, outputs);
        } else {
            const auto& outputs = image_.graphs[b.graph].outputs;
            std::vector<bool> lanes;
            for (std::size_t i = 0; i < b.inputs.size(); ++i) {
                const auto width = nvr::lane_count(image_.types[b.inputs[i].type]);
                for (std::uint32_t bit = 0; bit < width; ++bit) lanes.push_back(bit < 64 && ((inputs[i] >> bit) & 1U) != 0);
            }
            chosen = 0;
            const auto count = nvr::selector_lanes(static_cast<std::uint32_t>(b.exits.size()));
            for (unsigned j = 0; j < count; ++j) {
                if (lanes.at(outputs.at(b.selector_start + j))) *chosen |= 1U << j;
            }
        }
        return chosen && *chosen < b.exits.size() ? chosen : std::nullopt;
    }
#endif

    std::uint32_t slot_register(std::uint32_t slot) {
        const auto [it, inserted] = slot_registers_.emplace(slot, static_cast<std::uint32_t>(region_.slots.size()));
        if (inserted) region_.slots.push_back(slot);
        return it->second;
    }

    std::uint32_t temporary() { return next_register_++; }

    // The exits of a block the region can take: those its form can select.
    void collect_slots() {
        // A function program's slot register r is frame slot r.
        for (std::uint32_t slot = 0; program_ && slot < function_.frame_types.size(); ++slot) slot_register(slot);
        for (std::uint32_t local = 0; local < blocks_.size(); ++local) {
            const auto& b = block(local);
            for (const auto& input : b.inputs) {
                if (input.kind == nvr::ValueKind::Slot) slot_register(input.index);
            }
            for (const auto& exit : b.exits) {
                if (!takes(local, exit)) continue;
                for (const auto& assignment : exit.assignments) {
                    slot_register(assignment.slot);
                    if (assignment.value.kind == nvr::ValueKind::Slot) slot_register(assignment.value.index);
                }
                for (const auto& argument : exit.arguments) {
                    if (argument.kind == nvr::ValueKind::Slot) slot_register(argument.index);
                }
                if (exit.kind == nvr::ExitKind::State && exit.result_slot != none) slot_register(exit.result_slot);
            }
        }
        next_register_ = static_cast<std::uint32_t>(region_.slots.size());
    }

    // Which slots are assigned on every path from the entry to each block
    // (a must-analysis over the region's edges; the entry is also entered
    // from outside, with nothing assigned), the slots the region writes,
    // and the reads that may precede every write: those slots must be
    // initialized at entry, and no other read can find a slot uninitialized.
    void analyse_assignments() {
        const auto count = region_.slots.size();
        const auto n = blocks_.size();
        std::vector<std::vector<std::uint8_t>> in(n, std::vector<std::uint8_t>(count, 1));
        in[0].assign(count, 0);
        std::vector<std::uint8_t> written(count, 0);
        const auto assigned = [&](const nvr::Exit& exit, std::vector<std::uint8_t>& set) {
            for (const auto& assignment : exit.assignments) set[slot_registers_.at(assignment.slot)] = 1;
            if (exit.kind == nvr::ExitKind::State && exit.result_slot != none) {
                set[slot_registers_.at(exit.result_slot)] = 1;
            }
        };
        for (bool changed = true; changed;) {
            changed = false;
            std::vector<std::vector<std::uint8_t>> next(n, std::vector<std::uint8_t>(count, 1));
            next[0].assign(count, 0);
            std::vector<std::uint8_t> reached(n, 0);
            reached[0] = 1;
            for (std::uint32_t local = 0; local < n; ++local) {
                for (const auto& exit : block(local).exits) {
                    if (!internal_exit(exit) || !in_region(exit.resume)) continue;
                    auto out = in[local];
                    assigned(exit, out);
                    const auto target = local_.at(exit.resume);
                    reached[target] = 1;
                    if (target == 0) continue;  // the entry is also entered with nothing assigned
                    for (std::size_t s = 0; s < count; ++s) next[target][s] &= out[s];
                }
            }
            for (std::uint32_t local = 0; local < n; ++local) {
                if (!reached[local]) next[local].assign(count, 0);
                if (next[local] != in[local]) {
                    in[local] = next[local];
                    changed = true;
                }
            }
        }
        assigned_in_ = in;
        std::vector<std::uint8_t> early(count, 0);
        for (std::uint32_t local = 0; local < n; ++local) {
            const auto& b = block(local);
            const auto read = [&](const nvr::Value& value) {
                if (value.kind != nvr::ValueKind::Slot) return;
                const auto reg = slot_registers_.at(value.index);
                if (!in[local][reg]) early[reg] = 1;
            };
            for (const auto& input : b.inputs) read(input);
            for (const auto& exit : b.exits) {
                if (!internal_exit(exit)) continue;
                for (const auto& assignment : exit.assignments) read(assignment.value);
                for (const auto& argument : exit.arguments) read(argument);
                assigned(exit, written);
            }
        }
        for (std::uint32_t r = 0; r < count; ++r) {
            if (written[r]) region_.written.push_back(r);
            if (early[r]) region_.entry_reads.push_back(r);
        }
    }

    // Checkpoints: the entry and the target of every back edge of a depth-
    // first search from it, so every cycle passes one. Each records the
    // most blocks and polls a path from it takes before the next
    // checkpoint or the region's end.
    void find_checkpoints() {
        const auto n = blocks_.size();
        checkpoint_of_.assign(n, none);
        std::vector<std::uint8_t> state(n, 0);  // 0 new, 1 on the stack, 2 done
        std::vector<std::uint8_t> header(n, 0);
        header[0] = 1;
        // A function program's checkpoints are its entries: block 0, the
        // resume blocks, the loop heads (find_entries).
        for (const auto& entry : region_.entries) header[local_.at(entry.block)] = 1;
        // Iterative depth-first search.
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{0, 0}};
        state[0] = 1;
        if (program_) stack.clear();
        while (!stack.empty()) {
            auto& [local, next] = stack.back();
            const auto& exits = block(local).exits;
            if (next == exits.size()) {
                state[local] = 2;
                stack.pop_back();
                continue;
            }
            const auto& exit = exits[next++];
            if (!internal_exit(exit) || !in_region(exit.resume)) continue;
            const auto target = local_.at(exit.resume);
            if (state[target] == 1) {
                header[target] = 1;
            } else if (state[target] == 0) {
                state[target] = 1;
                stack.emplace_back(target, 0);
            }
        }
        std::vector<std::optional<std::pair<std::uint64_t, std::uint64_t>>> memo(n);
        // The longest path from `local`, in blocks and in polls, along edges
        // that do not enter a checkpoint: those edges form an acyclic graph,
        // since every back edge enters one.
        std::function<std::pair<std::uint64_t, std::uint64_t>(std::uint32_t)> longest = [&](std::uint32_t local) {
            if (memo[local]) return *memo[local];
            std::uint64_t steps = 0;
            std::uint64_t polls = 0;
            for (const auto& exit : block(local).exits) {
                if (!takes(local, exit)) continue;
                std::uint64_t s = 0;
                std::uint64_t p = 0;
                if (edge(local, exit)) {
                    const auto target = local_.at(exit.resume);
                    if (!header[target]) std::tie(s, p) = longest(target);
                }
                if ((exit.kind == nvr::ExitKind::Continue || exit.kind == nvr::ExitKind::Call) && exit.poll) ++p;
                steps = std::max(steps, s);
                polls = std::max(polls, p);
            }
            memo[local] = std::make_pair(steps + 1, polls);
            return *memo[local];
        };
        for (std::uint32_t local = 0; local < n; ++local) {
            if (!header[local]) continue;
            const auto [steps, polls] = longest(local);
            checkpoint_of_[local] = static_cast<std::uint32_t>(region_.checkpoints.size());
            region_.checkpoints.push_back({blocks_[local], steps, polls});
        }
    }

    // The register of constant `index` masked to `width` bits. A scalar
    // constant's value is its payload, little-endian, as the executor
    // reads it (Execution::State::start): it becomes an immediate. Text,
    // bytes and static objects use handles the run assigns and load the
    // materialized value from the run's constants at entry.
    std::uint32_t constant_register(std::uint32_t index, unsigned width) {
        const auto key = std::make_pair(index, std::min(width, 64U));
        if (const auto it = constant_registers_.find(key); it != constant_registers_.end()) return it->second;
        const auto reg = temporary();
        const auto& constant = image_.constants[index];
        const auto& type = image_.types[constant.type];
        const bool materialized = type.kind == nvr::TypeKind::Text || type.kind == nvr::TypeKind::Bytes ||
                                  nvr::is_static_object_constant(type, constant);
        if (!materialized && constant.payload.size() <= 8) {
            std::uint64_t bits = 0;
            for (std::size_t b = 0; b < constant.payload.size(); ++b) {
                bits |= std::uint64_t{constant.payload[b]} << (8 * b);
            }
            region_.immediates.emplace_back(reg, bits & lift::mask_of(key.second));
        } else {
            region_.constants.push_back({reg, index, static_cast<std::uint8_t>(key.second)});
        }
        constant_registers_.emplace(key, reg);
        return reg;
    }

    void emit(Op op) { region_.code.push_back(op); }

    // The register holding block input `i`, masked to `width` lanes for a
    // lowered block (as lift::execute masks its inputs) or whole for a
    // wired one.
    std::uint32_t input_register(const nvr::Value& input, unsigned width, bool masked) {
        if (input.kind == nvr::ValueKind::Constant) return constant_register(input.index, masked ? width : 64);
        const auto reg = slot_registers_.at(input.index);
        if (!masked || width >= 64) return reg;
        const auto temp = temporary();
        Op op;
        op.code = Code::Mask;
        op.dst = temp;
        op.a = reg;
        op.width = static_cast<std::uint8_t>(width);
        emit(op);
        return temp;
    }

    void emit_block(std::uint32_t local) {
        const auto image_block = blocks_[local];
        const auto& b = block(local);
        const auto& form = forms_[local];
        labels_.resize(std::max<std::size_t>(labels_.size(), local + 1));
        labels_[local] = static_cast<std::uint32_t>(region_.code.size());
        if (checkpoint_of_[local] != none) {
            Op op;
            op.code = Code::Budget;
            op.a = checkpoint_of_[local];
            op.block = image_block;
            emit(op);
        }
        if (stub(local)) {
            // Tier 1 runs this block: nothing of it is compiled.
            Op op;
            op.code = Code::Deopt;
            op.block = image_block;
            emit(op);
            ++region_.stubs;
            return;
        }
        // Lane values: the register of the value at each first lane.
        std::map<std::uint32_t, std::uint32_t> lanes;
        std::optional<std::uint32_t> fixed_exit;
        std::optional<std::uint32_t> condition;
        std::uint32_t if_true = 0;
        std::uint32_t if_false = 0;
        std::optional<std::uint32_t> selector;
        // A dispatch block of a function program: the register of its tag
        // (the lowered block's input 0) and its table.
        std::optional<std::uint32_t> dispatch_tag;
        const lift::LoweredBlock* dispatch_block = nullptr;
        std::vector<std::uint32_t> input_regs;
        if (form.kind == BlockForm::Kind::Lifted) {
            const auto& lowered = *form.lifted;
            region_.uses_float = region_.uses_float || lowered.uses_float;
            std::vector<std::uint32_t> regs;
            for (std::size_t i = 0; i < b.inputs.size(); ++i) {
                regs.push_back(input_register(b.inputs[i], lowered.input_widths[i], true));
            }
            for (const auto& in : lowered.code) {
                const auto dst = temporary();
                Op op;
                op.code = Code::Lift;
                op.dst = dst;
                op.a = in.a < regs.size() ? regs[in.a] : 0;
                op.b = in.b < regs.size() ? regs[in.b] : 0;
                op.block = image_block;
                op.index = static_cast<std::uint32_t>(region_.instructions.size());
                region_.instructions.push_back(in);
                emit(op);
                regs.push_back(dst);
            }
            for (const auto& output : lowered.outputs) lanes[output.first_lane] = regs[output.reg];
            switch (lowered.selection) {
            case lift::LoweredBlock::Selection::Fixed: fixed_exit = lowered.fixed_exit; break;
            case lift::LoweredBlock::Selection::Condition:
                condition = regs[lowered.condition];
                if_true = lowered.exit_if_true;
                if_false = lowered.exit_if_false;
                break;
            case lift::LoweredBlock::Selection::Dispatch:
                if (program_ && !checkable_ && !regs.empty()) {
                    dispatch_tag = regs[0];
                    dispatch_block = &lowered;
                } else {
                    fixed_exit = none;
                }
                break;
            }
        } else if (form.kind == BlockForm::Kind::Wired) {
            const auto& graph = image_.graphs[b.graph];
            std::vector<GatherBit> sources;
            for (const auto& input : b.inputs) {
                const auto count = nvr::lane_count(image_.types[input.type]);
                const auto reg = input_register(input, count, false);
                for (std::uint32_t bit = 0; bit < count; ++bit) sources.push_back({reg, bit});
            }
            const auto gather = [&](std::uint32_t first, std::uint32_t count) {
                // Lanes that are one register's low bits in order are that
                // register, masked when they are fewer than 64.
                bool in_order = true;
                for (std::uint32_t i = 0; i < count && in_order; ++i) {
                    const auto source = sources.at(graph.outputs.at(first + i));
                    in_order = source.reg == sources.at(graph.outputs.at(first)).reg && source.bit == i;
                }
                if (in_order && count > 0) {
                    const auto reg = sources.at(graph.outputs.at(first)).reg;
                    if (count >= 64) return reg;
                    const auto dst = temporary();
                    Op op;
                    op.code = Code::Mask;
                    op.dst = dst;
                    op.a = reg;
                    op.width = width_of_count(count);
                    emit(op);
                    return dst;
                }
                const auto dst = temporary();
                Op op;
                op.code = Code::Gather;
                op.dst = dst;
                op.index = static_cast<std::uint32_t>(region_.gathers.size());
                op.width = width_of_count(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    region_.gathers.push_back(sources.at(graph.outputs.at(first + i)));
                }
                emit(op);
                return dst;
            };
            for (const auto& exit : b.exits) {
                if (!takes(local, exit)) continue;
                const auto lane_value = [&](const nvr::Value& value) {
                    if (value.kind == nvr::ValueKind::Lanes && !lanes.contains(value.index)) {
                        lanes[value.index] = gather(value.index, nvr::lane_count(image_.types[value.type]));
                    }
                };
                for (const auto& assignment : exit.assignments) lane_value(assignment.value);
                for (const auto& argument : exit.arguments) lane_value(argument);
            }
            if (b.exits.size() > 1) {
                selector = gather(b.selector_start, nvr::selector_lanes(static_cast<std::uint32_t>(b.exits.size())));
            } else {
                fixed_exit = 0;
            }
        } else {
            fixed_exit = 0;
        }

        // Exit code. Branch and Switch targets name exit labels, resolved
        // as each exit is emitted.
        std::vector<std::uint32_t> exit_labels(b.exits.size(), none);
        std::vector<std::size_t> branch_ops;
        std::size_t switch_first = 0;
        if (condition) {
            Op op;
            op.code = Code::Branch;
            op.a = *condition;
            op.block = image_block;
            branch_ops.push_back(region_.code.size());
            emit(op);
        } else if (selector) {
            Op op;
            op.code = Code::Switch;
            op.a = *selector;
            op.block = image_block;
            op.width = static_cast<std::uint8_t>(std::min<std::size_t>(b.exits.size(), 255));
            op.index = static_cast<std::uint32_t>(region_.operands.size());
            switch_first = region_.operands.size();
            region_.operands.resize(region_.operands.size() + b.exits.size(), none);
            emit(op);
        }
        std::size_t dispatch_first = 0;
        if (dispatch_tag) {
            // As lift::execute selects a dispatch block's exit
            // (lowered_block.cpp): the table's exit for the tag, else the
            // default exit, which is compiled as a deoptimization.
            Op op;
            op.code = Code::Dispatch;
            op.a = *dispatch_tag;
            op.block = image_block;
            op.index = static_cast<std::uint32_t>(region_.dispatch_tables.size());
            region_.dispatch_tables.push_back({dispatch_block->dispatch, dispatch_block->dispatch_default});
            op.width = static_cast<std::uint8_t>(std::min<std::size_t>(b.exits.size(), 255));
            op.other = static_cast<std::uint32_t>(region_.operands.size());
            dispatch_first = region_.operands.size();
            region_.operands.resize(region_.operands.size() + b.exits.size(), none);
            emit(op);
            for (std::uint32_t e = 0; e < b.exits.size(); ++e) {
                region_.operands[dispatch_first + e] = static_cast<std::uint32_t>(region_.code.size());
                if (e == dispatch_block->dispatch_default || b.exits[e].kind != nvr::ExitKind::Call) {
                    Op deopt;
                    deopt.code = Code::Deopt;
                    deopt.block = image_block;
                    emit(deopt);
                } else {
                    emit_exit(local, e, lanes);
                }
            }
            return;
        }
        std::vector<std::uint32_t> wanted;
        if (fixed_exit) {
            if (*fixed_exit != none) wanted.push_back(*fixed_exit);
        } else if (condition) {
            wanted = {if_true, if_false};
        } else {
            for (std::uint32_t e = 0; e < b.exits.size(); ++e) wanted.push_back(e);
        }
        if (fixed_exit && *fixed_exit == none) {
            // A dispatch: every exit is a call.
            Op op;
            op.code = Code::Deopt;
            op.block = image_block;
            emit(op);
        }
        for (const auto e : wanted) {
            if (exit_labels[e] != none) continue;
            exit_labels[e] = static_cast<std::uint32_t>(region_.code.size());
            emit_exit(local, e, lanes);
        }
        if (condition) {
            auto& op = region_.code[branch_ops.front()];
            op.target = exit_labels[if_true];
            op.other = exit_labels[if_false];
        } else if (selector) {
            for (std::uint32_t e = 0; e < b.exits.size(); ++e) region_.operands[switch_first + e] = exit_labels[e];
        }
    }

    // The register a value of an exit reads, with the reference check the
    // commit makes for a reference read from lanes.
    std::uint32_t value_register(const nvr::Value& value, const std::map<std::uint32_t, std::uint32_t>& lanes,
                                 std::uint32_t image_block) {
        switch (value.kind) {
        case nvr::ValueKind::Slot: return slot_registers_.at(value.index);
        case nvr::ValueKind::Constant: return constant_register(value.index, 64);
        case nvr::ValueKind::Lanes: {
            const auto reg = lanes.at(value.index);
            if (nvr::is_reference(image_.types[value.type].kind)) {
                Op op;
                op.code = Code::CheckRef;
                op.a = reg;
                op.index = value.type;
                op.block = image_block;
                emit(op);
            }
            return reg;
        }
        }
        return 0;
    }

    void emit_exit(std::uint32_t local, std::uint32_t e, const std::map<std::uint32_t, std::uint32_t>& lanes) {
        const auto image_block = blocks_[local];
        const auto& exit = block(local).exits[e];
        if (!takes(local, exit)) {
            Op op;
            op.code = Code::Deopt;
            op.block = image_block;
            emit(op);
            return;
        }
        if (exit.kind == nvr::ExitKind::Host) {
            // Nothing of the block has committed: a run that does not serve
            // the request in place goes on as before (tier 1 runs the block).
            const auto here = static_cast<std::uint32_t>(region_.code.size());
            Op ready;
            ready.code = Code::HostReady;
            ready.block = image_block;
            ready.index = exit.target;
            ready.other = here + 1;
            ready.target = here + 2;
            emit(ready);
            Op deopt;
            deopt.code = Code::Deopt;
            deopt.block = image_block;
            emit(deopt);
        }
        // Resolve every value against the state before the transition.
        std::vector<std::uint32_t> sources;
        for (const auto& assignment : exit.assignments) {
            sources.push_back(value_register(assignment.value, lanes, image_block));
        }
        std::vector<std::uint32_t> arguments;
        for (const auto& argument : exit.arguments) arguments.push_back(value_register(argument, lanes, image_block));
        std::uint32_t result = none;
        if ((exit.kind == nvr::ExitKind::State || exit.kind == nvr::ExitKind::Scheduler) && !helper(exit)) {
            // These operations read no frame slots beyond their explicit
            // operands. They can run before the assignments commit, while
            // a trap can still deoptimize.
            Op op;
            op.code = Code::State;
            op.index = static_cast<std::uint32_t>(region_.exits.size());
            region_.exits.push_back(&exit);
            op.other = static_cast<std::uint32_t>(region_.operands.size());
            op.width = width_of_count(arguments.size());
            region_.operands.insert(region_.operands.end(), arguments.begin(), arguments.end());
            op.block = image_block;
            if (exit.result_slot != none) {
                result = temporary();
                op.dst = result;
            } else {
                op.dst = none;
            }
            emit(op);
        }
        // Parallel assignment: a source that is a slot this exit assigns is
        // copied first.
        std::set<std::uint32_t> targets;
        for (const auto& assignment : exit.assignments) targets.insert(slot_registers_.at(assignment.slot));
        const auto protect = [&](std::uint32_t& source) {
            if (source < region_.slots.size() && targets.contains(source)) {
                const auto temp = temporary();
                Op op;
                op.code = Code::Move;
                op.dst = temp;
                op.a = source;
                emit(op);
                source = temp;
            }
        };
        for (auto& source : sources) protect(source);
        // A call's arguments and a return's value are read before the
        // assignments commit too (commit_exit resolves every value first).
        const bool run_helper = helper(exit);
        const bool transfer = exit.kind == nvr::ExitKind::Call || exit.kind == nvr::ExitKind::Return ||
                              exit.kind == nvr::ExitKind::Host || run_helper;
        for (auto& argument : arguments) {
            if (transfer) protect(argument);
        }
        for (std::size_t i = 0; i < exit.assignments.size(); ++i) {
            Op op;
            op.code = Code::Store;
            op.dst = slot_registers_.at(exit.assignments[i].slot);
            op.a = sources[i];
            emit(op);
        }
        if (exit.kind == nvr::ExitKind::Call) {
            // The call completes its block (the step, the push, the poll):
            // tier2_steps.inc, run_program.
            Op op;
            op.code = Code::Call;
            op.block = image_block;
            op.index = static_cast<std::uint32_t>(region_.exits.size());
            region_.exits.push_back(&exit);
            op.other = static_cast<std::uint32_t>(region_.operands.size());
            op.width = width_of_count(arguments.size());
            region_.operands.insert(region_.operands.end(), arguments.begin(), arguments.end());
            op.a = exit.target;
            op.dst = exit.result_slot;
            op.target = label_base + local_.at(exit.resume);
            emit(op);
            return;
        }
        if (run_helper) {
            // The block commits, then the reference operation runs: a fault
            // is the run's trap, not a deoptimization (tier2_steps.inc).
            Op op;
            op.code = Code::Helper;
            op.block = image_block;
            op.index = static_cast<std::uint32_t>(region_.exits.size());
            region_.exits.push_back(&exit);
            op.other = static_cast<std::uint32_t>(region_.operands.size());
            op.width = width_of_count(arguments.size());
            region_.operands.insert(region_.operands.end(), arguments.begin(), arguments.end());
            op.dst = exit.result_slot;
            op.target = label_base + local_.at(exit.resume);
            emit(op);
            return;
        }
        if (exit.kind == nvr::ExitKind::Host) {
            const auto& import = image_.imports[exit.target];
            const auto answer = [&](std::uint32_t type) {
                return image_.types[type].kind == nvr::TypeKind::Void ? none : temporary();
            };
            const auto at = region_.code.size();
            Op op;
            op.code = Code::Host;
            op.block = image_block;
            op.index = static_cast<std::uint32_t>(region_.exits.size());
            region_.exits.push_back(&exit);
            op.other = static_cast<std::uint32_t>(region_.operands.size());
            op.width = width_of_count(arguments.size());
            region_.operands.insert(region_.operands.end(), arguments.begin(), arguments.end());
            op.dst = answer(import.success_type);
            op.a = answer(import.error_type);
            emit(op);
            // The two continuations: the answer into its slot, and the resume
            // block. The request's step is the Host's.
            const auto resume = [&](std::uint32_t source, std::uint32_t slot, std::uint32_t to) {
                const auto label = static_cast<std::uint32_t>(region_.code.size());
                if (source != none) {
                    Op store;
                    store.code = Code::Store;
                    store.dst = slot_registers_.at(slot);
                    store.a = source;
                    emit(store);
                }
                Op next;
                next.code = Code::Jump;
                next.block = image_block;
                next.target = label_base + local_.at(to);
                emit(next);
                return label;
            };
            const auto succeeded = resume(op.dst, exit.result_slot, exit.resume);
            const auto failed = resume(op.a, exit.error_slot, exit.error_resume);
            region_.code[at].target = succeeded;
            region_.code[at].b = failed;
            return;
        }
        if (exit.kind == nvr::ExitKind::Return) {
            Op op;
            op.code = Code::Return;
            op.block = image_block;
            op.a = arguments.empty() ? none : arguments.front();
            if (arguments.size() > 1) {
                // A function with several result words (NVR 1.7): one
                // register per word, in operands[other, other + width).
                op.other = static_cast<std::uint32_t>(region_.operands.size());
                op.width = width_of_count(arguments.size());
                region_.operands.insert(region_.operands.end(), arguments.begin(), arguments.end());
            }
            emit(op);
            return;
        }
        if (result != none) {
            Op op;
            op.code = Code::Store;
            op.dst = slot_registers_.at(exit.result_slot);
            op.a = result;
            emit(op);
        }
        if (exit.kind == nvr::ExitKind::Continue && exit.poll) {
            Op op;
            op.code = Code::Poll;
            op.block = image_block;
            op.index = exit.resume;
            emit(op);
        }
        Op complete;
        complete.code = Code::Complete;
        complete.block = image_block;
        emit(complete);
        Op next;
        if (in_region(exit.resume)) {
            next.code = Code::Jump;
            next.target = label_base + local_.at(exit.resume);
        } else {
            next.code = Code::Leave;
            next.target = exit.resume;
        }
        next.block = image_block;
        emit(next);
    }

    const nvr::Image& image_;
    const nvr::Function& function_;
    const std::vector<std::uint32_t>& blocks_;
    const std::vector<BlockForm>& forms_;
    // A function program (Region::program), compiled for the region check.
    bool program_ = false;
    bool checkable_ = false;
    bool channels_wait_ = false;
    // One loop of a function (form_loop).
    bool loop_ = false;
    bool opens_hook_ = false;
    std::map<std::uint32_t, std::uint32_t> local_;
    Region region_;
    std::map<std::uint32_t, std::uint32_t> slot_registers_;
    std::map<std::pair<std::uint32_t, unsigned>, std::uint32_t> constant_registers_;
    mutable std::optional<bool> takes_reference_;
    std::uint32_t next_register_ = 0;
    std::vector<std::vector<std::uint8_t>> assigned_in_;
    std::vector<std::uint32_t> checkpoint_of_;
    std::vector<std::uint32_t> labels_;
};

} // namespace

bool scheduler_read(const nvr::Exit& exit) {
    return exit.kind == nvr::ExitKind::Scheduler &&
           (exit.scheduler == nvr::SchedulerOp::TaskCancelled || exit.scheduler == nvr::SchedulerOp::TaskDeadline);
}

bool task_operation_in_place(const nvr::Exit& exit) {
    if (exit.kind != nvr::ExitKind::Scheduler || exit.poll || !exit.assignments.empty()) return false;
    switch (exit.scheduler) {
    case nvr::SchedulerOp::ChannelSend: return exit.arguments.size() == 2;
    case nvr::SchedulerOp::ChannelReceive: return exit.arguments.size() == 1;
    case nvr::SchedulerOp::Take:
    case nvr::SchedulerOp::TaskCancelled:
    case nvr::SchedulerOp::TaskDeadline: return exit.arguments.empty();
    default: return false;
    }
}

bool channel_transfer(const nvr::Exit& exit) {
    if (exit.kind != nvr::ExitKind::Scheduler) return false;
    switch (exit.scheduler) {
    case nvr::SchedulerOp::ChannelSend:
    case nvr::SchedulerOp::ChannelTrySend:
    case nvr::SchedulerOp::ChannelReceive:
    case nvr::SchedulerOp::ChannelTryReceive:
    case nvr::SchedulerOp::Take: return true;
    default: return false;
    }
}

bool inline_state_operation(const nvr::Exit& exit) {
    if (nvr::extended_reference_state(exit)) return false;
    switch (exit.operation) {
    case nvr::StateOp::ReadTag:
    case nvr::StateOp::ReadField:
    case nvr::StateOp::WriteField:
    case nvr::StateOp::ReadGlobal:
    case nvr::StateOp::WriteGlobal:
    case nvr::StateOp::ReadLength:
    case nvr::StateOp::ReadElement:
    case nvr::StateOp::WriteElement:
    case nvr::StateOp::ReadVersion:
    case nvr::StateOp::ReadComponent:
    case nvr::StateOp::WriteComponent:
    case nvr::StateOp::TextEqual:
    case nvr::StateOp::ClassIs:
    case nvr::StateOp::ClassCast:
        return true;
    case nvr::StateOp::ScalarText:
        // With an enum's names as arguments it selects one; with one
        // argument it builds text.
        return exit.arguments.size() > 1;
    default:
        return false;
    }
}

Formation form_region(const nvr::Image& image, std::uint32_t function, std::uint32_t entry,
                      const std::function<BlockForm(std::uint32_t block)>& form, std::size_t max_blocks) {
    Formation result;
    const auto& blocks = image.functions.at(function).blocks;
    std::map<std::uint32_t, BlockForm> forms;
    const auto admissible = [&](std::uint32_t b) {
        if (const auto it = forms.find(b); it != forms.end()) return it->second.kind != BlockForm::Kind::None;
        auto f = form(b);
        if (f.kind == BlockForm::Kind::None && f.pending) result.pending = true;
        // A dispatch block's exits are all calls; a block with no exit that
        // can stay in a region is only overhead in one.
        if (f.kind == BlockForm::Kind::Lifted && f.lifted->selection == lift::LoweredBlock::Selection::Dispatch) {
            f.kind = BlockForm::Kind::None;
        }
        if (f.kind != BlockForm::Kind::None &&
            std::none_of(blocks[b].exits.begin(), blocks[b].exits.end(), internal_exit)) {
            f.kind = BlockForm::Kind::None;
        }
        forms.emplace(b, f);
        return f.kind != BlockForm::Kind::None;
    };
    if (!admissible(entry)) {
        result.reason = "the entry is not lifted or cannot continue in a region";
        return result;
    }
    std::vector<std::uint32_t> members{entry};
    std::set<std::uint32_t> seen{entry};
    for (std::size_t next = 0; next < members.size(); ++next) {
        for (const auto& exit : blocks[members[next]].exits) {
            if (!internal_exit(exit) || seen.contains(exit.resume) || members.size() >= max_blocks) continue;
            if (!admissible(exit.resume)) continue;
            seen.insert(exit.resume);
            members.push_back(exit.resume);
        }
    }
    const bool internal_edge = std::any_of(members.begin(), members.end(), [&](std::uint32_t b) {
        return std::any_of(blocks[b].exits.begin(), blocks[b].exits.end(),
                           [&](const nvr::Exit& exit) { return internal_exit(exit) && seen.contains(exit.resume); });
    });
    if (!internal_edge) {
        result.reason = "no exit stays in the region";
        return result;
    }
    std::vector<BlockForm> member_forms;
    for (const auto b : members) member_forms.push_back(forms.at(b));
    Compiler compiler(image, function, members, member_forms);
    result.region = compiler.compile();
    return result;
}

const Region::Entry* Region::entry_at(std::uint32_t block) const {
    const auto found = std::lower_bound(entries.begin(), entries.end(), block,
                                        [](const Entry& entry, std::uint32_t b) { return entry.block < b; });
    return found != entries.end() && found->block == block ? &*found : nullptr;
}

Formation form_program(const nvr::Image& image, std::uint32_t function,
                       const std::function<BlockForm(std::uint32_t block)>& form, bool checkable, bool channels_wait) {
    Formation result;
    const auto& decoded = image.functions.at(function);
    if (decoded.blocks.empty() || decoded.blocks.size() > 4096 || decoded.frame_types.size() > 65535) {
        result.reason = "the function is too large for a program";
        return result;
    }
    std::vector<std::uint32_t> blocks;
    std::vector<BlockForm> forms;
    for (std::uint32_t b = 0; b < decoded.blocks.size(); ++b) {
        auto f = form(b);
        if (f.kind == BlockForm::Kind::None) {
            // A block tier 1 does not run lifted, wired, or empty becomes a
            // stub, unless it is the entry block.
            result.pending = result.pending || f.pending;
        }
        blocks.push_back(b);
        forms.push_back(f);
    }
    if (forms.front().kind == BlockForm::Kind::None) {
        result.pending = forms.front().pending;
        result.reason = forms.front().pending ? "the entry block of the function is not settled yet"
                                              : "the entry block of the function is not lifted, wired, or empty";
        return result;
    }
    Compiler compiler(image, function, blocks, forms, true, checkable, channels_wait);
    result.region = compiler.compile();
    return result;
}

Formation form_loop(const nvr::Image& image, std::uint32_t function, std::span<const std::uint32_t> loop,
                    const std::function<BlockForm(std::uint32_t block)>& form) {
    Formation result;
    if (loop.empty() || image.functions.at(function).frame_types.size() > 65535) {
        result.reason = "the function is too large for a program";
        return result;
    }
    // Ascending, as Region::entries is.
    std::vector<std::uint32_t> blocks(loop.begin(), loop.end());
    std::ranges::sort(blocks);
    std::vector<BlockForm> forms;
    for (const auto b : blocks) forms.push_back(form(b));
    result.region = Compiler(image, function, blocks, forms, true, true, false, true).compile();
    return result;
}

std::string describe(const Region& region) {
    std::ostringstream out;
    if (region.program) {
        out << "program " << region.program_id << " entries:";
        for (const auto& entry : region.entries) {
            out << " b" << entry.block << "@" << entry.label << " reads(";
            for (const auto s : entry.reads) out << " s" << s;
            out << " )";
            if (entry.unset.empty()) continue;
            out << " unset(";
            for (const auto s : entry.unset) out << " s" << s;
            out << " )";
        }
        out << "\n";
        for (const auto& entry : region.entries) {
            if (entry.flags.empty()) continue;
            out << "  flags b" << entry.block << ":";
            std::map<std::uint32_t, std::string> by_fact;
            for (std::uint32_t s = 0; s < entry.flags.size(); ++s) {
                if (entry.flags[s] != Region::flag_unknown) by_fact[entry.flags[s]] += " s" + std::to_string(s);
            }
            for (const auto& [fact, slots] : by_fact) {
                out << (fact == 0 ? " zero(" : fact == 1 ? " one(" : " same(") << slots << " )";
            }
            out << "\n";
        }
    }
    out << "region function " << region.function << " entry " << region.entry << ": " << region.blocks.size()
        << " blocks, " << region.slots.size() << " slot registers, " << region.register_count << " registers\n";
    out << "  slots:";
    for (std::size_t r = 0; r < region.slots.size(); ++r) out << " r" << r << "=s" << region.slots[r];
    out << "\n  entry reads:";
    for (const auto r : region.entry_reads) out << " r" << r;
    out << "\n  written:";
    for (const auto r : region.written) out << " r" << r;
    out << "\n  constants:";
    for (const auto& constant : region.constants) out << " r" << constant.reg << "=c" << constant.index;
    out << "\n  immediates:";
    for (const auto& [reg, value] : region.immediates) out << " r" << reg << "=" << value;
    out << "\n  checkpoints:";
    for (const auto& c : region.checkpoints) {
        out << " b" << c.block << "(" << c.steps << " steps, " << c.polls << " polls)";
    }
    out << "\n";
    const auto completed = [](const Op& op) {
        return (op.flags & completes) ? " (completes block " + std::to_string(op.block) + ")" : std::string();
    };
    static const char* names[] = {"budget", "lift", "mask", "move", "gather", "store", "branch", "switch",
                                  "jump", "checkref", "state", "poll", "complete", "leave", "deopt",
                                  "call", "return", "dispatch", "helper", "hostready", "host"};
    static_assert(std::size(names) == static_cast<std::size_t>(Code::Host) + 1);
    for (std::size_t pc = 0; pc < region.code.size(); ++pc) {
        const auto& op = region.code[pc];
        out << "  " << pc << ": " << names[static_cast<int>(op.code)];
        switch (op.code) {
        case Code::Budget: out << " checkpoint " << op.a << " block " << op.block; break;
        case Code::Lift:
            out << " r" << op.dst << " = op" << static_cast<int>(region.instructions[op.index].op) << "(r" << op.a
                << ", r" << op.b << ") block " << op.block << ((op.flags & defines) ? " (defines its slot)" : "");
            break;
        case Code::Mask: out << " r" << op.dst << " = r" << op.a << " & mask " << int(op.width); break;
        case Code::Move:
        case Code::Store: out << " r" << op.dst << " = r" << op.a; break;
        case Code::Gather: out << " r" << op.dst << " = " << int(op.width) << " lanes"; break;
        case Code::Branch: out << " r" << op.a << " ? " << op.target << " : " << op.other; break;
        case Code::Switch: out << " r" << op.a << " of " << int(op.width) << " block " << op.block; break;
        case Code::Jump: out << " " << op.target << completed(op); break;
        case Code::CheckRef: out << " r" << op.a << " type " << op.index; break;
        case Code::State:
            out << " op" << static_cast<int>(region.exits[op.index]->operation) << " -> "
                << (op.dst == none ? std::string("none") : "r" + std::to_string(op.dst)) << " block " << op.block;
            break;
        case Code::Poll:
        case Code::Complete: out << " block " << op.block; break;
        case Code::Leave: out << " to block " << op.target << completed(op); break;
        case Code::Deopt: out << " block " << op.block; break;
        case Code::Call:
            out << " function " << op.a << " block " << op.block << " resume at " << op.target;
            break;
        case Code::Return:
            if (op.width > 1) {
                for (unsigned i = 0; i < op.width; ++i) out << " r" << region.operands[op.other + i];
            } else {
                out << " " << (op.a == none ? std::string("nothing") : "r" + std::to_string(op.a));
            }
            out << " block " << op.block;
            break;
        case Code::Dispatch: out << " r" << op.a << " table " << op.index << " block " << op.block; break;
        case Code::Helper:
            if (region.exits[op.index]->kind == nvr::ExitKind::Scheduler) {
                out << " scheduler op" << static_cast<int>(region.exits[op.index]->scheduler);
            } else {
                out << " op" << static_cast<int>(region.exits[op.index]->operation);
            }
            out << " -> "
                << (op.dst == none ? std::string("none") : "r" + std::to_string(op.dst)) << " block " << op.block
                << " resume at " << op.target;
            break;
        case Code::HostReady:
            out << " import " << op.index << " ? " << op.target << " : " << op.other << " block " << op.block;
            break;
        case Code::Host:
            out << " import " << region.exits[op.index]->target << " ->";
            for (const auto reg : {op.dst, op.a}) out << " " << (reg == none ? "none" : "r" + std::to_string(reg));
            out << " block " << op.block << " resume at " << op.target << " or " << op.b;
            break;
        }
        out << "\n";
    }
    return out.str();
}

bool returns_in_region(const nvr::Image& image, const nvr::Function& function) {
    // The slots that hold the tokens of the frame's open regions, the
    // outermost first, at the start of each block that is reached.
    using Open = std::vector<std::uint32_t>;
    constexpr std::size_t most = 16;
    std::vector<std::optional<Open>> at(function.blocks.size());
    std::vector<std::uint32_t> work;
    bool uncertain = function.blocks.empty();
    const auto reach = [&](std::uint32_t block, const Open& open) {
        if (block >= at.size() || open.size() > most) uncertain = true;
        else if (!at[block]) at[block] = open, work.push_back(block);
        else if (*at[block] != open) uncertain = true;
    };
    if (!uncertain) reach(0, {});
    while (!uncertain && !work.empty()) {
        const auto block = work.back();
        work.pop_back();
        for (const auto& exit : function.blocks[block].exits) {
            if (exit.kind == nvr::ExitKind::Trap || exit.kind == nvr::ExitKind::MessageTrap) continue;
            auto open = *at[block];
            if (exit.kind == nvr::ExitKind::Return) {
                if (!open.empty()) return true;
                continue;
            }
            const bool state = exit.kind == nvr::ExitKind::State;
            if (state && exit.operation == nvr::StateOp::ReleaseRegion) {
                // The arguments are read before anything is written.
                const auto& token = exit.arguments.at(0);
                const auto held = token.kind == nvr::ValueKind::Slot ? std::ranges::find(open, token.index) : open.end();
                if (held == open.end()) return true;
                open.erase(held, open.end());
            }
            const auto lost = [&](std::uint32_t slot, std::uint32_t count) {
                return slot != none &&
                       std::ranges::any_of(open, [&](std::uint32_t held) { return held >= slot && held - slot < count; });
            };
            for (const auto& assignment : exit.assignments) uncertain |= lost(assignment.slot, 1);
            uncertain |= lost(exit.result_slot, result_slot_count(image, exit));
            if (state && exit.operation == nvr::StateOp::EnterRegion) {
                if (exit.result_slot == none) return true;
                open.push_back(exit.result_slot);
            }
            reach(exit.resume, open);
            if (exit.kind == nvr::ExitKind::Host) {
                uncertain |= lost(exit.error_slot, 1);
                reach(exit.error_resume, open);
            }
        }
    }
    return uncertain;
}

} // namespace neura::nvm::tier2

namespace neura::nvm {

std::uint64_t TierCache::region_threshold(std::uint32_t function, std::uint32_t block) const {
    const std::lock_guard lock(mutex_);
    return std::max<std::uint64_t>(options_.region_after, regions_[first_entry_[function] + block].next_attempt);
}

// How region formation sees a block. Takes the lock for a lifted one.
tier2::BlockForm TierCache::block_form(std::uint32_t function, std::uint32_t block) {
    tier2::BlockForm result;
    const auto& decoded = image_.functions[function].blocks[block];
    const auto& graph = image_.graphs[decoded.graph];
    if (graph.nodes.empty()) {
        // As plan_tier decides for a block without neurons.
        if (!graph.outputs.empty()) {
            result.kind = tier2::BlockForm::Kind::Wired;
        } else if (decoded.exits.size() == 1) {
            result.kind = tier2::BlockForm::Kind::Empty;
        }
        return result;
    }
    const std::lock_guard lock(mutex_);
    const auto& lifted = entry(function, block);
    if (lifted.state != Entry::State::Settled) {
        result.pending = true;
    } else if (lifted.lowered) {
        result.kind = tier2::BlockForm::Kind::Lifted;
        result.lifted = lifted.lowered.get();
    }
    return result;
}

TierCache::RegionResolution TierCache::region(std::uint32_t function, std::uint32_t block, std::uint64_t arrivals) {
    const auto index = first_entry_[function] + block;
    if (const auto* fast = fast_regions_[index].load(std::memory_order_acquire); fast != nullptr) {
        const auto* settled_null = reinterpret_cast<const tier2::Region*>(std::uintptr_t{1});
        return {fast == settled_null ? nullptr : fast, true, 0};
    }
    {
        const std::lock_guard lock(mutex_);
        auto& found = regions_[index];
        if (found.state == RegionEntry::State::Settled &&
            (found.refresh_at == 0 || arrivals < found.refresh_at || found.refreshing)) {
            return {found.region.get(), true, found.refresh_at};
        }
        if (found.state == RegionEntry::State::Forming) {
            return {nullptr, false, std::max<std::uint64_t>(arrivals * 2, 2)};
        }
        if (found.state == RegionEntry::State::Settled) {
            // Formed while blocks it would reach were still being lifted:
            // form it again now; the old region stays valid for runs that
            // hold it.
            found.refreshing = true;
        } else {
            if (arrivals < found.next_attempt) return {nullptr, false, found.next_attempt};
            found.state = RegionEntry::State::Forming;
        }
    }
    // Formation reads the settled lowered blocks; it runs outside the lock,
    // taking it for each block it looks at.
    const auto form = [&](std::uint32_t b) { return block_form(function, b); };
    auto formation = tier2::form_region(image_, function, block, form);

    const std::lock_guard lock(mutex_);
    auto& found = regions_[index];
    const auto patience = std::uint64_t{options_.region_after} * options_.region_patience;
    if (found.state == RegionEntry::State::Settled) {
        // A refresh: keep the old region alive, publish the new one, and
        // refresh again later while blocks are still pending.
        found.refreshing = false;
        ++found.refreshes;
        found.refresh_at = formation.pending && found.refreshes < 4 ? arrivals * 4 : 0;
        if (!formation.region) {
            if (found.refresh_at == 0) {
                fast_regions_[index].store(found.region ? found.region.get()
                                                        : reinterpret_cast<const tier2::Region*>(std::uintptr_t{1}),
                                           std::memory_order_release);
            }
            return {found.region.get(), true, found.refresh_at};
        }
        retired_regions_.push_back(std::move(found.region));
        found.region = std::move(formation.region);
        if (found.refresh_at == 0) {
            fast_regions_[index].store(found.region.get(), std::memory_order_release);
        }
        ++statistics_.refreshed;
#ifndef NEURA_WASM_RUNTIME
        if (std::getenv("NEURA_TIER_DUMP")) std::fputs(tier2::describe(*found.region).c_str(), stderr);
#endif
        return {found.region.get(), true, found.refresh_at};
    }
    if (formation.pending && arrivals < patience) {
        // Blocks the region would reach are still being lifted: form it once
        // they are, or once the block has waited long enough.
        found.state = RegionEntry::State::Unknown;
        found.next_attempt = std::max<std::uint64_t>(arrivals * 2, 2);
        return {nullptr, false, found.next_attempt};
    }
    found.state = RegionEntry::State::Settled;
    found.refresh_at = formation.pending ? arrivals * 4 : 0;
    found.region = std::move(formation.region);
    if (found.refresh_at == 0) {
        fast_regions_[index].store(found.region ? found.region.get()
                                                : reinterpret_cast<const tier2::Region*>(std::uintptr_t{1}),
                                   std::memory_order_release);
    }
#ifndef NEURA_WASM_RUNTIME
    if (found.region && std::getenv("NEURA_TIER_DUMP")) std::fputs(tier2::describe(*found.region).c_str(), stderr);
#endif
    if (found.region) {
        ++statistics_.regions;
        statistics_.region_blocks += found.region->blocks.size();
        statistics_.checks_eliminated += found.region->eliminated_checks;
    } else {
        ++statistics_.region_rejections[formation.reason];
    }
    return {found.region.get(), true, found.refresh_at};
}

void TierCache::add_region_events(const RegionCounts& counts, std::span<const RegionEvents> events) {
    if (!options_.record_statistics) return;
    const std::lock_guard lock(mutex_);
    auto& total = statistics_.region_counts;
    total.entries += counts.entries;
    total.leaves += counts.leaves;
    total.refused += counts.refused;
    total.budget += counts.budget;
    total.checks += counts.checks;
    total.selectors += counts.selectors;
    total.references += counts.references;
    total.state_traps += counts.state_traps;
    total.exits += counts.exits;
    total.native += counts.native;
    total.calls += counts.calls;
    total.returns += counts.returns;
    total.helpers += counts.helpers;
    total.traps += counts.traps;
    total.program_steps += counts.program_steps;
    for (const auto& each : events) {
        if (each.steps) statistics_.region_steps[each.block] += each.steps;
        if (each.deopts) statistics_.region_deopts[each.block] += each.deopts;
        if (each.leaves) statistics_.region_leaves[each.block] += each.leaves;
    }
}

TierCache::RegionResolution TierCache::program(std::uint32_t function, std::uint64_t arrivals) {
    return program(function, arrivals, false);
}

#ifndef NEURA_WASM_RUNTIME
std::optional<std::uint64_t> TierCache::can_form_open(std::uint32_t function) {
    const auto& blocks = image_.functions[function].blocks;
    if (blocks.size() > std::min<std::size_t>(max_open_blocks, options_.program_proofs)) return std::nullopt;
    const std::lock_guard lock(mutex_);
    if (programs_[function].state != RegionEntry::State::Unknown || programs_[function].open_tried) return std::nullopt;
    std::uint64_t to_prove = 0;
    for (std::uint32_t b = 0; b < blocks.size(); ++b) {
        const auto nodes = image_.graphs[blocks[b].graph].nodes.size();
        if (nodes == 0 || entry(function, b).state == Entry::State::Settled) continue;
        if (!hinted(function, b)) return std::nullopt;
        to_prove += nodes;
    }
    return to_prove;
}

const tier2::Region* TierCache::form_open(std::uint32_t function) {
    return can_form_open(function) ? program(function, 0, true).region : nullptr;
}

TierCache::WaitingCallers TierCache::waiting_callers(std::uint32_t function) const {
    WaitingCallers callers;
    for (const auto& code : native_owned_) {
        const auto& pending = code->pending_callees;
        const bool waits = std::any_of(pending.begin(), pending.end(), [&](const auto& call) {
            return call.first == function || call.second == function;
        });
        if (waits && !code->rebuild_attempted && nothing_to_wait_for(pending, code->ir.function)) {
            callers.emplace_back(code->ir.region, code->ir.variant);
        }
    }
    return callers;
}
#endif

TierCache::RegionResolution TierCache::program(std::uint32_t function, std::uint64_t arrivals, bool open) {
    if (const auto* fast = fast_programs_[function].load(std::memory_order_acquire); fast != nullptr) {
        return {fast == no_program() ? nullptr : fast, true, 0};
    }
    // With deferred proofs a program is checked again at arrivals that grow
    // by an eighth, and formed again only when an idle proof has settled one
    // of the function's blocks since it was formed.
    const auto next_check = [](std::uint64_t at) { return at + std::max<std::uint64_t>(at / 8, 16); };
    std::uint64_t settled_before = 0;
    {
        const std::lock_guard lock(mutex_);
        auto& found = programs_[function];
        if (found.state == RegionEntry::State::Settled &&
            (found.refresh_at == 0 || arrivals < found.refresh_at || found.refreshing)) {
            return {found.region.get(), true, found.refresh_at};
        }
        settled_before = settled_proofs_[function];
        if (found.state == RegionEntry::State::Settled && options_.defer_proofs &&
            settled_before == found.formed_after) {
            found.refresh_at = next_check(arrivals);
            return {found.region.get(), true, found.refresh_at};
        }
        if (found.state == RegionEntry::State::Forming) return {nullptr, false, std::max<std::uint64_t>(arrivals * 2, 2)};
        if (found.state == RegionEntry::State::Settled) {
            // Formed while blocks it would run were still being lifted: form
            // it again now; the old program stays valid for the frames that
            // return into it.
            found.refreshing = true;
        } else {
            if (open) {
                if (found.open_tried) return {nullptr, false, found.next_attempt};
                found.open_tried = true;
            } else if (arrivals < found.next_attempt) {
                return {nullptr, false, found.next_attempt};
            }
            found.state = RegionEntry::State::Forming;
        }
    }
    // Prove the hinted blocks that were never tried, at most program_proofs
    // of them, in block order, as tier 1 would once they had run
    // hint_after times: which blocks run lifted, and when, is all this
    // changes.
    const auto& blocks = image_.functions[function].blocks;
    std::uint32_t proofs = 0;
    for (std::uint32_t b = 0; b < blocks.size() && proofs < options_.program_proofs; ++b) {
        if (image_.graphs[blocks[b].graph].nodes.empty() || !hinted(function, b)) continue;
        {
            const std::lock_guard lock(mutex_);
            const auto& lifted = entry(function, b);
            if (lifted.state != Entry::State::Unknown || lifted.attempted || lifted.next_attempt != 0) continue;
        }
        ++proofs;
        resolve(function, b, options_.hint_after);
    }
#ifndef NEURA_WASM_RUNTIME
    // With helpers those proofs, and the ones of blocks that became due, may
    // still be under way: the program is formed from what they settle, as it
    // is when each block is proved where it becomes due.
    await_proofs(function);
#endif
    const auto form = [&](std::uint32_t b) { return block_form(function, b); };
    auto formation = tier2::form_program(image_, function, form, options_.checkable, channels_wait());

    std::unique_lock lock(mutex_);
    auto& found = programs_[function];
    const auto patience = std::uint64_t{options_.region_after} * options_.region_patience;
    if (found.state == RegionEntry::State::Settled) {
        // A refresh: publish the new program, keep the old one alive, and
        // refresh again later while blocks are still pending.
        found.refreshing = false;
        ++found.refreshes;
        found.formed_after = settled_before;
        found.refresh_at = !formation.pending           ? 0
                           : options_.defer_proofs     ? next_check(arrivals)
                           : found.refreshes < 4       ? arrivals * 4
                                                       : 0;
        if (!formation.region) {
            if (found.refresh_at == 0) {
                fast_programs_[function].store(found.region ? found.region.get() : no_program(),
                                               std::memory_order_release);
            }
            return {found.region.get(), true, found.refresh_at};
        }
        auto region = std::const_pointer_cast<tier2::Region>(formation.region);
        region->program_id = next_program_id_++;
#ifndef NEURA_WASM_RUNTIME
        make_dispatch_records(*region);
#endif
        retired_regions_.push_back(std::move(found.region));
        found.region = std::move(region);
        if (found.refresh_at == 0) {
            fast_programs_[function].store(found.region.get(), std::memory_order_release);
        }
        ++statistics_.refreshed;
#ifndef NEURA_WASM_RUNTIME
        if (std::getenv("NEURA_TIER_DUMP")) std::fputs(tier2::describe(*found.region).c_str(), stderr);
#endif
        return {found.region.get(), true, found.refresh_at};
    }
    if (open && (formation.pending || !formation.region)) {
        // Not whole: the function gets its program by running, as without
        // this attempt. What was proved for it stays.
        found.state = RegionEntry::State::Unknown;
        return {nullptr, false, found.next_attempt};
    }
    if (!formation.region && formation.pending && arrivals < patience) {
        found.state = RegionEntry::State::Unknown;
        found.next_attempt = std::max<std::uint64_t>(arrivals * 2, 2);
        return {nullptr, false, found.next_attempt};
    }
    found.state = RegionEntry::State::Settled;
    found.open = open;
    const auto settled = [&](RegionResolution result) {
#ifndef NEURA_WASM_RUNTIME
        if (!open && native_enabled() && options_.native_inlining) {
            // Initial settlement is a cold path. Consult the recorded
            // dependencies here, with no poll on interpreted or native calls.
            const auto callers = waiting_callers(function);
            lock.unlock();
            for (const auto& [caller, variant] : callers) compile_native(*caller, variant);
        }
#endif
        return result;
    };
    if (!formation.region) {
        fast_programs_[function].store(no_program(), std::memory_order_release);
        ++statistics_.program_rejections[formation.reason];
        return settled({nullptr, true, 0});
    }
    found.formed_after = settled_before;
    found.refresh_at = !formation.pending ? 0 : options_.defer_proofs ? next_check(arrivals) : arrivals * 4;
    // The cache numbers its programs; a run keeps one register image per
    // number (tier2_steps.inc).
    auto region = std::const_pointer_cast<tier2::Region>(formation.region);
    region->program_id = next_program_id_++;
#ifndef NEURA_WASM_RUNTIME
    make_dispatch_records(*region);
#endif
    found.region = std::move(region);
    if (found.refresh_at == 0) {
        fast_programs_[function].store(found.region.get(), std::memory_order_release);
    }
    ++statistics_.programs;
    statistics_.program_blocks += found.region->blocks.size();
    statistics_.program_stubs += found.region->stubs;
    statistics_.program_entries += found.region->entries.size();
    statistics_.checks_eliminated += found.region->eliminated_checks;
#ifndef NEURA_WASM_RUNTIME
    if (std::getenv("NEURA_TIER_DUMP")) std::fputs(tier2::describe(*found.region).c_str(), stderr);
#endif
    return settled({found.region.get(), true, found.refresh_at});
}

#ifndef NEURA_WASM_RUNTIME
const jit::Program* TierCache::native(const tier2::Region& region) {
    const std::lock_guard lock(mutex_);
    const auto [it, inserted] = native_.try_emplace(&region);
    if (!inserted) return it->second.get();
    // Compiled once, synchronously, by the first run that enters the region
    // with native code enabled; every other run waits for the lock and
    // shares the result.
    auto compiled = jit::compile(region, code_room_);
    if (compiled.program) {
        ++statistics_.jit_compiled;
        statistics_.jit_bytes += compiled.program->size();
        it->second = std::move(compiled.program);
    } else {
        ++statistics_.jit_failures[compiled.failure];
    }
    return it->second.get();
}

TierCache::LoopRecord& TierCache::loop_record(const tier2::Region& region) {
    const std::lock_guard lock(mutex_);
    return loop_programs_[&region];
}

void TierCache::build_loop_program(const tier2::Region& region, LoopRecord& record) {
    if (record.claimed.exchange(true, std::memory_order_acq_rel)) return;
    // Built outside the lock: the other workers go on in the region's code.
    std::string reason;
    std::unique_ptr<tier3::LoopProgram> built;
    try {
        built = tier3::build_loop_program(
            image_, region, [&](std::uint32_t b) { return block_form(region.function, b); }, tier3::verify_enabled(), reason);
    } catch (const std::exception& error) {
        // As for a native program: the loop keeps its region.
        reason = error.what();
    }
    {
        const std::lock_guard lock(mutex_);
        if (built) {
            ++statistics_.loop_programs;
            statistics_.loop_program_bytes += built->bytes();
        } else {
            ++statistics_.loop_program_refusals[reason];
        }
    }
    record.owned = std::move(built);
    record.program.store(record.owned.get(), std::memory_order_release);
    record.settled.store(true, std::memory_order_release);
}

void TierCache::note_loop_program_blocks(std::uint64_t blocks) {
    if (!options_.record_statistics || blocks == 0) return;
    const std::lock_guard lock(mutex_);
    statistics_.loop_program_blocks += blocks;
}

void TierCache::note_jit(jit::Mode mode, const jit::Availability& availability) {
    if (jit_noted_.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(mutex_);
    statistics_.jit_mode = jit::mode_name(mode);
    if (!availability.enabled) statistics_.jit_off = availability.reason;
    jit_noted_.store(true, std::memory_order_release);
}
#endif

} // namespace neura::nvm
