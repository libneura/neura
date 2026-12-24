// Loop inversion (docs/runtime/NVM.md, "Steps and checks"): a loop that
// tests at its head becomes one that tests at its end.
//
//     P -> H;  H: budget; test; branch -> B, X;  B ... L -> H
//
// becomes
//
//     P -> E;  E: H's code on the entry values; branch -> B, X
//     B: i = phi(E: the first value, H: the next one) ... L -> H
//     H: H's code on the values of the turn that ended; branch -> B, X
//
// Every arrival at the head runs the same code as before, once: its Budget,
// with the frame state of the head's image block, its steps and its test. What
// changes is where the values meet. The phis move from H, where every value a
// frame state or the code after the loop reads had to have one, to B, which
// keeps those of the values the body reads. A value only the head's state or
// the code after the loop wants (the temporaries of the last turn, a flag the
// loop sets) is then read where it was computed and takes no part in the
// next turn. And a turn takes one branch, at its end, where it took a branch
// and a jump.
//
// It runs after the passes that look for a Budget at a loop's head
// (head_state): the code motion, the guards and the counted loops.
//
// A head is left alone when it is more than a test: when it has an effect, or
// more than `head_limit` ops, or holds a check another block's op names as
// its proof, or a pointer the body uses (rules V6 and V10 want one definition).

#include "tier3_passes.hpp"

#include "lift/evaluate.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <tuple>
#include <utility>

namespace neura::nvm::tier3::detail {

namespace {

constexpr std::size_t head_limit = 16;

// Whether the native code may keep a table of this loop's trips (Emitter::recurrence in jit/tier3_emit.cpp): a loop
// that ends on a 64-bit value unlike a constant and touches no heap. It has the loop in its source shape.
bool table_shape(const Function& f, const Loop& loop, const Inst& branch) {
    const auto& test = f.insts[branch.operands[0]];
    if (test.op != Op::Lift || test.lifted.op != lift::Opcode::NotEqual || test.lifted.width != 64) return false;
    if (test.operands[1] == none || f.insts[test.operands[1]].op != Op::Const) return false;
    for (const auto b : loop.body) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (is_heap_check(in.op) || is_heap_read(in.op)) return false;
            if (is_effect(in) && in.op != Op::Budget && in.op != Op::CounterAdd) return false;
        }
    }
    return true;
}

// Visits the ids an op or a state holds, by reference.
template <typename Visit>
void visit_state_ids(FrameState& state, Visit&& visit) {
    if (state.blocks != none) visit(state.blocks);
    if (state.kernel_steps != none) visit(state.kernel_steps);
    for (auto& slot : state.slots) {
        if (slot.kind != StateSlot::Kind::Value) continue;
        auto v = static_cast<std::uint32_t>(slot.value);
        visit(v);
        slot.value = v;
    }
    for (auto& flag : state.flags) {
        if (flag.kind == StateFlag::Kind::Value) visit(flag.value);
    }
}

// The ops another block needs to stay one definition: a check that an op there names as its proof, a pointer it reads,
// and what shows an access there to be within its bounds (V10: the forms of tier3_bounds.hpp, an index and a length and
// what they are made of), which would otherwise be a phi of two copies. Phis and constants are not marked by the last
// rule: a value has one phi per join, and a constant one copy. Found once: a copy of a head adds no reader of another
// block's op that the head did not have.
std::vector<std::uint8_t> single_definitions(const Function& f) {
    std::vector<std::uint8_t> marked(f.insts.size(), 0);
    const Places places(f);
    std::vector<std::uint32_t> values;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            for_each_operand(f, in, [&](std::uint32_t v) {
                if (f.insts[v].type.type == Type::Ptr && places.block[v] != b) marked[v] = 1;
            });
            if (in.guard == none) continue;
            if (places.block[in.guard] != b) marked[in.guard] = 1;
            values.assign(std::begin(in.operands), std::end(in.operands));
            const auto& check = f.insts[in.guard];
            values.insert(values.end(), std::begin(check.operands), std::end(check.operands));
            for (std::size_t begin = 0, level = 0; level < 4; ++level) {
                const auto end = values.size();
                for (; begin < end; ++begin) {
                    if (values[begin] == none) continue;
                    const auto& v = f.insts[values[begin]];
                    if (v.op == Op::Phi || v.op == Op::Const) continue;
                    if (places.block[values[begin]] != b) marked[values[begin]] = 1;
                    if (level < 3) values.insert(values.end(), std::begin(v.operands), std::end(v.operands));
                }
            }
        }
    }
    return marked;
}

// Gives one predecessor P of block H a copy E of H, and puts the values H defines right where the two meet.
class BlockCopy {
public:
    BlockCopy(Function& f, std::uint32_t block, const std::vector<std::uint8_t>& single)
        : f_(f), single_(single), h_(block) {}

protected:
    Function& f_;
    const std::vector<std::uint8_t>& single_;
    const std::uint32_t h_;
    std::uint32_t e_ = none;
    std::vector<std::uint8_t> defined_;           // by value: H defines it
    std::map<std::uint32_t, std::uint32_t> copy_;  // H's values: what E has for them
    std::vector<std::uint32_t> idom_;
    std::vector<std::uint8_t> joins_;  // the blocks where a value of H and its copy can meet
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> phi_;  // (value, block)
    std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> open_;  // phis without operands yet

    // An op that can run twice in two places, or once in either.
    static bool plain(const Inst& in) {
        return in.op == Op::Const || in.op == Op::RunConst || in.op == Op::Lift || in.op == Op::Mask ||
               in.op == Op::Select || in.op == Op::CounterAdd || is_heap_read(in.op) || is_heap_check(in.op);
    }
    // Whether `id` of H has to stay one definition (rules V6 and V10).
    bool one_definition(std::uint32_t id) const {
        const auto& in = f_.insts[id];
        return (id < single_.size() && single_[id]) || (in.op == Op::Phi && in.type.type == Type::Ptr);
    }

    std::uint32_t copied(std::uint32_t v) const {
        const auto found = copy_.find(v);
        return found == copy_.end() ? v : found->second;
    }

    // `state` and its callers with every value replaced by `value(v)`; the
    // state itself when nothing differs.
    template <typename Value>
    std::uint32_t state_with(std::uint32_t state, Value&& value) {
        std::vector<std::uint32_t> chain;
        for (auto s = state; s != none && chain.size() < 64; s = f_.states[s].caller) chain.push_back(s);
        std::vector<FrameState> made;
        bool differs = false;
        for (const auto s : chain) {
            auto next = f_.states[s];
            visit_state_ids(next, [&](std::uint32_t& v) {
                const auto now = value(v);
                differs = differs || now != v;
                v = now;
            });
            made.push_back(std::move(next));
        }
        if (!differs) return state;
        // The outermost first: each names its caller.
        std::uint32_t caller = none;
        for (auto it = made.rbegin(); it != made.rend(); ++it) {
            for (auto& slot : it->slots) {
                if (slot.kind != StateSlot::Kind::Value) continue;
                const auto& in = f_.insts[slot.value];
                if (in.op == Op::Const) slot = {StateSlot::Kind::Const, in.imm};
            }
            for (auto& flag : it->flags) {
                if (flag.kind != StateFlag::Kind::Value) continue;
                const auto& in = f_.insts[flag.value];
                if (in.op == Op::Const && (in.imm & 1U) != 0) flag = {StateFlag::Kind::One, 0};
            }
            it->caller = caller;
            f_.states.push_back(std::move(*it));
            caller = static_cast<std::uint32_t>(f_.states.size() - 1);
        }
        return caller;
    }

    // Rewrites every operand of `in`, whose extras are its own or become so.
    template <typename Value>
    void rewrite(Inst& in, Value&& value) {
        for (auto& operand : in.operands) {
            if (operand != none) operand = value(operand);
        }
        std::vector<std::uint32_t> extras(f_.extras.begin() + in.extra, f_.extras.begin() + in.extra + in.count);
        bool differs = false;
        for_each_operand_position(in, [&](unsigned position) {
            if (position < operand_slots) return;
            auto& v = extras[position - operand_slots];
            const auto now = value(v);
            differs = differs || now != v;
            v = now;
        });
        if (!differs) return;
        in.extra = static_cast<std::uint32_t>(f_.extras.size());
        f_.extras.insert(f_.extras.end(), extras.begin(), extras.end());
    }

    // H's constants go to `constants`, a block that dominates H and E, or to E when it is none (E then dominates H).
    void copy(std::uint32_t from_block, std::uint32_t constants) {
        e_ = static_cast<std::uint32_t>(f_.blocks.size());
        {
            Block block;
            const auto& head = f_.blocks[h_];
            block.origin_block = head.origin_block;
            block.origin_function = head.origin_function;
            block.loop_depth = std::min(head.loop_depth, f_.blocks[from_block].loop_depth);
            block.image_start = head.image_start;
            block.cold = head.cold;
            block.succs = head.succs;
            block.preds = {from_block};
            f_.blocks.push_back(std::move(block));
        }
        defined_.assign(f_.insts.size(), 0);
        std::uint32_t from = 0;
        while (f_.blocks[h_].preds[from] != from_block) ++from;
        const auto insts = f_.blocks[h_].insts;
        for (const auto id : insts) {
            if (f_.insts[id].op == Op::Const) {
                // One copy will do.
                auto& home = f_.blocks[constants == none ? e_ : constants].insts;
                home.insert(constants == none ? home.end() : home.end() - 1, id);
                continue;
            }
            defined_[id] = 1;
            if (f_.insts[id].op == Op::Phi) {
                copy_[id] = f_.extras[f_.insts[id].extra + from];
                continue;
            }
            auto in = f_.insts[id];
            // What the range analysis read from the test's order (V10) is
            // said of a loop's phi: it has been used, and neither test has it.
            if (in.op == Op::Lift && in.lifted.op == lift::Opcode::NotEqual && in.guard != none) {
                in.guard = none;
                in.imm = 0;
                f_.insts[id].guard = none;
                f_.insts[id].imm = 0;
            }
            rewrite(in, [&](std::uint32_t v) { return copied(v); });
            if (in.guard != none) in.guard = copied(in.guard);
            if (in.state != none) in.state = state_with(in.state, [&](std::uint32_t v) { return copied(v); });
            const auto made = static_cast<std::uint32_t>(f_.insts.size());
            f_.insts.push_back(std::move(in));
            f_.blocks[e_].insts.push_back(made);
            copy_[id] = made;
        }
        std::erase_if(f_.blocks[h_].insts, [&](std::uint32_t id) { return f_.insts[id].op == Op::Const; });
        // The edges: P's goes to E, and E's join H's.
        std::replace(f_.blocks[from_block].succs.begin(), f_.blocks[from_block].succs.end(), h_, e_);
        remove_edge_target(f_, from_block, h_);
        const auto succs = f_.blocks[e_].succs;
        for (const auto s : succs) {
            std::uint32_t k = 0;
            while (f_.blocks[s].preds[k] != h_) ++k;
            f_.blocks[s].preds.push_back(e_);
            for (const auto id : f_.blocks[s].insts) {
                auto& phi = f_.insts[id];
                if (phi.op != Op::Phi) break;
                std::vector<std::uint32_t> inputs(f_.extras.begin() + phi.extra, f_.extras.begin() + phi.extra + phi.count);
                inputs.push_back(copied(inputs[k]));
                phi.extra = static_cast<std::uint32_t>(f_.extras.size());
                phi.count = static_cast<std::uint32_t>(inputs.size());
                f_.extras.insert(f_.extras.end(), inputs.begin(), inputs.end());
            }
        }
        defined_.resize(f_.insts.size(), 0);
    }

    // The value of H's `v` at the start of `block`: a phi where the two copies
    // meet, else what the immediate dominator ends with.
    std::uint32_t at_start(std::uint32_t v, std::uint32_t block) {
        for (auto b = block;; b = idom_[b]) {
            if (b != block) {
                if (b == h_) return v;
                if (b == e_) return copied(v);
            }
            if (!joins_[b]) continue;
            const auto [it, fresh] = phi_.try_emplace({v, b}, none);
            if (!fresh) return it->second;
            Inst phi;
            phi.op = Op::Phi;
            phi.type = f_.insts[v].type;
            phi.origin_block = f_.blocks[b].origin_block;
            phi.origin_function = f_.blocks[b].origin_function;
            it->second = static_cast<std::uint32_t>(f_.insts.size());
            f_.insts.push_back(std::move(phi));
            open_.emplace_back(it->second, v, b);
            return it->second;
        }
    }

    std::uint32_t at_end(std::uint32_t v, std::uint32_t block) {
        if (block == h_) return v;
        if (block == e_) return copied(v);
        return at_start(v, block);
    }

    void repair() {
        const Cfg cfg(f_);
        idom_ = cfg.idom;
        // The iterated dominance frontier of H and E.
        const auto n = static_cast<std::uint32_t>(f_.blocks.size());
        joins_.assign(n, 0);
        std::vector<std::vector<std::uint32_t>> frontier(n);
        for (const auto b : cfg.rpo) {
            if (f_.blocks[b].preds.size() < 2) continue;
            for (const auto p : f_.blocks[b].preds) {
                if (!cfg.reachable(p)) continue;
                for (auto x = p; x != idom_[b] && x != cfg.root; x = idom_[x]) frontier[x].push_back(b);
            }
        }
        std::vector<std::uint32_t> work{h_, e_};
        while (!work.empty()) {
            const auto x = work.back();
            work.pop_back();
            for (const auto b : frontier[x]) {
                if (joins_[b]) continue;
                joins_[b] = 1;
                work.push_back(b);
            }
        }
        const auto ours = [&](std::uint32_t v) { return v < defined_.size() && defined_[v] != 0; };
        // A value of H is read only where H, E or a block that joins the two
        // dominates: the rest of the function is not looked at.
        std::vector<std::uint8_t> below(n, 0);
        for (const auto b : cfg.rpo) {
            below[b] = b == h_ || b == e_ || joins_[b] || (b != cfg.root && idom_[b] < n && below[idom_[b]]) ? 1 : 0;
        }
        // Whether a state names a value of H, asked once: 1 no, 2 yes.
        std::vector<std::uint8_t> asked(f_.states.size(), 0);
        const auto names = [&](std::uint32_t s) {
            if (asked[s] != 0) return asked[s] == 2;
            const auto& state = f_.states[s];
            bool found = (state.blocks != none && ours(state.blocks)) || (state.kernel_steps != none && ours(state.kernel_steps));
            for (std::size_t k = 0; k < state.slots.size() && !found; ++k) {
                found = state.slots[k].kind == StateSlot::Kind::Value && ours(static_cast<std::uint32_t>(state.slots[k].value));
            }
            for (std::size_t k = 0; k < state.flags.size() && !found; ++k) {
                found = state.flags[k].kind == StateFlag::Kind::Value && ours(state.flags[k].value);
            }
            asked[s] = found ? 2 : 1;
            return found;
        };
        // E and H define their own: what meets at H itself is what its phis are for.
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> states;  // (state, block)
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!cfg.reachable(b) || b == e_) continue;
            if (!below[b]) continue;
            for (const auto id : f_.blocks[b].insts) {
                if (f_.insts[id].op == Op::Phi) {
                    const auto extra = f_.insts[id].extra;
                    for (std::uint32_t k = 0, count = f_.insts[id].count; k < count; ++k) {
                        const auto v = f_.extras[extra + k];
                        const auto p = f_.blocks[b].preds[k];
                        if (!ours(v) || !cfg.reachable(p)) continue;
                        const auto now = at_end(v, p);
                        f_.extras[extra + k] = now;
                    }
                    continue;
                }
                if (b == h_) continue;
                bool reads = false;
                for_each_operand(f_, f_.insts[id], [&](std::uint32_t v) { reads = reads || ours(v); });
                for (auto s = f_.insts[id].state; s != none && !reads; s = f_.states[s].caller) {
                    reads = s < asked.size() && names(s);
                }
                if (!reads) continue;
                const auto value = [&](std::uint32_t v) { return ours(v) ? at_start(v, b) : v; };
                auto in = f_.insts[id];
                rewrite(in, value);
                if (in.state != none) {
                    const auto [it, fresh] = states.try_emplace({in.state, b}, none);
                    if (fresh) it->second = state_with(in.state, value);
                    in.state = it->second;
                }
                f_.insts[id] = std::move(in);
            }
        }
        // The phis' operands, which can ask for more phis.
        for (std::size_t k = 0; k < open_.size(); ++k) {
            const auto [phi, v, b] = open_[k];
            std::vector<std::uint32_t> inputs;
            const auto preds = f_.blocks[b].preds;
            for (const auto p : preds) inputs.push_back(cfg.reachable(p) ? at_end(v, p) : v);
            f_.insts[phi].extra = static_cast<std::uint32_t>(f_.extras.size());
            f_.insts[phi].count = static_cast<std::uint32_t>(inputs.size());
            f_.extras.insert(f_.extras.end(), inputs.begin(), inputs.end());
        }
        std::vector<std::vector<std::uint32_t>> made(n);
        for (const auto& [phi, v, b] : open_) made[b].push_back(phi);
        for (std::uint32_t b = 0; b < n; ++b) {
            f_.blocks[b].insts.insert(f_.blocks[b].insts.begin(), made[b].begin(), made[b].end());
        }
    }

    // With one predecessor left, H's phis have one operand each. None of them
    // is another phi of H: what comes round to H comes through a join.
    void drop_phis() {
        if (f_.blocks[h_].preds.size() != 1) return;
        Replacements replace(f_.insts.size());
        auto& insts = f_.blocks[h_].insts;
        std::size_t phis = 0;
        while (f_.insts[insts[phis]].op == Op::Phi) {
            replace.set(insts[phis], f_.extras[f_.insts[insts[phis]].extra]);
            ++phis;
        }
        insts.erase(insts.begin(), insts.begin() + static_cast<std::ptrdiff_t>(phis));
        replace.apply(f_);
    }
};

class Inversion : BlockCopy {
public:
    Inversion(Function& f, const Loop& loop, const std::vector<std::uint8_t>& single)
        : BlockCopy(f, loop.header, single), loop_(loop) {}

    // The blocks an inversion adds, for the loops around this one.
    std::uint32_t preheader = none;
    std::uint32_t entry_copy = none;

    bool run() {
        if (!suitable()) return false;
        // One value per phi from outside.
        preheader = make_preheader(f_, loop_);
        copy(preheader, none);
        entry_copy = e_;
        repair();
        drop_phis();
        return true;
    }

private:
    const Loop& loop_;

    bool suitable() const {
        const auto& head = f_.blocks[h_];
        if (head.entry != none || !head.image_start || head.succs.size() != 2) return false;
        const auto& branch = f_.insts[head.insts.back()];
        if (branch.op != Op::Branch || branch.operands[0] == none) return false;
        const bool first = loop_.in_body[head.succs[0]] != 0;
        const bool second = loop_.in_body[head.succs[1]] != 0;
        if (first == second) return false;
        const auto on = head.succs[first ? 0 : 1];
        if (on == h_ || f_.blocks[on].preds.size() != 1 || f_.blocks[on].entry != none) return false;
        std::size_t ops = 0;
        bool budget = false;
        for (const auto id : head.insts) {
            const auto& in = f_.insts[id];
            if (one_definition(id)) return false;
            if (in.op == Op::Phi) continue;
            if (!budget) {
                if (in.op != Op::Budget || in.state == none) return false;
                budget = true;
                continue;
            }
            if (id == head.insts.back()) break;
            if (!plain(in)) return false;
            if (in.op != Op::Const && ++ops > head_limit) return false;
        }
        return !table_shape(f_, loop_, branch);
    }
};

// --- Branch threading ---------------------------------------------------------------------------------

constexpr std::size_t thread_limit = 6;    // ops of a block worth a second copy
constexpr std::uint64_t thread_copies = 24;  // copies in one function

// A block that joins paths and then branches on what one of them has decided
// (`a && b`, the 0, 1 or 2 of a comparison) sends that path on to the
// successor it will take: the path gets a copy of the block, whose branch is
// then on a constant.
class Threading : BlockCopy {
public:
    Threading(Function& f, std::uint32_t block, const std::vector<std::uint8_t>& single) : BlockCopy(f, block, single) {}

    // Copies the block for its first predecessor that decides its branch.
    bool run(const Cfg& cfg) {
        const auto& block = f_.blocks[h_];
        if (block.entry != none || block.preds.size() < 2 || block.succs.size() != 2 || !cfg.reachable(h_)) return false;
        const auto& branch = f_.insts[block.insts.back()];
        if (branch.op != Op::Branch || branch.operands[0] == none || f_.insts[block.insts.front()].op != Op::Phi) return false;
        std::size_t ops = 0;
        for (const auto id : block.insts) {
            const auto& in = f_.insts[id];
            if (id == block.insts.back()) break;
            if (one_definition(id) || (in.op != Op::Phi && !plain(in))) return false;
            if (in.op != Op::Phi && in.op != Op::Const && in.op != Op::CounterAdd && ++ops > thread_limit) return false;
        }
        // A copy of a loop's head would be a second way in, and one of a
        // latch a second way round.
        for (const auto s : block.succs) {
            if (cfg.dominates(s, h_) || s == h_) return false;
        }
        for (const auto p : block.preds) {
            if (!cfg.reachable(p) || cfg.dominates(h_, p)) return false;
        }
        for (std::uint32_t k = 0; k < block.preds.size(); ++k) {
            const auto p = block.preds[k];
            if (std::count(block.preds.begin(), block.preds.end(), p) != 1) continue;
            if (!known(branch.operands[0], k, 0)) continue;
            const auto home = cfg.idom[h_];
            if (home == cfg.root) return false;
            copy(p, home);
            repair();
            drop_phis();
            return true;
        }
        return false;
    }

private:
    // The value of `v` when the block is entered from predecessor `k`.
    std::optional<std::uint64_t> known(std::uint32_t v, std::uint32_t k, unsigned depth) const {
        const auto& in = f_.insts[v];
        if (in.op == Op::Const) return in.imm;
        if (depth > thread_limit) return std::nullopt;
        const auto& insts = f_.blocks[h_].insts;
        if (in.op != Op::Phi && in.op != Op::Lift && in.op != Op::Mask) return std::nullopt;
        if (std::find(insts.begin(), insts.end(), v) == insts.end()) return std::nullopt;
        if (in.op == Op::Phi) {
            const auto& input = f_.insts[f_.extras[in.extra + k]];
            return input.op == Op::Const ? std::optional(input.imm) : std::nullopt;
        }
        const auto a = known(in.operands[0], k, depth + 1);
        if (!a) return std::nullopt;
        if (in.op == Op::Mask) return in.imm >= 64 ? *a : *a & ((std::uint64_t{1} << in.imm) - 1);
        if (lift::float_opcode(in.lifted.op)) return std::nullopt;
        const auto b = in.operands[1] == none ? std::optional<std::uint64_t>(0) : known(in.operands[1], k, depth + 1);
        if (!b) return std::nullopt;
        bool failed = false;
        const auto result = lift::evaluate(in.lifted, *a, *b, failed);
        return failed ? std::nullopt : std::optional(result);
    }
};

} // namespace

bool invert_loops(Function& f, Counts& counts) {
    auto loops = find_loops(f, Cfg(f));
    if (loops.empty()) return false;
    const auto single = single_definitions(f);
    bool any = false;
    // The innermost first. An inversion adds blocks and moves no other loop's
    // header: the loops around it have the new blocks too.
    for (std::size_t k = 0; k < loops.size(); ++k) {
        const auto h = loops[k].header;
        Inversion inversion(f, loops[k], single);
        if (!inversion.run()) continue;
        ++counts["loop.inverted"];
        any = true;
        for (std::size_t other = k + 1; other < loops.size(); ++other) {
            auto& loop = loops[other];
            loop.in_body.resize(f.blocks.size(), 0);
            if (!loop.in_body[h]) continue;
            for (const auto b : {inversion.preheader, inversion.entry_copy}) {
                if (loop.in_body[b]) continue;
                loop.in_body[b] = 1;
                loop.body.push_back(b);
            }
        }
    }
    return any;
}

bool merge_blocks(Function& f, Counts& counts) {
    const auto movable = [&](const Block& block) {
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            if (id == block.insts.back()) return in.op == Op::Jump || in.op == Op::Branch;
            const bool pure = in.op == Op::Const || in.op == Op::RunConst || in.op == Op::Mask || in.op == Op::Select ||
                              in.op == Op::CounterAdd || (in.op == Op::Lift && (in.flags & Checked) == 0);
            if (!pure || in.state != none) return false;
        }
        return false;
    };
    std::uint64_t merged = 0;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        if (b != 0 && f.blocks[b].preds.empty() && f.blocks[b].entry == none) continue;
        while (f.blocks[b].succs.size() == 1) {
            const auto next = f.blocks[b].succs[0];
            auto& into = f.blocks[b];
            auto& from = f.blocks[next];
            if (next == b || into.preheader || from.preheader || from.entry != none || from.preds.size() != 1 ||
                f.insts[into.insts.back()].op != Op::Jump || into.cold != from.cold) {
                break;
            }
            // A second execution of the same image block keeps its start (V5).
            if (from.image_start && from.origin_block == into.origin_block && from.origin_function == into.origin_function) break;
            if (!movable(from)) break;
            into.insts.pop_back();
            into.insts.insert(into.insts.end(), from.insts.begin(), from.insts.end());
            into.succs = std::move(from.succs);
            for (const auto s : into.succs) std::replace(f.blocks[s].preds.begin(), f.blocks[s].preds.end(), next, b);
            from.succs.clear();
            from.preds.clear();
            from.insts.clear();
            ++merged;
        }
    }
    if (merged != 0) {
        counts["merge.block"] += merged;
        remove_unreachable(f);
    }
    return merged != 0;
}

bool imply_tests(Function& f, Counts& counts) {
    std::uint64_t implied = 0;
    const auto blocks = f.blocks.size();
    for (std::uint32_t b = 0; b < blocks; ++b) {
        const auto preds = f.blocks[b].preds;
        if (preds.size() < 2) continue;
        for (std::uint32_t k = 0; k < preds.size(); ++k) {
            // The branches that decided the way here, up a line of blocks.
            auto to = b;
            auto at = preds[k];
            for (unsigned steps = 0; steps < 8; ++steps) {
                if (f.blocks[at].insts.empty()) break;
                const auto& branch = f.insts[f.blocks[at].insts.back()];
                const auto& succs = f.blocks[at].succs;
                if (branch.op == Op::Branch && branch.operands[0] != none && succs.size() == 2 && succs[0] != succs[1]) {
                    const auto test = branch.operands[0];
                    const std::uint64_t bit = succs[0] == to ? 1 : 0;
                    const auto phis = f.blocks[b].insts;
                    std::uint32_t constant = none;
                    for (const auto id : phis) {
                        if (f.insts[id].op != Op::Phi) break;
                        if (f.extras[f.insts[id].extra + k] != test || f.insts[test].op == Op::Const) continue;
                        if (constant == none) {
                            Inst in = f.insts[test];
                            in.origin_block = f.blocks[preds[k]].origin_block;
                            in.origin_function = f.blocks[preds[k]].origin_function;
                            in.guard = none;
                            in.state = none;
                            in.flags = 0;
                            in.extra = in.count = 0;
                            make_constant(in, bit);
                            constant = static_cast<std::uint32_t>(f.insts.size());
                            f.insts.push_back(std::move(in));
                            auto& home = f.blocks[preds[k]].insts;
                            home.insert(home.end() - 1, constant);
                        }
                        f.extras[f.insts[id].extra + k] = constant;
                        ++implied;
                    }
                }
                if (f.blocks[at].preds.size() != 1 || f.blocks[at].entry != none) break;
                to = at;
                at = f.blocks[at].preds[0];
            }
        }
    }
    if (implied != 0) counts["imply.test"] += implied;
    return implied != 0;
}

bool thread_branches(Function& f, Counts& counts) {
    // Most functions have no candidate: nothing is computed for them.
    const auto candidate = [&](std::uint32_t b) {
        const auto& block = f.blocks[b];
        if (block.preds.size() < 2 || block.succs.size() != 2 || f.insts[block.insts.front()].op != Op::Phi) return false;
        for (const auto id : block.insts) {
            const auto& phi = f.insts[id];
            if (phi.op != Op::Phi) break;
            for (std::uint32_t k = 0; k < phi.count; ++k) {
                if (f.insts[f.extras[phi.extra + k]].op == Op::Const) return true;
            }
        }
        return false;
    };
    std::optional<Cfg> cfg;
    std::vector<std::uint8_t> single;
    std::uint64_t copies = 0;
    const auto blocks = static_cast<std::uint32_t>(f.blocks.size());
    for (std::uint32_t b = 0; b < blocks; ++b) {
        while (copies < thread_copies && candidate(b)) {
            if (!cfg) cfg.emplace(f);
            if (single.empty()) single = single_definitions(f);
            if (!Threading(f, b, single).run(*cfg)) break;
            cfg.reset();
            ++copies;
        }
    }
    if (copies != 0) counts["thread.branch"] += copies;
    return copies != 0;
}

} // namespace neura::nvm::tier3::detail
