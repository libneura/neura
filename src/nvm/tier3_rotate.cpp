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
// What the code motion moved in front of the loop then stands before the first
// test. In a loop that may end at once, a search, the pure values of P that only
// the loop reads move on, between E and B: an entry that ends at its first test
// does not pay for them.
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
// Tests split in one function: each adds a block.
constexpr std::uint64_t split_limit = 256;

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
    if (state.tag != none) visit(state.tag);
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
            // The storage width of an access (V16), which names no check once its bounds are proved.
            if (in.op == Op::LoadElement || in.op == Op::StoreElement) {
                const auto width = in.operands[2];
                if (f.insts[width].op == Op::LoadStorage && places.block[width] != b) marked[width] = 1;
            }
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

// Gives one predecessor P of block H a copy E of H, for any number of blocks, and then puts the values these blocks
// define right where the two meet.
class BlockCopy {
public:
    BlockCopy(Function& f, const std::vector<std::uint8_t>& single) : f_(f), single_(single) {}

protected:
    struct Copy {
        std::uint32_t h = none;
        std::uint32_t e = none;
        std::map<std::uint32_t, std::uint32_t> values;  // H's values: what E has for them
        std::vector<std::uint32_t> joins;               // sorted: the blocks where a value of H and its copy can meet
        bool drop = false;                              // H has one predecessor left: its phis go

        std::uint32_t copied(std::uint32_t v) const {
            const auto found = values.find(v);
            return found == values.end() ? v : found->second;
        }
    };

    Function& f_;
    const std::vector<std::uint8_t>& single_;
    std::vector<Copy> copies_;
    std::vector<std::uint32_t> owner_;  // by value: the copy whose H defines it, or none
    std::vector<std::uint32_t> idom_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> phi_;  // (value, block)
    std::map<std::uint32_t, std::uint32_t> dropped_;  // the phis that go: their one operand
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

    std::uint32_t owner(std::uint32_t v) const { return v < owner_.size() ? owner_[v] : none; }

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
            // Only the innermost state's count is read. Two paths to a call
            // have two counts of their callers: a phi of them would be a
            // second counter beside the one the generated code runs with.
            if (s != state && next.blocks != none) {
                differs = differs || owner(next.blocks) != none;
                next.blocks = none;
            }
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

    // Copies `h` for its predecessor `from_block` and returns the copy. What
    // reads h's values is right only after `repair`, which does every copy
    // made until then. H's constants go to `constants`, a block that dominates
    // H and E, or to E when it is none (E then dominates H).
    std::uint32_t copy(std::uint32_t h, std::uint32_t from_block, std::uint32_t constants) {
        const auto e = static_cast<std::uint32_t>(f_.blocks.size());
        const auto index = static_cast<std::uint32_t>(copies_.size());
        auto& made_copy = copies_.emplace_back();
        made_copy.h = h;
        made_copy.e = e;
        const auto copied = [&](std::uint32_t v) { return made_copy.copied(v); };
        {
            Block block;
            const auto& head = f_.blocks[h];
            block.origin_block = head.origin_block;
            block.origin_function = head.origin_function;
            block.loop_depth = std::min(head.loop_depth, f_.blocks[from_block].loop_depth);
            block.image_start = head.image_start;
            block.cold = head.cold;
            block.succs = head.succs;
            block.preds = {from_block};
            f_.blocks.push_back(std::move(block));
        }
        owner_.resize(f_.insts.size(), none);
        std::uint32_t from = 0;
        while (f_.blocks[h].preds[from] != from_block) ++from;
        const auto insts = f_.blocks[h].insts;
        for (const auto id : insts) {
            if (f_.insts[id].op == Op::Const) {
                // One copy will do.
                auto& home = f_.blocks[constants == none ? e : constants].insts;
                home.insert(constants == none ? home.end() : home.end() - 1, id);
                continue;
            }
            owner_[id] = index;
            if (f_.insts[id].op == Op::Phi) {
                made_copy.values[id] = f_.extras[f_.insts[id].extra + from];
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
            rewrite(in, copied);
            if (in.guard != none) in.guard = copied(in.guard);
            if (in.state != none) in.state = state_with(in.state, copied);
            const auto made = static_cast<std::uint32_t>(f_.insts.size());
            f_.insts.push_back(std::move(in));
            f_.blocks[e].insts.push_back(made);
            made_copy.values[id] = made;
        }
        std::erase_if(f_.blocks[h].insts, [&](std::uint32_t id) { return f_.insts[id].op == Op::Const; });
        // The edges: P's goes to E, and E's join H's.
        std::replace(f_.blocks[from_block].succs.begin(), f_.blocks[from_block].succs.end(), h, e);
        remove_edge_target(f_, from_block, h);
        const auto succs = f_.blocks[e].succs;
        for (const auto s : succs) {
            std::uint32_t k = 0;
            while (f_.blocks[s].preds[k] != h) ++k;
            f_.blocks[s].preds.push_back(e);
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
        return e;
    }

    // The value of `v` in `block`, for a value of a copied block:
    // a phi where the two copies meet, else what the immediate dominator ends
    // with. What a copy has for `v` can be another copied block's value, and is
    // then looked for from the copy on. A value of another block is itself.
    std::uint32_t value_in(std::uint32_t v, std::uint32_t block) {
        if (owner(v) == none) return v;
        const auto* c = &copies_[owner(v)];
        for (auto b = block;; b = idom_[b]) {
            if (b == c->h) return in_head(*c, v);
            if (b == c->e) {
                v = c->copied(v);
                if (owner(v) == none) return v;
                c = &copies_[owner(v)];
                if (b == c->h) return in_head(*c, v);
            }
            if (!std::binary_search(c->joins.begin(), c->joins.end(), b)) continue;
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

    // With one predecessor left, H's phis have one operand each, which is
    // their value. None of them is another phi of H: what comes round to H
    // comes through a join.
    std::uint32_t in_head(const Copy& c, std::uint32_t v) {
        if (!c.drop || f_.insts[v].op != Op::Phi) return v;
        if (const auto found = dropped_.find(v); found != dropped_.end()) {
            if (found->second == none) throw std::logic_error("tier 3: a copied block's phi reads itself");
            return found->second;
        }
        dropped_[v] = none;
        const auto value = value_in(f_.extras[f_.insts[v].extra], f_.blocks[c.h].preds[0]);
        dropped_[v] = value;
        return value;
    }

    // Puts the values of every copied block right, in one walk over the
    // function: each op and each state is rewritten at most once per block.
    void repair() {
        if (copies_.empty()) return;
        const Cfg cfg(f_);
        idom_ = cfg.idom;
        const auto n = static_cast<std::uint32_t>(f_.blocks.size());
        std::vector<std::vector<std::uint32_t>> frontier(n);
        for (const auto b : cfg.rpo) {
            if (f_.blocks[b].preds.size() < 2) continue;
            for (const auto p : f_.blocks[b].preds) {
                if (!cfg.reachable(p)) continue;
                for (auto x = p; x != idom_[b] && x != cfg.root; x = idom_[x]) {
                    if (frontier[x].empty() || frontier[x].back() != b) frontier[x].push_back(b);
                }
            }
        }
        // The iterated dominance frontier of H and E, for each copy.
        std::vector<std::uint32_t> joined(n, none);
        std::vector<std::uint32_t> work;
        for (std::uint32_t k = 0; k < copies_.size(); ++k) {
            auto& c = copies_[k];
            c.drop = f_.blocks[c.h].preds.size() == 1;
            work = {c.h, c.e};
            while (!work.empty()) {
                const auto x = work.back();
                work.pop_back();
                for (const auto b : frontier[x]) {
                    if (joined[b] == k) continue;
                    joined[b] = k;
                    c.joins.push_back(b);
                    work.push_back(b);
                }
            }
            std::sort(c.joins.begin(), c.joins.end());
        }
        // Whether a state names a value of a copied block, asked once: 1 no, 2 yes.
        std::vector<std::uint8_t> asked(f_.states.size(), 0);
        const auto names = [&](std::uint32_t s) {
            if (asked[s] != 0) return asked[s] == 2;
            const auto& state = f_.states[s];
            const auto ours = [&](std::uint32_t v) { return owner(v) != none; };
            bool found = (state.blocks != none && ours(state.blocks)) || (state.kernel_steps != none && ours(state.kernel_steps)) ||
                         (state.tag != none && ours(state.tag));
            for (std::size_t k = 0; k < state.slots.size() && !found; ++k) {
                found = state.slots[k].kind == StateSlot::Kind::Value && ours(static_cast<std::uint32_t>(state.slots[k].value));
            }
            for (std::size_t k = 0; k < state.flags.size() && !found; ++k) {
                found = state.flags[k].kind == StateFlag::Kind::Value && ours(state.flags[k].value);
            }
            asked[s] = found ? 2 : 1;
            return found;
        };
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> states;  // (state, block)
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!cfg.reachable(b)) continue;
            for (const auto id : f_.blocks[b].insts) {
                if (f_.insts[id].op == Op::Phi) {
                    const auto extra = f_.insts[id].extra;
                    for (std::uint32_t k = 0, count = f_.insts[id].count; k < count; ++k) {
                        const auto p = f_.blocks[b].preds[k];
                        if (!cfg.reachable(p)) continue;
                        const auto now = value_in(f_.extras[extra + k], p);
                        f_.extras[extra + k] = now;
                    }
                    continue;
                }
                bool reads = f_.insts[id].guard != none && owner(f_.insts[id].guard) != none;
                for_each_operand(f_, f_.insts[id], [&](std::uint32_t v) { reads = reads || owner(v) != none; });
                for (auto s = f_.insts[id].state; s != none && !reads; s = f_.states[s].caller) {
                    reads = s < asked.size() && names(s);
                }
                if (!reads) continue;
                const auto value = [&](std::uint32_t v) { return value_in(v, b); };
                auto in = f_.insts[id];
                rewrite(in, value);
                // A proof stays one definition (V10) unless it was a phi that goes.
                if (in.guard != none && owner(in.guard) != none) in.guard = in_head(copies_[owner(in.guard)], in.guard);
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
            for (const auto p : f_.blocks[b].preds) inputs.push_back(cfg.reachable(p) ? value_in(v, p) : v);
            f_.insts[phi].extra = static_cast<std::uint32_t>(f_.extras.size());
            f_.insts[phi].count = static_cast<std::uint32_t>(inputs.size());
            f_.extras.insert(f_.extras.end(), inputs.begin(), inputs.end());
        }
        for (const auto& c : copies_) {
            if (c.drop) std::erase_if(f_.blocks[c.h].insts, [&](std::uint32_t id) { return f_.insts[id].op == Op::Phi; });
        }
        std::vector<std::vector<std::uint32_t>> made(n);
        for (const auto& [phi, v, b] : open_) made[b].push_back(phi);
        for (std::uint32_t b = 0; b < n; ++b) {
            f_.blocks[b].insts.insert(f_.blocks[b].insts.begin(), made[b].begin(), made[b].end());
        }
        copies_.clear();
    }
};

class Inversion : BlockCopy {
public:
    using BlockCopy::BlockCopy;
    using BlockCopy::repair;

    // The blocks the last inversion added, for the loops around it.
    std::uint32_t preheader = none;
    std::uint32_t entry_copy = none;

    bool run(const Loop& loop) {
        if (!suitable(loop)) return false;
        // One value per phi from outside.
        preheader = make_preheader(f_, loop);
        entry_copy = copy(loop.header, preheader, none);
        return true;
    }

private:
    bool suitable(const Loop& loop) const {
        const auto h = loop.header;
        const auto& head = f_.blocks[h];
        if (head.entry != none || !head.image_start || head.succs.size() != 2) return false;
        const auto& branch = f_.insts[head.insts.back()];
        if (branch.op != Op::Branch || branch.operands[0] == none) return false;
        const bool first = loop.in_body[head.succs[0]] != 0;
        const bool second = loop.in_body[head.succs[1]] != 0;
        if (first == second) return false;
        const auto on = head.succs[first ? 0 : 1];
        if (on == h || f_.blocks[on].preds.size() != 1 || f_.blocks[on].entry != none) return false;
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
        return !table_shape(f_, loop, branch);
    }
};

// --- Branch threading ---------------------------------------------------------------------------------

constexpr std::size_t thread_limit = 6;    // ops of a block worth a second copy
constexpr std::uint64_t thread_copies = 24;  // copies in one function
// Limit the search to short arms of small dispatches.
constexpr std::size_t thread_tags = 8;
constexpr unsigned thread_path = 24;

// Give fold_control the selector known at the end of this block. In
// particular, leave the choice of dispatch exit to the second table,
// which may number its exits differently or share an implementation.
void set_selector(Function& f, std::uint32_t block, std::uint64_t bits) {
    auto& insts = f.blocks[block].insts;
    const auto id = insts.back();
    auto constant = f.insts[id];
    make_constant(constant, bits);
    constant.type = f.insts[id].op == Op::Dispatch ? ValueType{Type::Int, 64} : ValueType{Type::Int, 1};
    const auto index = static_cast<std::uint32_t>(f.insts.size());
    f.insts.push_back(std::move(constant));
    insts.insert(insts.end() - 1, index);
    f.insts[id].operands[0] = index;
}

// A block that joins paths and then branches on what one of them has decided
// (`a && b`, the 0, 1 or 2 of a comparison) sends that path on to the
// successor it will take: the path gets a copy of the block, whose branch is
// then on a constant. Where a branch on something else stands between the join
// and the decided one, the path gets a copy of that branch's block first: the
// block behind it then joins two paths itself.
class Threading : BlockCopy {
public:
    Threading(Function& f, std::uint32_t block, const std::vector<std::uint8_t>& single) : BlockCopy(f, single), h_(block) {}

    // Copies the block for its first predecessor that decides its branch, or
    // the one of a successor.
    bool run(const Cfg& cfg) {
        const auto& block = f_.blocks[h_];
        if (block.preds.size() < 2 || f_.insts[block.insts.front()].op != Op::Phi || !small(cfg, h_)) return false;
        if (f_.insts[block.insts.back()].op == Op::Dispatch) return run_dispatch(cfg);
        for (const auto p : block.preds) {
            if (!cfg.reachable(p) || cfg.dominates(h_, p)) return false;
        }
        const auto test = f_.insts[block.insts.back()].operands[0];
        std::vector<std::uint32_t> behind;
        for (const auto s : block.succs) {
            if (f_.blocks[s].preds.size() == 1 && small(cfg, s)) behind.push_back(s);
        }
        for (std::uint32_t k = 0; k < block.preds.size(); ++k) {
            const auto p = block.preds[k];
            if (std::count(block.preds.begin(), block.preds.end(), p) != 1) continue;
            if (!known(test, k, h_, 0) && std::none_of(behind.begin(), behind.end(), [&](std::uint32_t s) {
                    return known(f_.insts[f_.blocks[s].insts.back()].operands[0], k, s, 0).has_value();
                })) {
                continue;
            }
            const auto home = cfg.idom[h_];
            if (home == cfg.root) return false;
            copy(h_, p, home);
            repair();
            return true;
        }
        return false;
    }

private:
    const std::uint32_t h_;

    // The same for a block that ends in a dispatch on the tag that an
    // earlier dispatch has selected the path by.
    bool run_dispatch(const Cfg& cfg) {
        const auto& block = f_.blocks[h_];
        for (const auto p : block.preds) {
            if (!cfg.reachable(p) || cfg.dominates(h_, p)) return false;
        }
        const auto home = cfg.idom[h_];
        if (home == cfg.root) return false;
        const auto word = f_.insts[block.insts.back()].operands[0];
        for (std::uint32_t k = 0; k < block.preds.size(); ++k) {
            const auto p = block.preds[k];
            if (std::count(block.preds.begin(), block.preds.end(), p) != 1) continue;
            const auto tag = incoming_tag(home, p, word);
            if (!tag) continue;
            // With two paths left the original block will lose its
            // phis. Check its remaining edge while both are in hand.
            std::optional<std::uint64_t> other;
            if (block.preds.size() == 2) other = incoming_tag(home, block.preds[1 - k], word);
            const auto e = copy(h_, p, home);
            repair();
            set_selector(f_, e, *tag);
            if (other) set_selector(f_, h_, *other);
            return true;
        }
        return false;
    }

    // Follow a single path back to the dominating dispatch on the exact
    // same SSA word. A fallback or an arm shared by two tags decides
    // nothing about the next table. There can be no other entry on the path.
    std::optional<std::uint64_t> incoming_tag(std::uint32_t home, std::uint32_t p, std::uint32_t word) const {
        const auto& prior = f_.blocks[home];
        const auto& dispatch = f_.insts[prior.insts.back()];
        if (dispatch.op != Op::Dispatch || dispatch.operands[0] != word) return {};
        const auto& table = f_.dispatch_tables[dispatch.imm];
        if (table.exits.size() > thread_tags || table.fallback >= prior.succs.size()) return {};
        for (unsigned depth = 0; depth < thread_path; ++depth) {
            const auto& block = f_.blocks[p];
            if (block.entry != none || block.preds.size() != 1) return {};
            const auto from = block.preds.front();
            if (from != home) {
                p = from;
                continue;
            }
            if (prior.succs[table.fallback] == p) return {};
            std::optional<std::uint64_t> tag;
            for (const auto& [key, exit] : table.exits) {
                if (exit >= prior.succs.size()) return {};
                if (prior.succs[exit] != p) continue;
                if (tag) return {};
                tag = key;
            }
            return tag;
        }
        return {};
    }

    // Whether block `b` ends in a branch, or in a small dispatch whose exits
    // are all different, and can have a second copy.
    bool small(const Cfg& cfg, std::uint32_t b) const {
        const auto& block = f_.blocks[b];
        if (block.entry != none || !cfg.reachable(b)) return false;
        const auto& branch = f_.insts[block.insts.back()];
        const bool dispatch = branch.op == Op::Dispatch && b == h_;
        if (branch.operands[0] == none || (!dispatch && (branch.op != Op::Branch || block.succs.size() != 2))) return false;
        if (dispatch && std::any_of(block.succs.begin(), block.succs.end(), [&](std::uint32_t s) {
                return std::count(block.succs.begin(), block.succs.end(), s) != 1;
            })) return false;
        std::size_t ops = 0;
        for (const auto id : block.insts) {
            const auto& in = f_.insts[id];
            if (id == block.insts.back()) break;
            if (one_definition(id) || (in.op != Op::Phi && !plain(in))) return false;
            if (in.op != Op::Phi && in.op != Op::Const && in.op != Op::CounterAdd && ++ops > thread_limit) return false;
        }
        // A copy of a loop's head would be a second way in, and one of a
        // latch a second way round.
        return std::none_of(block.succs.begin(), block.succs.end(),
                            [&](std::uint32_t s) { return s == b || cfg.dominates(s, b); });
    }

    // The value of `v` in `at`, the block or a successor that only it leads
    // to, when the block is entered from predecessor `k`.
    std::optional<std::uint64_t> known(std::uint32_t v, std::uint32_t k, std::uint32_t at, unsigned depth) const {
        const auto& in = f_.insts[v];
        if (in.op == Op::Const) return in.imm;
        if (depth > thread_limit) return std::nullopt;
        const auto within = [&](std::uint32_t b) {
            const auto& insts = f_.blocks[b].insts;
            return std::find(insts.begin(), insts.end(), v) != insts.end();
        };
        if (in.op != Op::Phi && in.op != Op::Lift && in.op != Op::Mask) return std::nullopt;
        // A phi's operands are those of the block's own predecessors.
        if (!within(h_) && (in.op == Op::Phi || !within(at))) return std::nullopt;
        if (in.op == Op::Phi) {
            const auto& input = f_.insts[f_.extras[in.extra + k]];
            return input.op == Op::Const ? std::optional(input.imm) : std::nullopt;
        }
        const auto a = known(in.operands[0], k, at, depth + 1);
        if (!a) return std::nullopt;
        if (in.op == Op::Mask) return in.imm >= 64 ? *a : *a & ((std::uint64_t{1} << in.imm) - 1);
        if (lift::float_opcode(in.lifted.op)) return std::nullopt;
        const auto b = in.operands[1] == none ? std::optional<std::uint64_t>(0) : known(in.operands[1], k, at, depth + 1);
        if (!b) return std::nullopt;
        bool failed = false;
        const auto result = lift::evaluate(in.lifted, *a, *b, failed);
        return failed ? std::nullopt : std::optional(result);
    }
};

// An earlier decision on the very same SSA value still holds along a
// single path. A successful non-null lookup proves just that the handle
// is nonzero, even across a call. It says nothing about its current fields.
std::optional<bool> prior_decision(const Function& f, std::uint32_t b) {
    const auto& branch = f.insts[f.blocks[b].insts.back()];
    const auto test = branch.operands[0];
    if (branch.op != Op::Branch || test == none) return {};
    const auto& condition = f.insts[test];
    const auto op = condition.lifted.op;
    auto handle = none;
    if (condition.op == Op::Lift && (op == lift::Opcode::Equal || op == lift::Opcode::NotEqual) &&
        condition.lifted.width == 64 && condition.operands[0] != none && condition.operands[1] != none) {
        const auto& right = f.insts[condition.operands[1]];
        if (right.op == Op::Const && right.imm == 0 && f.insts[condition.operands[0]].type.type == Type::Ref)
            handle = condition.operands[0];
    }
    for (unsigned depth = 0; depth < 10; ++depth) {
        const auto& block = f.blocks[b];
        if (handle != none) {
            for (const auto id : block.insts) {
                const auto& in = f.insts[id];
                if (in.operands[0] == handle &&
                    (in.op == Op::CheckNotNil || (in.op == Op::Lookup && in.imm == 0)))
                    return op == lift::Opcode::NotEqual;
            }
        }
        if (block.entry != none || block.preds.size() != 1) break;
        const auto& parent = f.blocks[block.preds.front()];
        if (parent.insts.empty()) break;
        const auto& earlier = f.insts[parent.insts.back()];
        if (earlier.op == Op::Branch && earlier.operands[0] == test &&
            parent.succs.size() == 2 && parent.succs[0] != parent.succs[1])
            return parent.succs[0] == b;
        b = block.preds.front();
    }
    return {};
}

} // namespace

namespace {

bool sinkable(const Inst& in) { return hoistable_pure(in) && !nearly_free(in); }

bool has_sinkable(const Function& f, std::uint32_t block) {
    return std::ranges::any_of(f.blocks[block].insts, [&](std::uint32_t id) { return sinkable(f.insts[id]); });
}

// Moves the pure values of an inverted loop's preheader that only the loop
// reads behind the first test, into a new block between E and B: an entry
// that ends at that test does not compute them. Only E enters the inverted
// loop. A block that this function made for a loop within is not in
// `loop.in_body`: what it reads stays, which costs time and is right.
bool sink_entry_values(Function& f, const Loop& loop, std::uint32_t preheader, std::uint32_t entry_copy) {
    // The values something outside the loop reads.
    std::vector<std::uint8_t> read(f.insts.size(), 0);
    const auto mark = [&](std::uint32_t v) { read[v] = 1; };
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.op == Op::Phi) {
                // Read at the end of the predecessor.
                for (std::uint32_t k = 0; k < in.count; ++k) {
                    const auto p = f.blocks[b].preds[k];
                    if (!loop.in_body[p] && !(p == entry_copy && loop.in_body[b])) mark(f.extras[in.extra + k]);
                }
                continue;
            }
            // The preheader's own ops are asked below, from its end.
            if (loop.in_body[b] || (b == preheader && sinkable(in))) continue;
            for_each_operand(f, in, mark);
            for_each_state_value(f, in.state, mark);
            if (in.guard != none) mark(in.guard);
        }
    }
    std::vector<std::uint32_t> stay;
    std::vector<std::uint32_t> go;
    auto& insts = f.blocks[preheader].insts;
    for (std::size_t k = insts.size(); k-- > 0;) {
        const auto& in = f.insts[insts[k]];
        if (sinkable(in) && !read[insts[k]]) {
            go.push_back(insts[k]);
            continue;
        }
        stay.push_back(insts[k]);
        if (sinkable(in)) for_each_operand(f, in, mark);
    }
    if (go.empty()) return false;
    insts.assign(stay.rbegin(), stay.rend());

    const auto made = static_cast<std::uint32_t>(f.blocks.size());
    auto& from = f.blocks[entry_copy];
    const auto to = loop.in_body[from.succs[0]] ? from.succs[0] : from.succs[1];
    Block block;
    block.origin_block = f.blocks[to].origin_block;
    block.origin_function = f.blocks[to].origin_function;
    block.loop_depth = from.loop_depth;
    block.cold = f.blocks[to].cold;
    block.succs = {to};
    block.preds = {entry_copy};
    std::replace(from.succs.begin(), from.succs.end(), to, made);
    std::replace(f.blocks[to].preds.begin(), f.blocks[to].preds.end(), entry_copy, made);
    Inst jump;
    jump.op = Op::Jump;
    jump.origin_block = block.origin_block;
    jump.origin_function = block.origin_function;
    block.insts.assign(go.rbegin(), go.rend());
    block.insts.push_back(static_cast<std::uint32_t>(f.insts.size()));
    f.insts.push_back(jump);
    f.blocks.push_back(std::move(block));
    return true;
}

} // namespace

bool invert_loops(Function& f, Counts& counts) {
    auto loops = find_loops(f, Cfg(f));
    if (loops.empty()) return false;
    const auto single = single_definitions(f);
    bool any = false;
    Inversion inversion(f, single);
    struct Inverted {
        std::size_t loop;
        std::uint32_t preheader;
        std::uint32_t entry_copy;
    };
    std::vector<Inverted> inverted;
    // Only a loop that may end at once is worth a block of its own for these
    // values. Asked now: an inversion changes the exits.
    std::vector<std::uint8_t> sinks(loops.size(), 0);
    {
        std::optional<Places> places;
        for (std::size_t k = 0; k < loops.size(); ++k) {
            const auto& loop = loops[k];
            for (const auto p : f.blocks[loop.header].preds) {
                if (loop.in_body[p] || !f.blocks[p].preheader || !has_sinkable(f, p)) continue;
                if (!places) places.emplace(f);
                sinks[k] = !ends_at_a_bound(f, loop, *places);
            }
        }
    }
    // The innermost first. An inversion adds blocks and moves no other loop's
    // header: the loops around it have the new blocks too.
    for (std::size_t k = 0; k < loops.size(); ++k) {
        const auto h = loops[k].header;
        if (!inversion.run(loops[k])) continue;
        ++counts["loop.inverted"];
        if (sinks[k]) inverted.push_back({k, inversion.preheader, inversion.entry_copy});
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
    // Once for all of them: a function can have many loops.
    inversion.repair();
    for (const auto& [k, preheader, entry_copy] : inverted) {
        loops[k].in_body.resize(f.blocks.size(), 0);
        if (sink_entry_values(f, loops[k], preheader, entry_copy)) ++counts["loop.sunk"];
    }
    return any;
}

bool merge_blocks(Function& f, Counts& counts) {
    const auto movable = [&](const Block& block) {
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            if (id == block.insts.back()) return in.op == Op::Jump || in.op == Op::Branch || in.op == Op::Dispatch;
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
    std::uint64_t branches = 0;
    for (std::uint32_t b = 0; b < blocks; ++b) {
        if (f.blocks[b].insts.empty()) continue;
        if (const auto bit = prior_decision(f, b)) {
            set_selector(f, b, *bit);
            ++branches;
        }
    }
    if (implied != 0) counts["imply.test"] += implied;
    if (branches != 0) counts["imply.branch"] += branches;
    return implied != 0 || branches != 0;
}

bool thread_branches(Function& f, Counts& counts) {
    // Most functions have no candidate: nothing is computed for them.
    const auto candidate = [&](std::uint32_t b) {
        const auto& block = f.blocks[b];
        if (block.preds.size() < 2 || f.insts[block.insts.front()].op != Op::Phi) return false;
        if (f.insts[block.insts.back()].op == Op::Dispatch)
            return block.preds.size() <= thread_tags && block.succs.size() <= thread_tags + 1;
        if (block.succs.size() != 2) return false;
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
    std::uint64_t copies = 0, dispatches = 0;
    const auto blocks = static_cast<std::uint32_t>(f.blocks.size());
    for (auto before = copies + 1; before != copies;) {
        before = copies;
        for (std::uint32_t b = 0; b < blocks; ++b) {
            while (copies < thread_copies && candidate(b)) {
                if (!cfg) cfg.emplace(f);
                if (single.empty()) single = single_definitions(f);
                const bool dispatch = f.insts[f.blocks[b].insts.back()].op == Op::Dispatch;
                if (!Threading(f, b, single).run(*cfg)) break;
                if (dispatch) ++dispatches;
                cfg.reset();
                ++copies;
            }
        }
    }
    if (copies != dispatches) counts["thread.branch"] += copies - dispatches;
    if (dispatches != 0) counts["thread.dispatch"] += dispatches;
    return copies != 0;
}

// `x < lo || x > hi` and `x >= lo && x <= hi` with constants lo <= hi are one comparison: x is between the two exactly
// when `x - lo`, modulo 2^width, is at most `hi - lo` as an unsigned word. Both tests become that one, where nothing
// else reads them. Late, so that no other pass has to know the form.
bool join_ranges(Function& f, Counts& counts) {
    using lift::Opcode;
    const auto kind_of = [&](std::uint32_t id) -> std::optional<Opcode> {
        const auto& in = f.insts[id];
        if (in.op != Op::Lift || (in.flags & Checked) != 0 || in.operands[0] == in.operands[1]) return std::nullopt;
        if (in.lifted.op != Opcode::And && in.lifted.op != Opcode::Or) return std::nullopt;
        return in.lifted.op;
    };
    const auto is_const = [&](std::uint32_t v) { return v != none && f.insts[v].op == Op::Const; };
    // `value op constant`, turned around where the constant comes first.
    struct Bound {
        std::uint32_t value = none;
        std::uint32_t constant = none;
        Opcode op = Opcode::Less;
    };
    const auto bound_of = [&](std::uint32_t id) -> std::optional<Bound> {
        const auto& in = f.insts[id];
        if (in.op != Op::Lift || (in.flags & Checked) != 0 || in.lifted.format != lift::FloatType::None) return std::nullopt;
        const auto mirrored = [](Opcode op) -> std::optional<Opcode> {
            switch (op) {
            case Opcode::Less: return Opcode::Greater;
            case Opcode::LessEqual: return Opcode::GreaterEqual;
            case Opcode::Greater: return Opcode::Less;
            case Opcode::GreaterEqual: return Opcode::LessEqual;
            default: return std::nullopt;
            }
        };
        const auto turned = mirrored(in.lifted.op);
        if (!turned) return std::nullopt;
        const bool left = is_const(in.operands[0]);
        if (left == is_const(in.operands[1])) return std::nullopt;
        const auto value = in.operands[left ? 1 : 0];
        // An unsigned comparison reads the whole word, the difference only the width.
        if (in.lifted.width == 0 || in.lifted.width > 64) return std::nullopt;
        for (const auto operand : {in.operands[0], in.operands[1]}) {
            const auto& type = f.insts[operand].type;
            if (type.type != Type::Int || type.width > in.lifted.width) return std::nullopt;
        }
        return Bound{value, in.operands[left ? 0 : 1], left ? *turned : in.lifted.op};
    };
    std::vector<std::uint32_t> uses;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> offsets;
    bool any = false;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        for (std::size_t at = 0; at < f.blocks[b].insts.size(); ++at) {
            const auto id = f.blocks[b].insts[at];
            const auto kind = kind_of(id);
            if (!kind) continue;
            const auto x = f.insts[id].operands[0];
            const auto y = f.insts[id].operands[1];
            const auto first = bound_of(x);
            const auto second = bound_of(y);
            if (!first || !second || first->value != second->value) continue;
            const auto& lifted = f.insts[x].lifted;
            if (lifted.width != f.insts[y].lifted.width || lifted.is_signed != f.insts[y].lifted.is_signed) continue;
            const unsigned w = lifted.width;
            const auto mask = lift::mask_of(w);
            // Words in the order of the comparison: a signed one with its sign bit turned over.
            const auto flip = lifted.is_signed ? std::uint64_t{1} << (w - 1) : 0;
            const bool either = *kind == Opcode::Or;
            std::optional<std::uint64_t> low, high;  // the ends of the range, both inside
            for (const auto& bound : {*first, *second}) {
                const auto c = (f.insts[bound.constant].imm & mask) ^ flip;
                const bool below = bound.op == Opcode::Less || bound.op == Opcode::LessEqual;
                const bool strict = bound.op == Opcode::Less || bound.op == Opcode::Greater;
                if (below == either) {
                    // || : x < c starts the range at c. && : x > c starts it after c.
                    const bool next = either ? !strict : strict;
                    if (next && c == mask) break;
                    low = c + (next ? 1 : 0);
                } else {
                    const bool before = either ? !strict : strict;
                    if (before && c == 0) break;
                    high = c - (before ? 1 : 0);
                }
            }
            if (!low || !high || *low > *high) continue;
            if (uses.empty()) {
                uses.assign(f.insts.size(), 0);
                for (const auto& block : f.blocks) {
                    for (const auto reader : block.insts) {
                        const auto& in = f.insts[reader];
                        for_each_operand(f, in, [&](std::uint32_t v) { ++uses[v]; });
                        for_each_state_value(f, in.state, [&](std::uint32_t v) { ++uses[v]; });
                        if (in.guard != none) ++uses[in.guard];
                    }
                }
            }
            if (uses[x] != 1 || uses[y] != 1) continue;

            const auto add = [&](Inst in) {
                in.origin_block = f.insts[id].origin_block;
                in.origin_function = f.insts[id].origin_function;
                const auto made = static_cast<std::uint32_t>(f.insts.size());
                f.insts.push_back(std::move(in));
                uses.push_back(1);
                auto& insts = f.blocks[b].insts;
                insts.insert(insts.begin() + static_cast<std::ptrdiff_t>(at), made);
                ++at;
                return made;
            };
            Inst constant;
            constant.op = Op::Const;
            constant.type = {Type::Int, static_cast<std::uint8_t>(w)};
            constant.imm = *low ^ flip;
            const auto start = constant.imm == 0 ? none : add(constant);
            constant.imm = *high - *low;
            const auto length = add(constant);
            auto offset = first->value;
            if (start != none) {
                Inst difference;
                difference.op = Op::Lift;
                difference.lifted.op = Opcode::SubtractWrapping;
                difference.lifted.width = static_cast<std::uint8_t>(w);
                difference.type = constant.type;
                difference.operands[0] = offset;
                difference.operands[1] = start;
                offset = add(difference);
            }
            auto& test = f.insts[id];
            test.lifted = {};
            test.lifted.op = either ? Opcode::Greater : Opcode::LessEqual;
            test.lifted.width = static_cast<std::uint8_t>(w);
            test.operands[0] = offset;
            test.operands[1] = length;
            ++counts["join.range"];
            any = true;

            // On the in-range edge of an unsigned test x >= lo, so
            // the difference we just made is also the checked x - lo.
            // Range analysis may already have made it wrapping.
            // Follow jumps through edge blocks, stopping at any join,
            // entry or branch. The other edge may still have to trap.
            const auto& block = f.blocks[b];
            if (flip || start == none || block.succs.size() != 2 || block.succs[0] == block.succs[1]) continue;
            const auto& branch = f.insts[block.insts.back()];
            if (branch.op != Op::Branch || branch.operands[0] != id) continue;
            auto inside = block.succs[either ? 1 : 0];
            while (inside != b) {
                const auto& next = f.blocks[inside];
                if (next.preds.size() != 1 || next.entry != none) break;
                for (const auto reader : next.insts) {
                    const auto& sub = f.insts[reader];
                    if (sub.op != Op::Lift || sub.lifted.is_signed || sub.lifted.format != lift::FloatType::None ||
                        sub.lifted.width != w || sub.type != constant.type || sub.operands[0] != first->value ||
                        !is_const(sub.operands[1]) || f.insts[sub.operands[1]].imm != *low) continue;
                    const bool checked = sub.lifted.op == Opcode::Subtract && sub.flags == Checked;
                    const bool wrapping = sub.lifted.op == Opcode::SubtractWrapping && sub.flags == 0 && sub.state == none;
                    if (checked || wrapping) offsets.emplace_back(reader, offset);
                }
                if (next.succs.size() != 1) break;
                inside = next.succs.front();
            }
        }
    }
    if (!offsets.empty()) {
        Replacements repl(f.insts.size());
        for (const auto& [from, to] : offsets) repl.set(from, to);
        repl.apply(f);
        for (auto& block : f.blocks)
            std::erase_if(block.insts, [&](auto id) { return repl.find(id) != id; });
        counts["reuse.range_offset"] += offsets.size();
    }
    if (any) remove_dead(f, counts);
    return any;
}

// A remainder `a % b` where `a / b` is at hand is `a - (a / b) * b`: one division for both. The processor's division
// takes many times what the product and the difference take; by a constant it saves the second reciprocal.
//
// Where the quotient comes first, it has made every check the remainder needs: b is not 0, and a signed a / -1 that
// overflows has failed. Where the remainder comes first, in the same block, the quotient moves in front of it and
// makes the remainder's check in the remainder's place, with its frame state. Signed, that holds only for a constant
// divisor other than -1: MIN % -1 is 0, where MIN / -1 fails.
//
// By a power of two both are shifts and masks and stay. Late: the ranges know a remainder's bounds, and not those of
// the difference.
bool share_divisions(Function& f, Counts& counts) {
    using lift::Opcode;
    const auto divides = [&](std::uint32_t id, Opcode op) {
        const auto& in = f.insts[id];
        if (in.op != Op::Lift || in.lifted.op != op || in.lifted.format != lift::FloatType::None) return false;
        const unsigned w = in.lifted.width;
        if (w == 0 || w > 64 || in.guard != none || in.type != ValueType{Type::Int, in.lifted.width}) return false;
        for (const auto operand : {in.operands[0], in.operands[1]}) {
            if (operand == none || f.insts[operand].type.type != Type::Int || f.insts[operand].type.width > w) return false;
        }
        const auto& by = f.insts[in.operands[1]];
        const auto bits = by.imm & lift::mask_of(w);
        return by.op != Op::Const || (bits & (bits - 1)) != 0;
    };
    std::vector<std::uint32_t> quotients, remainders;
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            if (divides(id, Opcode::Divide)) quotients.push_back(id);
            else if (divides(id, Opcode::Remainder)) remainders.push_back(id);
        }
    }
    if (quotients.empty() || remainders.empty()) return false;
    std::vector<std::uint8_t> proof(f.insts.size(), 0);
    for (const auto& in : f.insts) {
        if (in.guard != none) proof[in.guard] = 1;
    }
    const Cfg cfg(f);
    Places places(f);
    std::uint64_t shared = 0;
    for (const auto r : remainders) {
        if (proof[r]) continue;
        const auto b = places.block[r];
        const auto same = [&](std::uint32_t q) {
            const auto &x = f.insts[q], &y = f.insts[r];
            return x.operands[0] == y.operands[0] && x.operands[1] == y.operands[1] && x.lifted.width == y.lifted.width &&
                   x.lifted.is_signed == y.lifted.is_signed;
        };
        auto found = none;
        for (const auto q : quotients) {
            if (!same(q)) continue;
            const auto at = places.block[q];
            if (at == b ? places.position[q] < places.position[r] : cfg.dominates(at, b)) {
                found = q;
                break;
            }
        }
        if (found == none) {
            const auto& remainder = f.insts[r];
            const auto& by = f.insts[remainder.operands[1]];
            const auto mask = lift::mask_of(remainder.lifted.width);
            if (remainder.lifted.is_signed && (by.op != Op::Const || (by.imm & mask) == mask)) continue;
            const auto q = std::ranges::find_if(quotients, [&](auto id) { return same(id) && places.block[id] == b; });
            if (q == quotients.end() || proof[*q]) continue;
            found = *q;
            auto& quotient = f.insts[found];
            quotient.flags = remainder.flags;
            quotient.state = remainder.state;
            quotient.lifted.reason = remainder.lifted.reason;
            quotient.lifted.trap_exit = remainder.lifted.trap_exit;
            quotient.origin_block = remainder.origin_block;
            quotient.origin_function = remainder.origin_function;
            quotient.origin_seq = remainder.origin_seq;
            auto& insts = f.blocks[b].insts;
            std::erase(insts, found);
            insts.insert(std::ranges::find(insts, r), found);
        }
        Inst product;
        product.op = Op::Lift;
        product.lifted.op = Opcode::Multiply;
        product.lifted.width = f.insts[r].lifted.width;
        // Read with the operands' sign, the product lies between 0 and a and cannot overflow.
        product.lifted.is_signed = f.insts[r].lifted.is_signed;
        product.type = f.insts[r].type;
        product.operands[0] = found;
        product.operands[1] = f.insts[r].operands[1];
        product.origin_block = f.insts[r].origin_block;
        product.origin_function = f.insts[r].origin_function;
        const auto made = static_cast<std::uint32_t>(f.insts.size());
        f.insts.push_back(std::move(product));
        proof.push_back(0);
        auto& insts = f.blocks[b].insts;
        insts.insert(std::ranges::find(insts, r), made);
        auto& difference = f.insts[r];
        difference.lifted = {};
        difference.lifted.op = Opcode::SubtractWrapping;
        difference.lifted.width = f.insts[made].lifted.width;
        difference.operands[1] = made;
        difference.flags = static_cast<std::uint16_t>(difference.flags & ~Checked);
        difference.state = none;
        places = Places(f);
        ++shared;
    }
    if (shared != 0) counts["share.division"] += shared;
    return shared != 0;
}

// A branch on `x || y` or `x && y` whose operands are tests of their own, read by nothing else, becomes a branch on x
// and, in a new block, one on y:
//
//     b: x = ..; y = ..; branch (x || y) -> T, F
//
// becomes
//
//     b: x = ..; branch x -> T, n        n: y = ..; branch y -> T, F
//
// The native code then branches on each comparison's flags and holds none of them in a register. What the block does
// besides the test (its steps, states and effects) stays in b, before both; n has pure ops only, and it has what
// nothing but y reads.
//
// An operand of the other kind, the `y && z` of `x || (y && z)`, stays one test. Its first half would often decide
// nothing: y goes either way where `y && z` is always false, and the processor has one more branch to predict, which
// can cost more than the test saves.
//
// An edge that needs moves has more of them after the split. The machine code lays those that leave a loop behind it
// (Lowered::code_order in src/jit/tier3_lower.hpp); in the loop's middle they would cost more than the split saves.
bool split_tests(Function& f, Counts& counts) {
    const auto joined = [&](std::uint32_t b) -> std::uint32_t {
        const auto& block = f.blocks[b];
        if (block.insts.empty() || block.succs.size() != 2 || block.succs[0] == block.succs[1]) return none;
        const auto& branch = f.insts[block.insts.back()];
        if (branch.op != Op::Branch || branch.operands[0] == none) return none;
        const auto& test = f.insts[branch.operands[0]];
        if (test.op != Op::Lift || (test.flags & Checked) != 0 || test.operands[0] == test.operands[1]) return none;
        return test.lifted.op == lift::Opcode::And || test.lifted.op == lift::Opcode::Or ? branch.operands[0] : none;
    };
    // Most functions have no such branch: nothing is counted for them.
    const auto blocks = static_cast<std::uint32_t>(f.blocks.size());
    std::uint32_t first = 0;
    while (first < blocks && joined(first) == none) ++first;
    if (first == blocks) return false;

    std::vector<std::uint32_t> uses(f.insts.size(), 0);
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            for_each_operand(f, in, [&](std::uint32_t v) { ++uses[v]; });
            for_each_state_value(f, in.state, [&](std::uint32_t v) { ++uses[v]; });
            if (in.guard != none) ++uses[in.guard];
        }
    }
    const auto pure = [&](std::uint32_t id) {
        const auto& in = f.insts[id];
        return in.op == Op::Const || (in.op == Op::Lift && (in.flags & Checked) == 0 && in.state == none);
    };
    std::vector<std::uint32_t> moved_uses(f.insts.size(), 0);
    // For a block that branches on a part of a test: the test's kind.
    std::vector<std::optional<lift::Opcode>> part_of(f.blocks.size());
    std::uint64_t split = 0;
    // The blocks made here are looked at in their turn: `x || y || z` is a test within a test.
    for (auto b = first; b < f.blocks.size(); ++b) {
        while (split < split_limit) {
            const auto test = joined(b);
            if (test == none || uses[test] != 1) break;
            auto& insts = f.blocks[b].insts;
            if (std::find(insts.begin(), insts.end(), test) == insts.end()) break;
            const auto x = f.insts[test].operands[0];
            const auto y = f.insts[test].operands[1];
            const auto own = [&](std::uint32_t v) {
                return uses[v] == 1 && f.insts[v].op == Op::Lift && pure(v) &&
                       std::find(insts.begin(), insts.end(), v) != insts.end();
            };
            if (!own(x) || !own(y)) break;
            const auto kind = f.insts[test].lifted.op;
            if (part_of[b] && *part_of[b] != kind) break;
            part_of[b] = kind;
            part_of.push_back(kind);
            const bool either = kind == lift::Opcode::Or;

            const auto n = static_cast<std::uint32_t>(f.blocks.size());
            Block next;
            next.origin_block = f.blocks[b].origin_block;
            next.origin_function = f.blocks[b].origin_function;
            next.loop_depth = f.blocks[b].loop_depth;
            next.cold = f.blocks[b].cold;
            next.succs = f.blocks[b].succs;
            next.preds = {b};

            // From the end: an op goes along when each of its readers does.
            const auto old_branch = insts.back();
            std::vector<std::uint32_t> stay;
            std::vector<std::uint32_t> go;
            std::vector<std::uint32_t> touched{y};
            moved_uses[y] = 1;
            for (std::size_t i = insts.size() - 1; i-- > 0;) {
                const auto id = insts[i];
                if (id == test) continue;
                if (moved_uses[id] == 0 || moved_uses[id] != uses[id] || !pure(id)) {
                    stay.push_back(id);
                    continue;
                }
                go.push_back(id);
                for_each_operand(f, f.insts[id], [&](std::uint32_t v) {
                    ++moved_uses[v];
                    touched.push_back(v);
                });
                if (f.insts[id].guard != none) {
                    ++moved_uses[f.insts[id].guard];
                    touched.push_back(f.insts[id].guard);
                }
            }
            for (const auto v : touched) moved_uses[v] = 0;
            std::reverse(stay.begin(), stay.end());
            std::reverse(go.begin(), go.end());

            auto second = f.insts[old_branch];
            second.operands[0] = y;
            f.insts[old_branch].operands[0] = x;
            const auto new_branch = static_cast<std::uint32_t>(f.insts.size());
            f.insts.push_back(std::move(second));
            uses.push_back(0);
            moved_uses.push_back(0);
            stay.push_back(old_branch);
            go.push_back(new_branch);
            next.insts = std::move(go);
            f.blocks[b].insts = std::move(stay);

            // `both` keeps b's edge and gets one from n, with the same values; the other's edge now comes from n.
            const auto both = f.blocks[b].succs[either ? 0 : 1];
            const auto other = f.blocks[b].succs[either ? 1 : 0];
            f.blocks[b].succs[either ? 1 : 0] = n;
            std::replace(f.blocks[other].preds.begin(), f.blocks[other].preds.end(), b, n);
            std::uint32_t k = 0;
            while (f.blocks[both].preds[k] != b) ++k;
            f.blocks[both].preds.push_back(n);
            for (const auto id : f.blocks[both].insts) {
                auto& phi = f.insts[id];
                if (phi.op != Op::Phi) break;
                std::vector<std::uint32_t> inputs(f.extras.begin() + phi.extra, f.extras.begin() + phi.extra + phi.count);
                inputs.push_back(inputs[k]);
                ++uses[inputs[k]];
                phi.extra = static_cast<std::uint32_t>(f.extras.size());
                phi.count = static_cast<std::uint32_t>(inputs.size());
                f.extras.insert(f.extras.end(), inputs.begin(), inputs.end());
            }
            f.blocks.push_back(std::move(next));
            ++split;
        }
    }
    if (split != 0) counts["split.test"] += split;
    return split != 0;
}

} // namespace neura::nvm::tier3::detail
