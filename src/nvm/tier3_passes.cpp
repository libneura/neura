#include "tier3_passes.hpp"
#include "environment.hpp"

#include "lift/evaluate.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <stdexcept>

namespace neura::nvm::tier3 {
namespace detail {

// --- The graph --------------------------------------------------------------------------------

Cfg::Cfg(const Function& f) {
    const auto n = static_cast<std::uint32_t>(f.blocks.size());
    root = n;
    std::vector<std::uint8_t> seen(n + 1, 0);
    std::vector<std::uint32_t> order;
    std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root, 0}};
    seen[root] = 1;
    // The root's successors are the entries' blocks.
    std::vector<std::uint32_t> roots;
    std::vector<std::uint8_t> entered(n, 0);
    for (const auto& entry : f.entries) {
        roots.push_back(entry.ir_block);
        entered[entry.ir_block] = 1;
    }
    order.reserve(n + 1);
    while (!stack.empty()) {
        auto& [b, next] = stack.back();
        const auto& succs = b == root ? roots : f.blocks[b].succs;
        if (next == succs.size()) {
            order.push_back(b);
            stack.pop_back();
            continue;
        }
        const auto s = succs[next++];
        if (!seen[s]) {
            seen[s] = 1;
            stack.emplace_back(s, 0);
        }
    }
    std::reverse(order.begin(), order.end());
    number.assign(n + 1, none);
    for (std::uint32_t i = 0; i < order.size(); ++i) number[order[i]] = i;
    for (const auto b : order) {
        if (b != root) rpo.push_back(b);
    }
    idom.assign(n + 1, none);
    idom[root] = root;
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto b : order) {
            if (b == root) continue;
            std::uint32_t chosen = none;
            const auto join = [&](std::uint32_t p) {
                if (number[p] == none || idom[p] == none) return;
                if (chosen == none) {
                    chosen = p;
                    return;
                }
                auto x = p;
                auto y = chosen;
                while (x != y) {
                    while (number[x] > number[y]) x = idom[x];
                    while (number[y] > number[x]) y = idom[y];
                }
                chosen = x;
            };
            for (const auto p : f.blocks[b].preds) join(p);
            if (entered[b]) join(root);
            if (chosen != idom[b]) {
                idom[b] = chosen;
                changed = true;
            }
        }
    }
    children.assign(n + 1, {});
    for (const auto b : rpo) children[idom[b]].push_back(b);
}

bool Cfg::dominates(std::uint32_t a, std::uint32_t b) const {
    if (!reachable(a) || !reachable(b)) return false;
    while (b != a && b != root) b = idom[b];
    return b == a;
}

Places::Places(const Function& f) : block(f.insts.size(), none), position(f.insts.size(), 0) {
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        for (std::uint32_t i = 0; i < f.blocks[b].insts.size(); ++i) {
            block[f.blocks[b].insts[i]] = b;
            position[f.blocks[b].insts[i]] = i;
        }
    }
}

bool is_heap_check(Op op) {
    switch (op) {
    case Op::CheckNotNil:
    case Op::Lookup:
    case Op::CheckKind:
    case Op::CheckInit:
    case Op::CheckIndex:
    case Op::CheckGlobalInit: return true;
    default: return false;
    }
}

bool is_heap_read(Op op) {
    switch (op) {
    case Op::TestKind:
    case Op::LoadTag:
    case Op::LoadField:
    case Op::LoadLength:
    case Op::LoadData:
    case Op::LoadStorage:
    case Op::LoadElement:
    case Op::LoadVersion:
    case Op::LoadGlobal:
    case Op::TextEqual: return true;
    default: return false;
    }
}

bool is_effect(const Inst& in) {
    switch (in.op) {
    case Op::StoreField:
    case Op::StoreElement:
    case Op::StoreGlobal:
    case Op::Widen:
    case Op::AllocObject:
    case Op::Append:
    case Op::TextRun:
    case Op::FrameEnter:
    case Op::FrameLeave:
    case Op::FastOp: return true;
    case Op::StateCall: return (in.flags & CheckReference) == 0;
    case Op::WriteBack:
    case Op::Helper:
    case Op::Call:
    case Op::Return:
    case Op::Leave:
    case Op::Deopt: return true;
    default: return false;
    }
}

// --- Replacement ---------------------------------------------------------------------------------

Replacements::Replacements(std::size_t size) : to_(size) {
    for (std::size_t i = 0; i < size; ++i) to_[i] = static_cast<std::uint32_t>(i);
}

void Replacements::grow(std::size_t size) {
    for (auto i = to_.size(); i < size; ++i) to_.push_back(static_cast<std::uint32_t>(i));
}

std::uint32_t Replacements::find(std::uint32_t v) {
    while (to_[v] != v) {
        to_[v] = to_[to_[v]];
        v = to_[v];
    }
    return v;
}

void Replacements::apply(Function& f) {
    for (std::uint32_t id = 0; id < to_.size(); ++id) {
        if (to_[id] != id) any_ = true;
    }
    if (!any_) return;
    for (auto& in : f.insts) {
        for (auto& operand : in.operands) {
            if (operand != none) operand = find(operand);
        }
        for (std::uint32_t i = 0; i < in.count; ++i) {
            if (in.op == Op::Gather && (i % 2) != 0) continue;
            if (in.op != Op::Gather && in.op != Op::Phi && in.op != Op::StateCall && in.op != Op::Helper &&
                in.op != Op::Call && in.op != Op::Select && in.op != Op::AllocObject && in.op != Op::Append &&
                in.op != Op::FastOp && in.op != Op::TextRun && in.op != Op::PureKernel && in.op != Op::Return) {
                continue;
            }
            auto& extra = f.extras[in.extra + i];
            if (extra != none) extra = find(extra);
        }
        if (in.guard != none) in.guard = find(in.guard);
    }
    for (auto& state : f.states) {
        if (state.blocks != none) state.blocks = find(state.blocks);
        if (state.kernel_steps != none) state.kernel_steps = find(state.kernel_steps);
        for (auto& slot : state.slots) {
            if (slot.kind != StateSlot::Kind::Value) continue;
            const auto v = find(static_cast<std::uint32_t>(slot.value));
            const auto& in = f.insts[v];
            if (in.op == Op::Const) slot = {StateSlot::Kind::Const, in.imm};
            else slot.value = v;
        }
        for (auto& flag : state.flags) {
            if (flag.kind != StateFlag::Kind::Value) continue;
            const auto v = find(flag.value);
            const auto& in = f.insts[v];
            if (in.op == Op::Const && (in.imm & 1U) != 0) flag = {StateFlag::Kind::One, 0};
            else flag.value = v;
        }
    }
}

// --- Editing the graph -----------------------------------------------------------------------------

namespace {

// Drops operand `index` of the phi `id`.
void drop_phi_operand(Function& f, std::uint32_t id, std::size_t index) {
    auto& phi = f.insts[id];
    const auto old = phi.extra;
    phi.extra = static_cast<std::uint32_t>(f.extras.size());
    for (std::uint32_t i = 0; i < phi.count; ++i) {
        if (i != index) f.extras.push_back(f.extras[old + i]);
    }
    --phi.count;
}

} // namespace

void remove_edge_target(Function& f, std::uint32_t from, std::uint32_t to) {
    auto& target = f.blocks[to];
    const auto found = std::find(target.preds.begin(), target.preds.end(), from);
    if (found == target.preds.end()) throw std::logic_error("tier 3: an edge to remove is missing");
    const auto index = static_cast<std::size_t>(found - target.preds.begin());
    target.preds.erase(found);
    for (const auto id : target.insts) {
        if (f.insts[id].op != Op::Phi) break;
        drop_phi_operand(f, id, index);
    }
}

bool remove_unreachable(Function& f) {
    const auto n = f.blocks.size();
    std::vector<std::uint8_t> reached(n, 0);
    std::vector<std::uint32_t> work;
    for (const auto& entry : f.entries) {
        if (!reached[entry.ir_block]) {
            reached[entry.ir_block] = 1;
            work.push_back(entry.ir_block);
        }
    }
    while (!work.empty()) {
        const auto b = work.back();
        work.pop_back();
        for (const auto s : f.blocks[b].succs) {
            if (!reached[s]) {
                reached[s] = 1;
                work.push_back(s);
            }
        }
    }
    if (std::all_of(reached.begin(), reached.end(), [](std::uint8_t r) { return r != 0; })) return false;
    for (std::uint32_t d = 0; d < n; ++d) {
        if (reached[d]) continue;
        for (const auto s : f.blocks[d].succs) {
            if (reached[s]) remove_edge_target(f, d, s);
        }
    }
    std::vector<std::uint32_t> renumber(n, none);
    std::vector<Block> blocks;
    for (std::uint32_t b = 0; b < n; ++b) {
        if (!reached[b]) continue;
        renumber[b] = static_cast<std::uint32_t>(blocks.size());
        blocks.push_back(std::move(f.blocks[b]));
    }
    for (auto& block : blocks) {
        for (auto& p : block.preds) p = renumber[p];
        for (auto& s : block.succs) s = renumber[s];
    }
    for (auto& entry : f.entries) entry.ir_block = renumber[entry.ir_block];
    f.blocks = std::move(blocks);
    return true;
}

void compact(Function& f) {
    const auto n = f.insts.size();
    std::vector<std::uint32_t> renumber(n, none);
    // Mark directly in the numbering tables. Preserve id order when
    // assigning the new numbers, including for shared caller states.
    std::size_t live = 0;
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            if (renumber[id] == none) ++live;
            renumber[id] = 0;
        }
    }
    std::vector<Inst> insts;
    insts.reserve(live);
    std::vector<std::uint32_t> state_number(f.states.size(), none);
    std::size_t used = 0, extra_count = 0;
    for (std::uint32_t id = 0; id < n; ++id) {
        if (renumber[id] == none) continue;
        renumber[id] = static_cast<std::uint32_t>(insts.size());
        insts.push_back(std::move(f.insts[id]));
        const auto& in = insts.back();
        extra_count += in.count;
        for (auto s = in.state; s != none && state_number[s] == none; s = f.states[s].caller) {
            state_number[s] = 0;
            ++used;
        }
    }
    std::vector<FrameState> states;
    states.reserve(used);
    for (std::uint32_t s = 0; s < f.states.size(); ++s) {
        if (state_number[s] == none) continue;
        state_number[s] = static_cast<std::uint32_t>(states.size());
        states.push_back(std::move(f.states[s]));
    }
    const auto map = [&](std::uint32_t v) { return v == none ? none : renumber[v]; };
    std::vector<std::uint32_t> extras;
    extras.reserve(extra_count);
    for (auto& in : insts) {
        for (auto& operand : in.operands) operand = map(operand);
        if (in.state != none) in.state = state_number[in.state];
        in.guard = map(in.guard);
        if (in.count != 0) {
            const auto old = in.extra;
            in.extra = static_cast<std::uint32_t>(extras.size());
            for (std::uint32_t i = 0; i < in.count; ++i) {
                auto v = f.extras[old + i];
                if (in.op != Op::Gather || (i % 2) == 0) v = map(v);
                extras.push_back(v);
            }
        } else {
            in.extra = 0;
        }
    }
    for (auto& state : states) {
        state.blocks = map(state.blocks);
        state.kernel_steps = map(state.kernel_steps);
        for (auto& slot : state.slots) {
            if (slot.kind == StateSlot::Kind::Value) slot.value = map(static_cast<std::uint32_t>(slot.value));
        }
        for (auto& flag : state.flags) {
            if (flag.kind == StateFlag::Kind::Value) flag.value = map(flag.value);
        }
        if (state.caller != none) state.caller = state_number[state.caller];
    }
    for (auto& block : f.blocks) {
        for (auto& id : block.insts) id = renumber[id];
    }
    if (!f.frame_canon.empty()) {
        std::vector<std::uint8_t> canon(insts.size(), 0);
        for (std::uint32_t id = 0; id < n && id < f.frame_canon.size(); ++id) {
            if (renumber[id] != none) canon[renumber[id]] = f.frame_canon[id];
        }
        f.frame_canon = std::move(canon);
    }
    f.insts = std::move(insts);
    f.states = std::move(states);
    f.extras = std::move(extras);
}

bool budgets_fit(const Function& f) {
    if (!task_variant(f.variant)) return true;
    const auto fits = [](std::uint64_t p) { return packed::steps(p) <= packed::run_steps && packed::polls(p) <= packed::run_polls; };
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            if (in.op == Op::Budget && !fits(in.imm)) return false;
            if ((in.op == Op::TextKernel || in.op == Op::PureKernel || in.op == Op::TextRun) && !fits(in.aux)) return false;
        }
    }
    return true;
}

void drop_call_cells(Function& f) {
    for (auto& block : f.blocks) {
        std::erase_if(block.insts, [&](std::uint32_t id) {
            return f.insts[id].op == Op::FrameEnter && (f.insts[id].flags & Charged) == 0;
        });
    }
}

void compute_budgets(Function& f) {
    const bool tasks = task_variant(f.variant);
    const auto n = f.blocks.size();
    std::vector<std::uint64_t> weight(n, 0);
    std::vector<std::uint8_t> starts(n, 0);
    for (std::uint32_t b = 0; b < n; ++b) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.op == Op::CounterAdd) weight[b] += in.imm;
            if (in.op == Op::Return) weight[b] += 1;
        }
        for (const auto id : f.blocks[b].insts) {
            if (f.insts[id].op == Op::Phi) continue;
            // A BudgetHeld ends the run that reaches it as a Budget does:
            // the loop's LoopBound has accounted for the run it starts.
            starts[b] = f.insts[id].op == Op::Budget || f.insts[id].op == Op::BudgetHeld;
            break;
        }
    }
    std::vector<std::uint64_t> longest(n, 0);
    std::vector<std::uint8_t> state(n, 0);
    for (std::uint32_t root = 0; root < n; ++root) {
        if (state[root] != 0) continue;
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root, 0}};
        state[root] = 1;
        while (!stack.empty()) {
            auto& [b, next] = stack.back();
            const auto& succs = f.blocks[b].succs;
            if (next == succs.size()) {
                std::uint64_t best = 0;
                for (const auto s : succs) {
                    if (!starts[s]) best = tasks ? packed::larger(best, longest[s]) : std::max(best, longest[s]);
                }
                longest[b] = tasks ? packed::run(weight[b], best) : weight[b] + best;
                state[b] = 2;
                stack.pop_back();
                continue;
            }
            const auto s = succs[next++];
            if (starts[s]) continue;
            if (state[s] == 1) throw std::logic_error("tier 3: a loop without a checkpoint");
            if (state[s] == 0) {
                state[s] = 1;
                stack.emplace_back(s, 0);
            }
        }
    }
    for (std::uint32_t b = 0; b < n; ++b) {
        for (const auto id : f.blocks[b].insts) {
            if (f.insts[id].op == Op::Budget || f.insts[id].op == Op::BudgetHeld) f.insts[id].imm = longest[b];
            else if (f.insts[id].op == Op::TextKernel || f.insts[id].op == Op::PureKernel || f.insts[id].op == Op::TextRun) {
                f.insts[id].aux = static_cast<std::uint32_t>(longest[b]);
            }
        }
    }
    // A LoopBound (tier3_chunk.cpp): the P of its block's Budget, and the
    // power of two that the run of one turn of its loop fits in.
    for (std::uint32_t b = 0; b < n; ++b) {
        for (const auto id : f.blocks[b].insts) {
            if (f.insts[id].op != Op::LoopBound) continue;
            // X, from the head, whose first successor is HT.
            const auto head = f.blocks[b].preds.at(0);
            const auto held = f.blocks[f.blocks[head].succs.at(0)].insts.at(0);
            f.insts[id].imm = longest[b];
            f.insts[id].aux = chunk_shift(f.insts[held].imm);
        }
    }
}

// --- Constant folding and copy propagation ---------------------------------------------------------

namespace {

bool is_const(const Function& f, std::uint32_t v) { return v != none && f.insts[v].op == Op::Const; }

std::uint64_t mask_bits(unsigned width) { return lift::mask_of(width); }

} // namespace

void make_constant(Inst& in, std::uint64_t bits) {
    in.op = Op::Const;
    in.operands[0] = in.operands[1] = in.operands[2] = none;
    in.count = 0;
    in.extra = 0;
    in.imm = bits;
    in.lifted = {};
    in.state = none;
    in.guard = none;
    in.flags = 0;
    in.aux = none;
}

namespace {

// Integer operations whose result and failure do not depend on the order of
// their operands. (A float's NaN payload may.)
bool commutes(lift::Opcode op) {
    using lift::Opcode;
    switch (op) {
    case Opcode::Add:
    case Opcode::AddWrapping:
    case Opcode::Multiply:
    case Opcode::Equal:
    case Opcode::NotEqual:
    case Opcode::And:
    case Opcode::Or:
    case Opcode::BitAnd:
    case Opcode::BitOr:
    case Opcode::BitXor: return true;
    default: return false;
    }
}

// Exchanges the operands of a Lift for which the order makes no difference;
// false when it does. Every exchange of a Lift's operands goes through here:
// its result, check, frame state and origin belong to the operation as a
// whole, but a NotEqual that names a guard also says which operand holds the
// loop's variable (Inst::guard), and that moves with it.
bool commute(Inst& in) {
    if (in.op != Op::Lift || in.operands[1] == none || !commutes(in.lifted.op)) return false;
    std::swap(in.operands[0], in.operands[1]);
    if (in.lifted.op == lift::Opcode::NotEqual && in.guard != none) in.imm ^= 1U;
    return true;
}

// Only integer operations whose result is fixed and which cannot
// fail for equal operands. Division can still see zero. A comparison
// carrying an induction guard must keep the operand that names it.
bool fold_same_operands(Inst& in) {
    if (in.op != Op::Lift || in.operands[0] == none || in.operands[0] != in.operands[1] ||
        in.guard != none) return false;
    using lift::Opcode;
    switch (in.lifted.op) {
    case Opcode::Equal:
    case Opcode::LessEqual:
    case Opcode::GreaterEqual: make_constant(in, 1); break;
    case Opcode::Subtract:
    case Opcode::SubtractWrapping:
    case Opcode::BitXor:
    case Opcode::NotEqual:
    case Opcode::Less:
    case Opcode::Greater: make_constant(in, 0); break;
    default: return false;
    }
    return true;
}

// Folds the instructions whose operands are constants, in place. A Lift whose
// evaluation fails stays.
bool fold_values(Function& f, const Cfg& cfg, Counts& counts) {
    bool changed = false;
    const bool float_default = lift::float_environment_is_default();
    for (const auto b : cfg.rpo) {
        for (const auto id : f.blocks[b].insts) {
            auto& in = f.insts[id];
            switch (in.op) {
            case Op::Lift: {
                if (fold_same_operands(in)) {
                    ++counts["fold.same"];
                    changed = true;
                    break;
                }
                const auto arity_a = in.operands[0];
                const auto arity_b = in.operands[1];
                if (arity_a != none && arity_b != none && is_const(f, arity_a) && !is_const(f, arity_b) && commute(in)) {
                    // The code generator takes the second operand as an
                    // immediate, and value numbering sees one order.
                    ++counts["fold.commute"];
                    changed = true;
                    break;
                }
                if ((arity_a != none && !is_const(f, arity_a)) || (arity_b != none && !is_const(f, arity_b))) break;
                if (lift::float_opcode(in.lifted.op) && !float_default) break;
                bool failed = false;
                const auto a = arity_a == none ? 0 : f.insts[arity_a].imm;
                const auto c = arity_b == none ? 0 : f.insts[arity_b].imm;
                const auto result = lift::evaluate(in.lifted, a, c, failed);
                if (failed) break;
                make_constant(in, result);
                ++counts["fold.lift"];
                changed = true;
                break;
            }
            case Op::Mask:
                if (!is_const(f, in.operands[0])) break;
                make_constant(in, f.insts[in.operands[0]].imm & mask_bits(static_cast<unsigned>(in.imm)));
                ++counts["fold.mask"];
                changed = true;
                break;
            case Op::Gather: {
                bool all = true;
                for (std::uint32_t i = 0; i < in.count; i += 2) all = all && is_const(f, f.extras[in.extra + i]);
                if (!all) break;
                std::uint64_t result = 0;
                for (std::uint32_t i = 0; i < in.imm; ++i) {
                    const auto source = f.insts[f.extras[in.extra + 2 * i]].imm;
                    result |= ((source >> f.extras[in.extra + 2 * i + 1]) & 1U) << i;
                }
                make_constant(in, result);
                ++counts["fold.gather"];
                changed = true;
                break;
            }
            default: break;
            }
        }
    }
    return changed;
}

// C + k1 + k2 becomes C + (k1 + k2) when the first sum has no other reader.
bool merge_counter_adds(Function& f, Counts& counts) {
    std::vector<std::uint32_t> uses(f.insts.size(), 0);
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            for_each_operand(f, in, [&](std::uint32_t v) { ++uses[v]; });
            if (in.state != none) for_each_state_value(f, in.state, [&](std::uint32_t v) { ++uses[v]; });
        }
    }
    // A state is shared by several ops; a value it names is read once per
    // reader, which only ever over-counts and so only keeps more sums.
    bool changed = false;
    std::vector<std::uint8_t> removed(f.insts.size(), 0);
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            auto& in = f.insts[id];
            if (removed[id] || in.op != Op::CounterAdd) continue;
            const auto inner = in.operands[0];
            if (inner == none || removed[inner] || f.insts[inner].op != Op::CounterAdd || uses[inner] != 1) continue;
            const auto& first = f.insts[inner];
            in.operands[0] = first.operands[0];
            in.imm += first.imm;
            removed[inner] = 1;
            uses[inner] = 0;
            ++counts["fold.counter"];
            changed = true;
        }
    }
    if (!changed) return false;
    for (auto& block : f.blocks) {
        std::vector<std::uint32_t> kept;
        for (const auto id : block.insts) {
            if (!removed[id]) kept.push_back(id);
        }
        block.insts = std::move(kept);
    }
    return true;
}

// An integer op with a constant that gives its first operand back, x + 0 or
// x * 1, is that operand: none of these can fail. Inlining makes them, of an
// offset or a scale the caller leaves at its default. The constant is the
// second operand (fold_values). A float op is none of them: it also makes a
// NaN canonical, and -0 + 0 is 0.
bool copy_identities(Function& f, Counts& counts) {
    using lift::Opcode;
    Replacements repl(f.insts.size());
    std::uint64_t copies = 0;
    for (auto& block : f.blocks) {
        const auto copied = copies;
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            if (in.op != Op::Lift || in.operands[0] == none || !is_const(f, in.operands[1])) continue;
            const auto width = in.lifted.width;
            const auto ones = lift::mask_of(width);
            const auto constant = f.insts[in.operands[1]].imm & ones;
            bool same = false;
            switch (in.lifted.op) {
            case Opcode::Add:
            case Opcode::AddWrapping:
            case Opcode::Subtract:
            case Opcode::SubtractWrapping:
            case Opcode::BitOr:
            case Opcode::BitXor: same = constant == 0; break;
            // A count can be wider than what it shifts, and fails when it is too large.
            case Opcode::ShiftLeft:
            case Opcode::ShiftRight: same = f.insts[in.operands[1]].imm == 0; break;
            // 1 of width 1 is -1 when signed.
            case Opcode::Multiply:
            case Opcode::Divide: same = constant == 1 && width > 1; break;
            case Opcode::BitAnd: same = constant == ones; break;
            default: break;
            }
            const auto& type = f.insts[in.operands[0]].type;
            if (!same || type.type != in.type.type || type.width != in.type.width || type.width != width) continue;
            repl.set(id, in.operands[0]);
            ++copies;
        }
        if (copies != copied) std::erase_if(block.insts, [&](std::uint32_t id) { return repl.find(id) != id; });
    }
    if (copies == 0) return false;
    counts["copy.identity"] += copies;
    repl.apply(f);
    return true;
}

// (x % 2^k) == 0 and (x % 2^k) != 0 read only the low k bits of x: the
// remainder of a signed or an unsigned x by 2^k is zero exactly when those
// bits are (docs/lang/Numbers.md: the remainder has the dividend's sign and
// x = q * 2^k + r). A remainder that only such tests read, and no frame
// state names, becomes the mask of those bits; a constant 2^k never fails
// its zero check, so no check goes with it.
bool reduce_remainder_tests(Function& f, Counts& counts) {
    using lift::Opcode;
    const auto zero_test = [&](const Inst& in) {
        return in.op == Op::Lift && (in.lifted.op == Opcode::Equal || in.lifted.op == Opcode::NotEqual) &&
               in.lifted.format == lift::FloatType::None;
    };
    const auto zero = [&](std::uint32_t v) { return is_const(f, v) && f.insts[v].imm == 0; };
    std::vector<std::uint32_t> reads(f.insts.size(), 0), tests(f.insts.size(), 0);
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            for_each_operand(f, in, [&](std::uint32_t v) { ++reads[v]; });
            if (!zero_test(in) || in.operands[0] == none || in.operands[1] == none) continue;
            if (zero(in.operands[1])) ++tests[in.operands[0]];
            else if (zero(in.operands[0])) ++tests[in.operands[1]];
        }
    }
    // Every state counts, whoever names it: over-counting keeps a remainder.
    for (std::uint32_t s = 0; s < f.states.size(); ++s) {
        for (const auto& slot : f.states[s].slots) {
            if (slot.kind == StateSlot::Kind::Value) ++reads[static_cast<std::uint32_t>(slot.value)];
        }
        for (const auto& flag : f.states[s].flags) {
            if (flag.kind == StateFlag::Kind::Value) ++reads[flag.value];
        }
    }
    bool changed = false;
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            auto& in = f.insts[id];
            if (in.op != Op::Lift || in.lifted.op != Opcode::Remainder || in.lifted.format != lift::FloatType::None ||
                reads[id] == 0 || reads[id] != tests[id] || in.operands[0] == none || !is_const(f, in.operands[1])) {
                continue;
            }
            const unsigned w = in.lifted.width;
            if (w == 0 || w > 64) continue;
            const auto bits = f.insts[in.operands[1]].imm & lift::mask_of(w);
            // 2^k with 1 <= k, and below the sign bit of a signed divisor.
            if (bits < 2 || (bits & (bits - 1)) != 0) continue;
            if (in.lifted.is_signed && bits == (std::uint64_t{1} << (w - 1))) continue;
            unsigned k = 0;
            while ((std::uint64_t{1} << k) != bits) ++k;
            Inst mask;
            mask.op = Op::Mask;
            mask.operands[0] = in.operands[0];
            mask.imm = k;
            mask.type = {Type::Int, static_cast<std::uint8_t>(k)};
            in = mask;
            ++counts["fold.remainder-test"];
            changed = true;
        }
    }
    return changed;
}

// The circuits test a sign by its lane: `x >= 0` is a switch on the top bit of
// x, where `x < 0` is a branch on a comparison. Both forms become the second
// one, which the passes that follow know: a lane alone that is the top bit of
// an integer is `x < 0`, signed, and a switch on one bit a branch on it.
bool name_sign_tests(Function& f, Counts& counts) {
    bool changed = false;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        auto& insts = f.blocks[b].insts;
        for (std::size_t at = 0; at < insts.size(); ++at) {
            const auto id = insts[at];
            if (f.insts[id].op != Op::Gather || f.insts[id].imm != 1) continue;
            const auto x = f.extras[f.insts[id].extra];
            const auto bit = f.extras[f.insts[id].extra + 1];
            const auto type = f.insts[x].type;
            if (type.type != Type::Int || type.width < 8 || bit + 1 != type.width) continue;
            auto zero = f.insts[id];
            zero.type = type;
            make_constant(zero, 0);
            const auto constant = static_cast<std::uint32_t>(f.insts.size());
            f.insts.push_back(std::move(zero));
            insts.insert(insts.begin() + static_cast<std::ptrdiff_t>(at), constant);
            ++at;
            auto& in = f.insts[id];
            in.op = Op::Lift;
            in.lifted = {};
            in.lifted.op = lift::Opcode::Less;
            in.lifted.width = type.width;
            in.lifted.is_signed = true;
            in.operands[0] = x;
            in.operands[1] = constant;
            in.imm = 0;
            in.extra = in.count = 0;
            ++counts["fold.sign-test"];
            changed = true;
        }
        if (insts.empty()) continue;
        auto& last = f.insts[insts.back()];
        auto& succs = f.blocks[b].succs;
        if (last.op != Op::Switch || succs.size() != 2) continue;
        const auto type = f.insts[last.operands[0]].type;
        if (type.type != Type::Int || type.width != 1) continue;
        last.op = Op::Branch;
        last.imm = 0;
        std::swap(succs[0], succs[1]);
        ++counts["fold.bit-switch"];
        changed = true;
    }
    return changed;
}

// Branch, Switch and Dispatch on a constant become a Jump; the edges not
// taken go, with their phi operands.
bool fold_control(Function& f, Counts& counts) {
    bool changed = false;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        auto& block = f.blocks[b];
        if (block.insts.empty()) continue;
        auto& last = f.insts[block.insts.back()];
        std::uint32_t taken = none;
        const char* kind = nullptr;
        switch (last.op) {
        case Op::Branch:
            if (!is_const(f, last.operands[0])) continue;
            taken = (f.insts[last.operands[0]].imm & 1U) != 0 ? 0 : 1;
            kind = "fold.branch";
            break;
        case Op::Switch:
            if (!is_const(f, last.operands[0])) continue;
            // An index past the exits stays: its SwitchCheck deoptimizes.
            if (f.insts[last.operands[0]].imm >= block.succs.size()) continue;
            taken = static_cast<std::uint32_t>(f.insts[last.operands[0]].imm);
            kind = "fold.switch";
            break;
        case Op::Dispatch: {
            if (!is_const(f, last.operands[0])) continue;
            const auto& table = f.dispatch_tables[last.imm];
            const auto tag = f.insts[last.operands[0]].imm;
            const auto found = std::lower_bound(table.exits.begin(), table.exits.end(), tag,
                                                [](const auto& entry, std::uint64_t key) { return entry.first < key; });
            taken = found != table.exits.end() && found->first == tag ? found->second : table.fallback;
            if (taken >= block.succs.size()) continue;
            kind = "fold.dispatch";
            break;
        }
        default: continue;
        }
        const auto target = block.succs[taken];
        for (std::uint32_t i = 0; i < block.succs.size(); ++i) {
            if (i != taken) remove_edge_target(f, b, block.succs[i]);
        }
        block.succs.assign(1, target);
        last.op = Op::Jump;
        last.operands[0] = none;
        last.imm = 0;
        ++counts[kind];
        changed = true;
    }
    return changed;
}

} // namespace

// A phi that joins one value (and itself) is that value; one that joins one
// constant everywhere is a constant of the block. Returns whether any phi
// went.
bool copy_phis(Function& f, Counts& counts) {
    Replacements repl(f.insts.size());
    bool any = false;
    // Phis whose replacement was set this round: their operands read through
    // the replacement.
    for (bool again = true; again;) {
        again = false;
        for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
            for (const auto id : f.blocks[b].insts) {
                const auto& phi = f.insts[id];
                if (phi.op != Op::Phi) break;
                if (repl.find(id) != id) continue;
                std::uint32_t same = none;
                bool trivial = true;
                for (std::uint32_t i = 0; i < phi.count && trivial; ++i) {
                    const auto operand = repl.find(f.extras[phi.extra + i]);
                    if (operand == id || operand == same) continue;
                    if (same != none) trivial = false;
                    else same = operand;
                }
                if (trivial && same != none) {
                    repl.set(id, same);
                    ++counts["copy.phi"];
                    any = again = true;
                }
            }
        }
    }
    // A phi whose operands are all the same constant (different instances).
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        auto& block = f.blocks[b];
        std::size_t phis = 0;
        while (phis < block.insts.size() && f.insts[block.insts[phis]].op == Op::Phi) ++phis;
        // A Budget stays the first op after the phis: it is where a
        // checkpoint starts (compute_budgets, V8).
        if (phis < block.insts.size() && f.insts[block.insts[phis]].op == Op::Budget) continue;
        std::vector<std::uint32_t> made;
        for (std::size_t k = 0; k < phis; ++k) {
            const auto id = block.insts[k];
            const auto phi = f.insts[id];
            if (repl.find(id) != id) continue;
            std::uint64_t value = 0;
            bool first = true;
            bool constant = true;
            for (std::uint32_t i = 0; i < phi.count && constant; ++i) {
                const auto operand = repl.find(f.extras[phi.extra + i]);
                if (operand == id) continue;
                if (!is_const(f, operand)) {
                    constant = false;
                    break;
                }
                const auto imm = f.insts[operand].imm;
                if (first) value = imm;
                else if (imm != value) constant = false;
                first = false;
            }
            if (!constant || first) continue;
            Inst c;
            c.op = Op::Const;
            c.type = phi.type;
            c.imm = value;
            c.origin_block = phi.origin_block;
            c.origin_function = phi.origin_function;
            const auto new_id = static_cast<std::uint32_t>(f.insts.size());
            f.insts.push_back(c);
            repl.grow(f.insts.size());
            made.push_back(new_id);
            repl.set(id, new_id);
            ++counts["copy.phi_const"];
            any = true;
        }
        if (!made.empty()) block.insts.insert(block.insts.begin() + static_cast<std::ptrdiff_t>(phis), made.begin(), made.end());
    }
    if (!any) return false;
    repl.apply(f);
    // The replaced phis are gone from their blocks.
    for (auto& block : f.blocks) {
        std::vector<std::uint32_t> kept;
        for (const auto id : block.insts) {
            if (f.insts[id].op == Op::Phi && repl.find(id) != id) continue;
            kept.push_back(id);
        }
        block.insts = std::move(kept);
    }
    return true;
}

bool simplify(Function& f, Counts& counts) {
    bool any = false;
    for (unsigned round = 0; round < 32; ++round) {
        bool changed = false;
        {
            Cfg cfg(f);
            changed |= fold_values(f, cfg, counts);
        }
        changed |= name_sign_tests(f, counts);
        changed |= fold_control(f, counts);
        changed |= remove_unreachable(f);
        changed |= copy_identities(f, counts);
        changed |= copy_phis(f, counts);
        changed |= merge_counter_adds(f, counts);
        changed |= reduce_remainder_tests(f, counts);
        if (!changed) break;
        any = true;
    }
    return any;
}

// --- Text constants ----------------------------------------------------------------------------------

namespace {

// The image constant whose entry `entry` is, when it is a text or bytes
// constant; none otherwise. The run made its entry with the image's bytes,
// which never change.
std::uint32_t literal_of(const nvr::Image& image, const Function& f, std::uint32_t entry) {
    if (entry == none || f.insts[entry].op != Op::Lookup) return none;
    const auto handle = f.insts[entry].operands[0];
    if (handle == none || f.insts[handle].op != Op::RunConst || f.insts[handle].imm >= image.constants.size()) return none;
    const auto constant = static_cast<std::uint32_t>(f.insts[handle].imm);
    const auto kind = image.types[image.constants[constant].type].kind;
    return kind == nvr::TypeKind::Text || kind == nvr::TypeKind::Bytes ? constant : none;
}

// Whether `v` is the length of the text constant `constant`, which is at most
// literal_bytes, or that length converted to a type that holds it.
bool is_literal_length(const nvr::Image& image, const Function& f, std::uint32_t v, std::uint32_t constant) {
    if (v == none) return false;
    if (is_const(f, v)) return f.insts[v].imm == image.constants[constant].payload.size();
    while (f.insts[v].op == Op::Lift && f.insts[v].lifted.op == lift::Opcode::ConvertInteger) {
        if (f.insts[v].type.type != Type::Int || f.insts[v].type.width < 8 || f.insts[v].operands[0] == none) return false;
        v = f.insts[v].operands[0];
    }
    return f.insts[v].op == Op::LoadLength && literal_of(image, f, f.insts[v].operands[0]) == constant;
}

// Whether a loop whose index at its head is `v` starts at 0 as far as the IR
// tells: the index is 0, or a phi with 0 and no other constant.
bool starts_at_zero(const Function& f, std::uint32_t v) {
    if (is_const(f, v)) return f.insts[v].imm == 0;
    if (v == none || f.insts[v].op != Op::Phi) return false;
    bool zero = false;
    for (std::uint32_t i = 0; i < f.insts[v].count; ++i) {
        const auto operand = f.extras[f.insts[v].extra + i];
        if (!is_const(f, operand)) continue;
        if (f.insts[operand].imm != 0) return false;
        zero = true;
    }
    return zero;
}

} // namespace

bool spell_literals(const nvr::Image& image, Function& f, Counts& counts) {
    bool any = false;
    for (auto& block : f.blocks) {
        for (std::size_t k = 0; k < block.insts.size(); ++k) {
            const auto id = block.insts[k];
            if (f.insts[id].op != Op::TextRun || f.insts[id].count != 2) continue;
            const auto text = f.insts[id].extra + 1;
            const auto entry = f.extras[text];
            const auto constant = literal_of(image, f, entry);
            if (constant == none) continue;
            const auto& bytes = image.constants[constant].payload;
            const auto spec = f.insts[id].imm;
            // A run of one byte a turn over the whole text: from another
            // index the run of the entry makes the turns, and this one would
            // not. Its turns fit the steps of a run with tasks
            // (packed::kernel_steps).
            if (bytes.empty() || bytes.size() > literal_bytes || run_group(spec) != 1 ||
                !starts_at_zero(f, f.insts[id].operands[2]) ||
                !is_literal_length(image, f, f.insts[id].operands[3], constant) ||
                (task_variant(f.variant) && bytes.size() > packed::kernel_steps / packed::steps(run_charge(spec)))) {
                continue;
            }
            Inst end = f.insts[id];
            make_constant(end, bytes.size());
            end.operands[3] = none;
            end.type = {Type::Int, 32};
            const auto made = static_cast<std::uint32_t>(f.insts.size());
            f.insts.push_back(std::move(end));
            f.insts[id].operands[3] = made;
            f.extras[text] = f.insts[entry].operands[0];
            f.literals.try_emplace(constant, bytes.begin(), bytes.end());
            block.insts.insert(block.insts.begin() + static_cast<std::ptrdiff_t>(k), made);
            ++k;
            ++counts["literal.runs"];
            any = true;
        }
    }
    if (!any) return false;
    // The byte that the turns leave in a slot is one of the constant's.
    for (auto& block : f.blocks) {
        for (std::size_t k = 0; k < block.insts.size(); ++k) {
            const auto id = block.insts[k];
            if (f.insts[id].op != Op::RunByte) continue;
            const auto run = f.insts[id].operands[0];
            const auto text = f.extras[f.insts[run].extra + 1];
            if (f.insts[text].op != Op::RunConst) continue;
            const auto& bytes = f.literals.at(static_cast<std::uint32_t>(f.insts[text].imm));
            const auto batch = byte_batch(f.insts[id].imm);
            const auto turn = batch != 0 && bytes.size() >= batch ? 0 : bytes.size() - 1;
            Inst made = f.insts[id];
            make_constant(made, static_cast<std::uint8_t>(bytes[turn]));
            made.operands[3] = none;
            Inst ran = made;
            make_constant(ran, 0);
            ran.op = Op::Lift;
            ran.type = {Type::Int, 1};
            ran.lifted.op = lift::Opcode::NotEqual;
            ran.lifted.width = 32;
            ran.operands[0] = run;
            ran.operands[1] = f.insts[id].operands[1];
            const auto first = static_cast<std::uint32_t>(f.insts.size());
            f.insts.push_back(std::move(ran));
            f.insts.push_back(std::move(made));
            auto& in = f.insts[id];
            const auto old = in.operands[3];
            in.op = Op::Select;
            in.operands[0] = first;
            in.operands[1] = in.operands[2] = in.operands[3] = none;
            in.imm = 0;
            in.extra = static_cast<std::uint32_t>(f.extras.size());
            in.count = 2;
            f.extras.push_back(old);
            f.extras.push_back(first + 1);
            block.insts.insert(block.insts.begin() + static_cast<std::ptrdiff_t>(k), {first, first + 1});
            k += 2;
        }
    }
    return true;
}

// --- Value numbering ---------------------------------------------------------------------------------

namespace {

using Key = std::vector<std::uint64_t>;

// The key of a value that may be numbered: the pure ops and the lifted ops
// (a checked one stands for its own check: after it nothing the same can
// fail). The operands are read through `repl`.
//
// The guard an op names is not part of the key. A checked op whose check a
// guard replaced has the operands and so the value of any equal one. A
// NotEqual that names a guard also claims an order on its true edge
// (Inst::guard), and one that claims "first below second, unsigned" has the
// `imm` of a NotEqual that claims nothing. Merging the two is sound both
// ways. If the plain one stays, a claim is lost. If the other stays, the
// claim holds for the uses it takes over: it is a fact about two SSA values,
// that the variable has not passed the bound, which the guard establishes at
// the loop's entry and every turn keeps; the guard dominates the op that
// stays, and that dominates the one it replaces. The guard is still there:
// the range pass takes out only guards that nothing names, in the call that
// made them, and a NotEqual names its guard from the start.
bool value_key(const Function& f, const Inst& in, Replacements& repl, bool checked, Key& key) {
    switch (in.op) {
    case Op::Const:
    case Op::RunConst:
    case Op::HostReady:
    case Op::Mask:
    case Op::Gather:
    case Op::Lift: break;
    default: return false;
    }
    key.clear();
    key.push_back(static_cast<std::uint64_t>(in.op));
    key.push_back((static_cast<std::uint64_t>(in.type.type) << 8) | in.type.width);
    key.push_back(in.imm);
    key.push_back(checked ? 1 : 0);
    if (in.op == Op::Lift) {
        const auto& l = in.lifted;
        key.push_back(static_cast<std::uint64_t>(l.op));
        key.push_back(l.width);
        key.push_back(l.is_signed);
        key.push_back(l.to_width);
        key.push_back(l.to_signed);
        key.push_back(static_cast<std::uint64_t>(l.format));
        key.push_back(static_cast<std::uint64_t>(l.to_format));
        key.push_back(l.immediate);
    }
    for (const auto operand : in.operands) key.push_back(operand == none ? ~std::uint64_t{0} : repl.find(operand));
    if (in.op == Op::Gather) {
        for (std::uint32_t i = 0; i < in.count; ++i) {
            const auto v = f.extras[in.extra + i];
            key.push_back((i % 2) == 0 ? repl.find(v) : v);
        }
    }
    return true;
}

// What a heap read or check depends on, as versions that change where a
// write may change it (docs/runtime/NVM.md, "Execution tiers"): the alias
// classes of the heap (a field index of any object, the elements of a
// declared width, the element storage of arrays and lists, a global), the
// words that only a safepoint changes (`entries`), and which entry a handle
// names with that entry's kind and type (`identity`), which only a helper, a
// call or a state call changes. A merge inherits the immediate dominator's
// version of an alias class only when no incoming path writes that class.
class Memory {
public:
    // Alias classes.
    static std::uint64_t field(std::uint64_t index) { return (std::uint64_t{1} << 56) | index; }
    static std::uint64_t elements(std::uint64_t width) { return (std::uint64_t{2} << 56) | width; }
    static constexpr std::uint64_t storage = std::uint64_t{3} << 56;
    static std::uint64_t global(std::uint64_t index) { return (std::uint64_t{4} << 56) | index; }
    // The words of an entry that any safepoint may change, an inline
    // allocation, append or fast op included: its initialized bits, its
    // length, a list's version.
    static constexpr std::uint64_t entries = std::uint64_t{5} << 56;
    // The words of one component of the elements of collections of
    // aggregates (NVR 1.7): a component access names it in `aux`.
    static std::uint64_t component(std::uint64_t index) { return (std::uint64_t{6} << 56) | index; }
    // Which entry a handle names, and that entry's kind and type. An entry
    // never moves and those two words are written once, so only an op that
    // may free an entry the frames still name changes them: a helper, a call
    // or a state call (a destroy, the end of a storage region, another
    // task's turn). An inline allocation, append or fast op frees nothing
    // but what its own collection finds unreachable. Every reference
    // read after a collection that resumes the activation is in a frame
    // there (V6 and V7). A prior lookup or kind check therefore holds.
    static constexpr std::uint64_t identity = std::uint64_t{7} << 56;
    // Reference-typed heap reads (V7 forbids extending an unrooted ref across a safepoint).
    static constexpr std::uint64_t ref_reads = std::uint64_t{8} << 56;
    static std::uint64_t element_class(const Inst& in) {
        return in.aux != none ? component(in.aux) : elements(in.imm);
    }

    explicit Memory(std::uint64_t& counter) : counter_(&counter), base_(++counter) {}

    std::uint64_t version(std::uint64_t cls) const {
        const auto found = classes_.find(cls);
        return found == classes_.end() ? base_ : found->second;
    }
    void kill_all() {
        base_ = ++*counter_;
        classes_.clear();
    }
    // Every class but identity.
    void kill_heap() {
        const auto kept = version(identity);
        base_ = ++*counter_;
        classes_.clear();
        classes_[identity] = kept;
    }
    void kill(std::uint64_t cls) { classes_[cls] = ++*counter_; }

    // Two wildcards: `all` invalidates every class, `heap` every class but
    // identity. Other effects invalidate only the same classes they already
    // invalidated on a straight-line path.
    static constexpr std::uint64_t all = 0;
    static constexpr std::uint64_t heap = 1;
    template <typename Kill>
    static void writes(const Inst& in, bool has_soft_cells, Kill kill) {
        switch (in.op) {
        case Op::StoreField: kill(field(in.imm)); break;
        case Op::StoreElement: kill(element_class(in)); break;
        case Op::StoreGlobal: kill(global(in.imm)); break;
        case Op::Widen:
            kill(storage);
            for (const std::uint64_t w : {1, 2, 4, 8}) kill(elements(w));
            break;
        case Op::Helper:
        case Op::Call: kill(all); break;
        case Op::AllocObject:
        case Op::FastOp:
            // Pure allocating safepoints never modify existing scalar fields,
            // globals, or elements (except soft cells on GC). Keep entries
            // invalidated per the pass contract, and kill storage (V6 LoadData)
            // and ref_reads (V7 unrooted refs).
            kill(entries);
            kill(storage);
            kill(ref_reads);
            // The helper of a removal moves the elements after the removed one.
            if (in.op == Op::FastOp && removes_last(in.imm)) {
                for (const std::uint64_t w : {1, 2, 4, 8}) kill(elements(w));
            }
            if (has_soft_cells) {
                for (std::uint64_t i = 0; i < soft_cell_fields; ++i) kill(field(i));
            }
            break;
        case Op::Append:
            // Appending modifies only list metadata, backing storage, and
            // elements; scalar object fields and globals are untouched.
            kill(entries);
            kill(storage);
            kill(ref_reads);
            for (const std::uint64_t w : {1, 2, 4, 8}) kill(elements(w));
            if (has_soft_cells) {
                for (std::uint64_t i = 0; i < soft_cell_fields; ++i) kill(field(i));
            }
            break;
        case Op::TextRun:
            // As an append, but no safepoint.
            kill(entries);
            kill(storage);
            for (const std::uint64_t w : {1, 2, 4, 8}) kill(elements(w));
            break;
        case Op::StateCall:
            if ((in.flags & CheckReference) == 0) kill(all);
            break;
        default: break;
        }
    }

    void apply(const Inst& in, bool has_soft_cells) {
        writes(in, has_soft_cells, [&](std::uint64_t cls) { accept_write(cls); });
    }

    void accept_write(std::uint64_t cls) {
        if (cls == all) kill_all();
        else if (cls == heap) kill_heap();
        else kill(cls);
    }

private:
    std::uint64_t* counter_;
    std::uint64_t base_;
    std::map<std::uint64_t, std::uint64_t> classes_;
};

// The class a heap read or check depends on; none for one that depends on
// its operands alone.
std::uint64_t depends_on(const Inst& in) {
    switch (in.op) {
    case Op::LoadField: return Memory::field(in.imm);
    case Op::LoadElement: return Memory::element_class(in);
    case Op::LoadData:
    case Op::LoadStorage: return Memory::storage;
    case Op::LoadGlobal: return Memory::global(in.imm);
    case Op::Lookup:
    case Op::CheckKind:
    case Op::TestKind:
    case Op::LoadTag:
    // Initialization is monotone for a live object. A successful check
    // (including the one implied by a store) survives allocation and
    // append. Destruction, calls and unknown effects still kill identity.
    case Op::CheckInit: return Memory::identity;
    // The length operand may itself be invariant, for example when a
    // guard proves an append targets a different list. V10 still requires
    // the bounds check and its access to follow the same last resize.
    case Op::CheckIndex:
    case Op::CheckGlobalInit:
    case Op::LoadLength:
    case Op::LoadVersion:
    case Op::TextEqual: return Memory::entries;
    default: return none;
    }
}

// The key of a heap read or check under `memory`.
bool heap_key(const Inst& in, Replacements& repl, const Memory& memory, Key& key) {
    if (!is_heap_check(in.op) && !is_heap_read(in.op)) return false;
    key.clear();
    key.push_back(0x100 + static_cast<std::uint64_t>(in.op));
    key.push_back((static_cast<std::uint64_t>(in.type.type) << 8) | in.type.width);
    key.push_back(in.imm);
    key.push_back(in.aux);
    for (const auto operand : in.operands) key.push_back(operand == none ? ~std::uint64_t{0} : repl.find(operand));
    const auto cls = depends_on(in);
    key.push_back(cls == none ? 0 : memory.version(cls));
    if (in.type.type == Type::Ref) key.push_back(memory.version(Memory::ref_reads));
    return true;
}

// The key of the check a write makes true: StoreField sets its field's
// initialized bit, StoreGlobal its global's.
bool implied_check(const Inst& in, Replacements& repl, const Memory& memory, Key& key) {
    Inst check;
    if (in.op == Op::StoreField) {
        check.op = Op::CheckInit;
        check.operands[0] = in.operands[0];
    } else if (in.op == Op::StoreGlobal) {
        check.op = Op::CheckGlobalInit;
    } else {
        return false;
    }
    check.imm = in.imm;
    return heap_key(check, repl, memory, key);
}

const char* heap_check_kind(Op op) {
    switch (op) {
    case Op::CheckNotNil: return "nil";
    case Op::Lookup: return "lookup";
    case Op::CheckKind: return "kind";
    case Op::CheckInit: return "init";
    case Op::CheckIndex: return "bounds";
    case Op::CheckGlobalInit: return "global";
    default: return "read";
    }
}

// The values of the dominating blocks, scoped by the dominator tree; heap
// reads and checks under the versions of what they read (Memory).
bool number_pure(Function& f, Counts& counts, bool has_soft_cells) {
    const Cfg cfg(f);
    Replacements repl(f.insts.size());
    std::map<Key, std::uint32_t> table;
    std::vector<std::uint32_t> removed;
    struct Frame {
        std::uint32_t block;
        std::size_t child;
        std::vector<Key> added;
    };
    std::vector<Frame> stack;
    std::uint64_t counter = 0;
    std::vector<Memory> ends(f.blocks.size(), Memory(counter));
    std::vector<std::vector<std::uint64_t>> writes(f.blocks.size());
    for (const auto b : cfg.rpo) {
        auto& classes = writes[b];
        for (const auto id : f.blocks[b].insts) {
            Memory::writes(f.insts[id], has_soft_cells, [&](std::uint64_t cls) { classes.push_back(cls); });
        }
        std::sort(classes.begin(), classes.end());
        classes.erase(std::unique(classes.begin(), classes.end()), classes.end());
    }
    std::vector<std::uint32_t> visited(f.blocks.size(), none);
    const auto entry_memory = [&](std::uint32_t b) {
        const auto dominator = cfg.idom[b];
        if (dominator == cfg.root || f.blocks[b].entry != none) return Memory(counter);
        Memory memory = ends[dominator];
        if (f.blocks[b].preds.size() == 1 && f.blocks[b].preds[0] == dominator) return memory;
        std::vector<std::uint32_t> work;
        // Walk back to the dominator. Include the merge itself if a back
        // edge can revisit it, since its previous iteration may have written.
        // Bound compile work at big joins by forgetting memory facts there.
        constexpr std::size_t max_work = 1024;
        std::size_t remaining = max_work;
        const auto queue_predecessors = [&](std::uint32_t block) {
            const auto& predecessors = f.blocks[block].preds;
            if (predecessors.size() > remaining) return false;
            remaining -= predecessors.size();
            work.insert(work.end(), predecessors.begin(), predecessors.end());
            return true;
        };
        if (!queue_predecessors(b)) return Memory(counter);
        while (!work.empty()) {
            const auto p = work.back();
            work.pop_back();
            if (p == dominator || !cfg.reachable(p) || visited[p] == b) continue;
            visited[p] = b;
            if (writes[p].size() > remaining) return Memory(counter);
            remaining -= writes[p].size();
            for (const auto cls : writes[p]) {
                if (cls == Memory::all) return Memory(counter);
                memory.accept_write(cls);
            }
            if (!queue_predecessors(p)) return Memory(counter);
        }
        return memory;
    };
    const auto enter = [&](std::uint32_t b) {
        Frame frame{b, 0, {}};
        Memory memory = entry_memory(b);
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.op == Op::CheckNotNil && in.operands[0] != none) {
                const auto src_op = f.insts[repl.find(in.operands[0])].op;
                if (src_op == Op::AllocObject || src_op == Op::FastOp) {
                    removed.push_back(id);
                    ++counts["gvn.nil"];
                    continue;
                }
            }
            Key own;
            if (heap_key(in, repl, memory, own)) {
                auto found = table.find(own);
                if (found == table.end() && in.op == Op::Lookup && (in.imm & 1U) != 0) {
                    // A lookup that lets nil through (of a class test or a
                    // cast) after the strict lookup of the same handle: that
                    // one deoptimized on nil, so here the handle is not nil
                    // and the entry is the one it found. The reverse does
                    // not hold: a strict lookup has its own nil check.
                    Key strict = own;
                    strict[2] = in.imm & ~std::uint64_t{1};
                    found = table.find(strict);
                }
                if (found != table.end()) {
                    repl.set(id, found->second);
                    removed.push_back(id);
                    ++counts[std::string("gvn.") + heap_check_kind(in.op)];
                    continue;
                }
                table[own] = id;
                frame.added.push_back(std::move(own));
                continue;
            }
            if (implied_check(in, repl, memory, own)) {
                memory.apply(in, has_soft_cells);
                // The write's own key: the check after it, under the
                // versions after the write.
                implied_check(in, repl, memory, own);
                // The bit never clears while the entry is alive. Use the
                // same evidence as for eliminating a redundant check.
                if (table.contains(own)) {
                    if (in.op == Op::StoreField) f.insts[id].flags |= FieldInitialized;
                } else {
                    table[own] = id;
                    frame.added.push_back(std::move(own));
                }
                continue;
            }
            memory.apply(in, has_soft_cells);
            const bool checked = in.op == Op::Lift && (in.flags & Checked) != 0;
            if (!value_key(f, in, repl, checked, own)) continue;
            // An unchecked op may merge into a checked one: after the check
            // passed the same operation cannot fail.
            auto found = table.find(own);
            if (found == table.end() && in.op == Op::Lift && !checked) {
                Key other;
                value_key(f, in, repl, true, other);
                found = table.find(other);
            }
            if (found != table.end() && f.insts[found->second].type == in.type) {
                repl.set(id, found->second);
                removed.push_back(id);
                ++counts[checked ? "gvn.check" : "gvn.value"];
                continue;
            }
            table[own] = id;
            frame.added.push_back(std::move(own));
        }
        ends[b] = memory;
        stack.push_back(std::move(frame));
    };
    for (const auto top : cfg.children[cfg.root]) {
        enter(top);
        while (!stack.empty()) {
            auto& frame = stack.back();
            const auto& kids = cfg.children[frame.block];
            if (frame.child < kids.size()) {
                const auto next = kids[frame.child++];
                enter(next);
                continue;
            }
            for (const auto& key : frame.added) table.erase(key);
            stack.pop_back();
        }
    }
    if (removed.empty()) return false;
    repl.apply(f);
    std::vector<std::uint8_t> gone(f.insts.size(), 0);
    for (const auto id : removed) gone[id] = 1;
    for (auto& block : f.blocks) {
        std::vector<std::uint32_t> kept;
        for (const auto id : block.insts) {
            if (!gone[id]) kept.push_back(id);
        }
        block.insts = std::move(kept);
    }
    return true;
}

// A reference check that every path to it has already made, with nothing
// that can free an object (a helper or a call) between: the object is still
// live and of the type.
bool remove_repeated_reference_checks(Function& f, Counts& counts) {
    const Cfg cfg(f);
    std::map<std::pair<std::uint32_t, std::uint64_t>, std::uint32_t> index;
    for (const auto b : cfg.rpo) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.op == Op::StateCall && (in.flags & CheckReference) != 0) {
                index.emplace(std::make_pair(in.operands[0], in.imm), static_cast<std::uint32_t>(index.size()));
            }
        }
    }
    if (index.empty()) return false;
    const auto k = index.size();
    const auto n = f.blocks.size();
    std::vector<std::vector<std::uint8_t>> out(n, std::vector<std::uint8_t>(k, 1));
    std::vector<std::uint8_t> is_entry(n, 0);
    for (const auto& entry : f.entries) is_entry[entry.ir_block] = 1;
    const auto enter_set = [&](std::uint32_t b) {
        std::vector<std::uint8_t> in(k, 0);
        if (is_entry[b]) return in;
        in.assign(k, 1);
        for (const auto p : f.blocks[b].preds) {
            if (!cfg.reachable(p)) continue;
            for (std::size_t i = 0; i < k; ++i) in[i] &= out[p][i];
        }
        return in;
    };
    const auto step = [&](const Inst& in, std::vector<std::uint8_t>& set, bool& redundant) {
        redundant = false;
        if (in.op == Op::StateCall && (in.flags & CheckReference) != 0) {
            auto& bit = set[index.at(std::make_pair(in.operands[0], in.imm))];
            redundant = bit != 0;
            bit = 1;
        } else if (in.op == Op::Helper || in.op == Op::Call || in.op == Op::AllocObject || in.op == Op::Append ||
                   in.op == Op::FastOp) {
            std::fill(set.begin(), set.end(), 0);
        }
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto b : cfg.rpo) {
            auto set = enter_set(b);
            for (const auto id : f.blocks[b].insts) {
                bool redundant = false;
                step(f.insts[id], set, redundant);
            }
            if (set != out[b]) {
                out[b] = std::move(set);
                changed = true;
            }
        }
    }
    bool any = false;
    for (const auto b : cfg.rpo) {
        auto set = enter_set(b);
        std::vector<std::uint32_t> kept;
        for (const auto id : f.blocks[b].insts) {
            bool redundant = false;
            step(f.insts[id], set, redundant);
            if (redundant) {
                ++counts["gvn.reference_check"];
                any = true;
            } else {
                kept.push_back(id);
            }
        }
        f.blocks[b].insts = std::move(kept);
    }
    return any;
}

} // namespace

bool number_values(Function& f, Counts& counts, bool has_soft_cells) {
    bool any = number_pure(f, counts, has_soft_cells);
    any |= remove_repeated_reference_checks(f, counts);
    return any;
}

bool image_uses_soft_cells(const nvr::Image& image) {
    for (const auto& fn : image.functions) {
        for (const auto& block : fn.blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::RegisterSoftCell) return true;
            }
        }
    }
    return false;
}

// A frame slot that every turn of a loop writes with the same value X (the
// handle a hoisted field read gives, say) and that nothing wrote before the
// loop is a phi of X and what an unwritten slot has, beside a phi of its
// initialized flag. Nothing reads the word of a slot whose flag is not set
// (docs/runtime/NVM.md, "Tier 3's initialized flags at an entry"), so a frame
// state can name X with that same flag, and the phi goes when only states
// read it.
//
// X is the value the phis carry when its block strictly dominates the block
// of each of them: whatever reads a phi is dominated by the phi's block, so a
// way from another execution of X to the reader passes the phi again.
//
// A state names a reference on ways where the phi was not X, so X lives longer
// than it did. Where the collector can run on such a way, X must be a root
// there (V7), or the state keeps its phi.
bool name_written_values(Function& f, Counts& counts) {
    using Pair = std::pair<std::uint32_t, std::uint32_t>;
    constexpr std::size_t web_limit = 64;
    const auto candidate = [&](const FrameState& state, std::size_t r) {
        return r < state.flags.size() && state.slots[r].kind == StateSlot::Kind::Value &&
               state.flags[r].kind == StateFlag::Kind::Value && f.insts[state.slots[r].value].op == Op::Phi &&
               f.insts[state.flags[r].value].op == Op::Phi;
    };
    bool any = false;
    for (const auto& state : f.states) {
        for (std::size_t r = 0; r < state.slots.size() && !any; ++r) any = candidate(state, r);
        if (any) break;
    }
    if (!any) return false;

    const Cfg cfg(f);
    const Places places(f);
    // Whether a flag is 0: a constant, or the flag that every frame has which
    // arrives at the entry's block (Region::Entry::flags).
    const auto unset = [&](std::uint32_t flag) {
        const auto& in = f.insts[flag];
        if (in.op == Op::Const) return (in.imm & 1U) == 0;
        if (in.op != Op::EntryFlag || f.region == nullptr || places.block[flag] == none) return false;
        const auto entry = f.blocks[places.block[flag]].entry;
        if (entry == none) return false;
        const auto* facts = f.region->entry_at(f.entries[entry].block);
        return facts != nullptr && in.imm < facts->flags.size() && facts->flags[in.imm] == 0;
    };
    // The one value that `slot` has wherever `flag` is set, or none.
    std::map<Pair, std::uint32_t> known;
    const auto written_value = [&](std::uint32_t slot, std::uint32_t flag) {
        const auto [found, fresh] = known.try_emplace({slot, flag}, none);
        if (!fresh) return found->second;
        std::vector<Pair> web{{slot, flag}};
        auto value = none;
        for (std::size_t next = 0; next < web.size(); ++next) {
            const auto [v, on] = web[next];
            const auto b = places.block[v];
            if (b == none || places.block[on] != b || !cfg.reachable(b)) return none;
            for (std::uint32_t k = 0; k < f.insts[v].count; ++k) {
                const auto input = f.extras[f.insts[v].extra + k];
                const auto set = f.extras[f.insts[on].extra + k];
                if (unset(set)) continue;
                if (f.insts[input].op == Op::Phi && f.insts[set].op == Op::Phi && places.block[input] == places.block[set]) {
                    if (std::find(web.begin(), web.end(), Pair{input, set}) != web.end()) continue;
                    if (web.size() == web_limit) return none;
                    web.emplace_back(input, set);
                } else if (value == none) {
                    value = input;
                } else if (input != value && !(is_const(f, input) && is_const(f, value) && f.insts[input].imm == f.insts[value].imm)) {
                    return none;
                }
            }
        }
        if (value == none) return none;
        if (!is_const(f, value)) {
            const auto home = places.block[value];
            if (home == none || !cfg.reachable(home)) return none;
            for (const auto& [v, on] : web) {
                if (places.block[v] == home || !cfg.dominates(home, places.block[v])) return none;
            }
        }
        return known[{slot, flag}] = value;
    };

    // The blocks where each state is read.
    std::vector<std::vector<std::uint32_t>> readers(f.states.size());
    std::vector<std::uint32_t> safepoints;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            for (auto s = in.state; s != none; s = f.states[s].caller) {
                if (readers[s].empty() || readers[s].back() != b) readers[s].push_back(b);
            }
            switch (in.op) {
            case Op::Helper:
            case Op::Call:
            case Op::StateCall:
            case Op::AllocObject:
            case Op::Append:
            case Op::FastOp: safepoints.push_back(id); break;
            default: break;
            }
        }
    }
    const auto roots = [&](std::uint32_t safepoint, std::uint32_t v) {
        for (auto s = f.insts[safepoint].state; s != none; s = f.states[s].caller) {
            const auto& state = f.states[s];
            for (std::size_t r = 0; r < state.slots.size() && r < state.flags.size(); ++r) {
                if (state.slots[r].kind == StateSlot::Kind::Value && state.slots[r].value == v &&
                    state.flags[r].kind == StateFlag::Kind::One) {
                    return true;
                }
            }
        }
        return false;
    };
    // The blocks that a way from X past a safepoint where X is no root reaches.
    std::map<std::uint32_t, std::vector<std::uint8_t>> lost;
    const auto lost_after = [&](std::uint32_t v) -> const std::vector<std::uint8_t>& {
        const auto [found, fresh] = lost.try_emplace(v);
        auto& marked = found->second;
        if (!fresh) return marked;
        marked.assign(f.blocks.size(), 0);
        const auto home = places.block[v];
        const auto spread = [&](std::vector<std::uint8_t>& seen, std::vector<std::uint32_t> work) {
            while (!work.empty()) {
                const auto b = work.back();
                work.pop_back();
                for (const auto next : f.blocks[b].succs) {
                    if (next == home || seen[next]) continue;
                    seen[next] = 1;
                    work.push_back(next);
                }
            }
        };
        std::vector<std::uint8_t> after(f.blocks.size(), 0);
        after[home] = 1;
        spread(after, {home});
        std::vector<std::uint32_t> work;
        for (const auto id : safepoints) {
            const auto b = places.block[id];
            if (!after[b] || marked[b] || roots(id, v)) continue;
            marked[b] = 1;
            work.push_back(b);
        }
        spread(marked, std::move(work));
        return marked;
    };

    struct Change {
        std::uint32_t state;
        std::size_t slot;
        std::uint32_t value;
    };
    std::vector<Change> changes;
    // A reference stays in the states that hold it wherever its phi is still
    // read: by an op, or by a state that cannot name X.
    std::vector<std::uint8_t> read(f.insts.size(), 0);
    std::vector<std::uint32_t> work;
    const auto reads = [&](std::uint32_t v) {
        if (v == none || v >= read.size() || read[v]) return;
        read[v] = 1;
        if (f.insts[v].op == Op::Phi) work.push_back(v);
    };
    for (std::uint32_t s = 0; s < f.states.size(); ++s) {
        const auto& state = f.states[s];
        for (std::size_t r = 0; r < state.slots.size(); ++r) {
            if (state.slots[r].kind != StateSlot::Kind::Value) continue;
            const auto v = static_cast<std::uint32_t>(state.slots[r].value);
            auto value = candidate(state, r) ? written_value(v, state.flags[r].value) : none;
            if (value != none && !is_const(f, value) && f.insts[value].type.type == Type::Ref && !safepoints.empty()) {
                const auto& marked = lost_after(value);
                if (std::ranges::any_of(readers[s], [&](std::uint32_t b) { return marked[b] != 0; })) value = none;
            }
            if (value == none) reads(v);
            else changes.push_back({s, r, value});
        }
    }
    if (changes.empty()) return false;
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            if (in.op != Op::Phi) for_each_operand(f, in, reads);
        }
    }
    while (!work.empty()) {
        const auto v = work.back();
        work.pop_back();
        for_each_operand(f, f.insts[v], reads);
    }
    any = false;
    for (const auto& [s, r, value] : changes) {
        auto& slot = f.states[s].slots[r];
        const auto v = static_cast<std::uint32_t>(slot.value);
        if (f.insts[v].type.type == Type::Ref && read[v]) continue;
        slot = is_const(f, value) ? StateSlot{StateSlot::Kind::Const, f.insts[value].imm} : StateSlot{StateSlot::Kind::Value, value};
        ++counts["state.written_value"];
        any = true;
    }
    return any;
}

bool elide_fresh_ref_writes(Function& f, Counts& counts) {
    const Cfg cfg(f);
    const auto is_safepoint = [](Op op) {
        switch (op) {
        case Op::AllocObject:
        case Op::Append:
        case Op::FastOp:
        case Op::Helper:
        case Op::Call:
        case Op::StateCall:
        case Op::Widen: return true;
        default: return false;
        }
    };
    struct Fresh {
        std::vector<std::uint32_t> handles;
        std::vector<std::uint32_t> ptrs;
        bool has_handle(std::uint32_t v) const {
            return std::find(handles.begin(), handles.end(), v) != handles.end();
        }
        bool has_ptr(std::uint32_t v) const {
            return std::find(ptrs.begin(), ptrs.end(), v) != ptrs.end();
        }
        void clear() {
            handles.clear();
            ptrs.clear();
        }
    };
    std::vector<Fresh> out_state(f.blocks.size());
    bool any = false;
    for (const auto b : cfg.rpo) {
        Fresh state;
        const auto& preds = f.blocks[b].preds;
        if (preds.size() == 1 && f.blocks[b].entry == none && cfg.reachable(preds[0]) &&
            cfg.number[preds[0]] < cfg.number[b]) {
            state = out_state[preds[0]];
        }
        for (const auto id : f.blocks[b].insts) {
            auto& in = f.insts[id];
            if (in.op == Op::AllocObject) {
                state.clear();
                state.handles.push_back(id);
                continue;
            }
            if (is_safepoint(in.op)) {
                state.clear();
                continue;
            }
            if (in.op == Op::Lookup && in.operands[0] != none && state.has_handle(in.operands[0])) {
                state.ptrs.push_back(id);
                continue;
            }
            if (in.op == Op::StoreField && (in.flags & RefWrite) != 0 && in.operands[0] != none &&
                state.has_ptr(in.operands[0])) {
                in.flags &= static_cast<std::uint16_t>(~RefWrite);
                ++counts["barrier.fresh"];
                any = true;
            }
        }
        out_state[b] = std::move(state);
    }
    return any;
}

// --- Dead code -------------------------------------------------------------------------------------------

// 2 * x is x + x, and x / 2^k is x * 2^-k while 2^-k is a normal number: each
// pair is one real value, rounded once, and a NaN or an infinity in x comes out
// the same. An addition is done sooner than a product, a product than a
// quotient.
bool simplify_float_scales(Function& f, Counts& counts) {
    bool any = false;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        for (std::size_t at = 0; at < f.blocks[b].insts.size(); ++at) {
            const auto id = f.blocks[b].insts[at];
            auto& in = f.insts[id];
            if (in.op != Op::Lift || (in.flags & Checked) != 0) continue;
            const bool product = in.lifted.op == lift::Opcode::FloatMultiply;
            if (!product && in.lifted.op != lift::Opcode::FloatDivide) continue;
            const bool wide = in.lifted.format == lift::FloatType::Binary64;
            if (!wide && in.lifted.format != lift::FloatType::Binary32) continue;
            const unsigned fraction = wide ? 52 : 23;
            const std::uint64_t bias = wide ? 1023 : 127;
            // The biased exponent of a constant that is a power of two, 0 for others.
            const auto power = [&](std::uint32_t v) -> std::uint64_t {
                if (!is_const(f, v)) return 0;
                const auto bits = f.insts[v].imm & lift::mask_of(wide ? 64 : 32);
                const auto exponent = bits >> fraction;
                return (bits & lift::mask_of(fraction)) == 0 && exponent <= 2 * bias ? exponent : 0;
            };
            if (product) {
                const unsigned side = power(in.operands[1]) == bias + 1 ? 0 : power(in.operands[0]) == bias + 1 ? 1 : 2;
                if (side == 2) continue;
                in.lifted.op = lift::Opcode::FloatAdd;
                in.operands[1 - side] = in.operands[side];
                ++counts["strength.float_double"];
                any = true;
                continue;
            }
            const auto exponent = power(in.operands[1]);
            if (exponent == 0 || exponent == 2 * bias) continue;
            Inst inverse = f.insts[in.operands[1]];
            inverse.imm = (2 * bias - exponent) << fraction;
            in.lifted.op = lift::Opcode::FloatMultiply;
            in.operands[1] = static_cast<std::uint32_t>(f.insts.size());
            f.insts.push_back(std::move(inverse));
            f.blocks[b].insts.insert(f.blocks[b].insts.begin() + static_cast<std::ptrdiff_t>(at), f.insts[id].operands[1]);
            ++at;
            ++counts["strength.float_quotient"];
            any = true;
        }
    }
    return any;
}

void forget_lengths(Function& f) {
    for (auto& in : f.insts) {
        if ((in.flags & BoundsProven) != 0) in.guard = none;
    }
}

bool remove_dead(Function& f, Counts& counts) {
    const auto n = f.insts.size();
    std::vector<std::uint8_t> live(n, 0);
    std::vector<std::uint32_t> work;
    const auto mark = [&](std::uint32_t v) {
        if (v != none && !live[v]) {
            live[v] = 1;
            work.push_back(v);
        }
    };
    const auto removable = [&](const Inst& in) {
        switch (in.op) {
        case Op::Const:
        case Op::RunConst:
        case Op::HostReady:
        case Op::EntryLoad:
        case Op::EntryFlag:
        case Op::EntryCounter:
        case Op::Phi:
        case Op::Mask:
        case Op::Gather:
        case Op::RunByte:
        case Op::Select: return true;
        case Op::Lift: return (in.flags & Checked) == 0;
        default: return is_heap_read(in.op);
        }
    };
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            if (!removable(f.insts[id])) mark(id);
        }
    }
    while (!work.empty()) {
        const auto v = work.back();
        work.pop_back();
        const auto& in = f.insts[v];
        for_each_operand(f, in, [&](std::uint32_t operand) { mark(operand); });
        if (in.state != none) for_each_state_value(f, in.state, [&](std::uint32_t operand) { mark(operand); });
        mark(in.guard);
    }
    bool any = false;
    for (auto& block : f.blocks) {
        std::vector<std::uint32_t> kept;
        for (const auto id : block.insts) {
            if (live[id]) {
                kept.push_back(id);
            } else {
                ++counts["dce.values"];
                any = true;
            }
        }
        block.insts = std::move(kept);
    }
    return any;
}

} // namespace detail

// --- The pipeline ----------------------------------------------------------------------------------

bool passes_enabled() {
    static const bool enabled = [] {
        require_bound_environment("NEURA_TIER3_PASSES");
        const char* text = std::getenv("NEURA_TIER3_PASSES");
        return !(text && std::strcmp(text, "0") == 0);
    }();
    return enabled;
}

bool loop_bounds_enabled() {
    static const bool enabled = [] {
        require_bound_environment("NEURA_EXPERIMENT_LOOP_BOUNDS");
        const char* text = std::getenv("NEURA_EXPERIMENT_LOOP_BOUNDS");
        return text && std::strcmp(text, "1") == 0;
    }();
    return enabled;
}

void optimize(const nvr::Image& image, Function& f, bool verify_each, std::span<const LoopSite> checked_loops) {
    using namespace detail;
    Counts counts = std::move(f.pass_counts);
    const auto check = [&](const char* pass) {
        if (!verify_each) return;
        const auto violations = verify(image, f);
        if (violations.empty()) return;
        std::fprintf(stderr, "neura: NEURA_TIER3_VERIFY: the IR of function %u is not well formed after the %s pass:\n",
                     f.function, pass);
        for (const auto& violation : violations) std::fprintf(stderr, "  %s\n", violation.c_str());
        std::fprintf(stderr, "%s", describe(f).c_str());
        std::abort();
    };
    const auto run = [&](const char* name, auto&& pass) {
        pass();
        compact(f);
        check(name);
    };
    const bool has_soft_cells = image_uses_soft_cells(image);
    run("fold and propagate", [&] {
        simplify(f, counts);
        simplify_float_scales(f, counts);
    });
    if (spell_literals(image, f, counts)) run("text constants", [] {});
    run("value numbering", [&] { number_values(f, counts, has_soft_cells); });
    // Fewer blocks for the passes after this.
    if (merge_blocks(f, counts)) run("block merging", [] {});
    const bool threaded = thread_branches(f, counts);
    if (imply_tests(f, counts) || threaded) {
        run("branch threading", [&] {
            simplify(f, counts);
            merge_blocks(f, counts);
        });
    }
    run("check elimination", [&] { eliminate_checks(image, f, counts, checked_loops); });
    run("fold and propagate", [&] { simplify(f, counts); });
    run("loop-invariant code motion", [&] { hoist_invariants(image, f, counts, checked_loops); });
    run("value numbering", [&] {
        // Hoisting can expose two reads of the same collection version.
        // Once they merge, fold the iterator test and remove the dead
        // edge before looking for loop bounds. Avoid another fixed point
        // when no such identity was exposed.
        if (!number_values(f, counts, has_soft_cells)) return;
        std::uint64_t folded = 0;
        for (const auto& block : f.blocks) {
            for (const auto id : block.insts) folded += fold_same_operands(f.insts[id]);
        }
        if (folded) {
            counts["fold.same"] += folded;
            simplify(f, counts);
        }
    });
    // A check that the loop has made before stood between a value and its test.
    if (merge_blocks(f, counts)) run("block merging", [] {});
    if (thread_branches(f, counts)) {
        run("branch threading", [&] {
            simplify(f, counts);
            merge_blocks(f, counts);
        });
    }
    bool heap_guarded = false;
    run("guarded heap bounds", [&] { heap_guarded = guard_heap_bounds(f, counts, checked_loops); });
    if (heap_guarded) {
        run("check elimination", [&] { eliminate_checks(image, f, counts, checked_loops); });
        run("fold and propagate", [&] { simplify(f, counts); });
    }
    if (guard_value_ranges(f, counts, checked_loops)) {
        run("guarded value ranges", [&] { simplify(f, counts); });
    }
    run("guarded storage widths", [&] { guard_storage_widths(f, counts, checked_loops); });
    // No pass after this moves a read across what may change it.
    forget_lengths(f);
    run("dead code removal", [&] {
        name_written_values(f, counts);
        remove_dead(f, counts);
    });
    run("fresh write barriers", [&] { elide_fresh_ref_writes(f, counts); });
    run("counted loops", [&] { chunk_counted_loops(f, counts); });
    if (invert_loops(f, counts)) {
        // The edges the copies share join equal values, and the last turn's
        // phis have lost readers.
        check("loop inversion");
        copy_phis(f, counts);
        remove_dead(f, counts);
    }
    if (join_ranges(f, counts)) run("range tests", [] {});
    if (share_divisions(f, counts)) run("shared divisions", [] {});
    if (split_tests(f, counts)) run("split tests", [] {});
    run("checkpoint lengths", [&] { compute_budgets(f); });
    f.pass_counts = std::move(counts);
}

} // namespace neura::nvm::tier3
