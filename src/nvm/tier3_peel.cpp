#include "tier3_passes.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <stdexcept>

// Peeling: the first turn of a loop as its own copy in front of the loop
// (docs/runtime/NVM.md, "Execution tiers"). A frame state names what each
// slot holds, so a slot the loop writes on every turn has a phi of what it
// held before the loop and of a value the loop never changes: a constant, a
// value from outside, or an initialized flag, which is one from the first
// turn on. Those phis cost moves on every turn and end once a turn has run.
// Behind the copy, both of their inputs are that value and they are gone, and
// a check of the loop that the copy has already made is a repeated one, which
// value numbering removes.
//
// The copy runs the same instructions in the same order with the same frame
// states, step counts and checkpoints as the turn it stands for, so a run is
// the one it was before.
namespace neura::nvm::tier3::detail {

namespace {

// The largest loop copied, and the most a function grows, in instructions.
constexpr std::size_t kMaxLoop = 192;
constexpr std::size_t kMaxGrowth = 768;
constexpr std::size_t kNoSize = static_cast<std::size_t>(-1);

bool defined_in(const Function& f, const Places& places, const Loop& loop, std::uint32_t v) {
    const auto b = v < f.insts.size() && v < places.block.size() ? places.block[v] : none;
    return b != none && loop.in_body[b] != 0;
}

// Whether a phi of the loop head takes one value from every latch that the
// loop does not compute.
bool settles_after_a_turn(const Function& f, const Places& places, const Loop& loop) {
    const auto& head = f.blocks[loop.header];
    for (const auto id : head.insts) {
        const auto& phi = f.insts[id];
        if (phi.op != Op::Phi) break;
        std::uint32_t value = none;
        bool one = true;
        for (std::uint32_t k = 0; k < head.preds.size(); ++k) {
            if (!loop.in_body[head.preds[k]]) continue;
            const auto v = f.extras[phi.extra + k];
            one = one && (value == none || value == v);
            value = v;
        }
        if (!one || value == none || value == id) continue;
        if (f.insts[value].op == Op::Const || !defined_in(f, places, loop, value)) return true;
    }
    return false;
}

// The instructions of the loop, or kNoSize when it cannot be copied.
std::size_t loop_size(const Function& f, const Places& places, const Loop& loop) {
    std::size_t size = 0;
    for (const auto b : loop.body) {
        const auto& block = f.blocks[b];
        if (block.entry != none || (b == loop.header && block.cold)) return kNoSize;
        for (const auto id : block.insts) {
            const auto op = f.insts[id].op;
            if (op == Op::BudgetHeld || op == Op::LoopBound) return kNoSize;
            if (op != Op::Phi) ++size;
        }
    }
    // A pointer that leaves the loop would need a phi of pointers, and an
    // access behind the loop that rests on a check in it would have two.
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        if (loop.in_body[b]) continue;
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.guard != none && defined_in(f, places, loop, in.guard)) return kNoSize;
            bool pointer = false;
            for_each_operand(f, in, [&](std::uint32_t v) {
                pointer = pointer || (f.insts[v].type.type == Type::Ptr && defined_in(f, places, loop, v));
            });
            if (pointer) return kNoSize;
        }
    }
    return size;
}

// Rewrites a frame state and its callers with `map`, each new state once.
std::uint32_t copy_state(Function& f, std::uint32_t source, std::map<std::uint32_t, std::uint32_t>& made,
                         const std::function<std::uint32_t(std::uint32_t)>& map) {
    if (source == none) return none;
    if (const auto found = made.find(source); found != made.end()) return found->second;
    FrameState state = f.states[source];
    state.caller = copy_state(f, state.caller, made, map);
    if (state.blocks != none) state.blocks = map(state.blocks);
    if (state.kernel_steps != none) state.kernel_steps = map(state.kernel_steps);
    for (auto& slot : state.slots) {
        if (slot.kind != StateSlot::Kind::Value) continue;
        const auto v = map(static_cast<std::uint32_t>(slot.value));
        if (f.insts[v].op == Op::Const) slot = {StateSlot::Kind::Const, f.insts[v].imm};
        else slot.value = v;
    }
    for (auto& flag : state.flags) {
        if (flag.kind != StateFlag::Kind::Value) continue;
        const auto v = map(flag.value);
        if (f.insts[v].op == Op::Const && (f.insts[v].imm & 1U) != 0) flag = {StateFlag::Kind::One, 0};
        else flag.value = v;
    }
    const auto id = static_cast<std::uint32_t>(f.states.size());
    f.states.push_back(std::move(state));
    made.emplace(source, id);
    return id;
}

void peel(Function& f, const Loop& loop, const Places& places) {
    const auto head = loop.header;
    const auto preheader = make_preheader(f, loop);
    // The loop's constants serve the copy too, from in front of both: a
    // reader behind the loop would otherwise get a phi of two equal
    // constants, and what rests on the operand being one, such as the bounds
    // check of a component of an element, would not hold for it.
    for (const auto b : loop.body) {
        auto& insts = f.blocks[b].insts;
        const auto constant = [&](std::uint32_t id) { return f.insts[id].op == Op::Const; };
        auto& front = f.blocks[preheader].insts;
        const auto moved = std::stable_partition(insts.begin(), insts.end(), [&](std::uint32_t id) { return !constant(id); });
        front.insert(front.end() - 1, moved, insts.end());
        insts.erase(moved, insts.end());
    }
    const auto first_new = static_cast<std::uint32_t>(f.blocks.size());
    const auto old_insts = static_cast<std::uint32_t>(f.insts.size());

    // The copies: a block and an instruction of the loop to its copy, a phi
    // of the head to what the loop starts with.
    std::map<std::uint32_t, std::uint32_t> block_copy, value_copy;
    for (const auto b : loop.body) {
        block_copy[b] = static_cast<std::uint32_t>(first_new + block_copy.size());
        for (const auto id : f.blocks[b].insts) {
            if (b == head && f.insts[id].op == Op::Phi) value_copy[id] = entry_operand(f, loop, id);
        }
    }
    std::uint32_t next = old_insts;
    for (const auto b : loop.body) {
        for (const auto id : f.blocks[b].insts) {
            if (!value_copy.contains(id)) value_copy[id] = next++;
        }
    }
    const auto map = [&](std::uint32_t v) {
        const auto found = value_copy.find(v);
        return found == value_copy.end() ? v : found->second;
    };

    f.insts.resize(next);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> copied;  // (instruction, its copy)
    for (const auto b : loop.body) {
        Block block = f.blocks[b];
        block.insts.clear();
        block.preds.clear();
        for (const auto id : f.blocks[b].insts) {
            const auto to = value_copy.at(id);
            if (to < old_insts) continue;  // a phi of the head
            block.insts.push_back(to);
            copied.emplace_back(id, to);
        }
        if (b == head) block.preds.push_back(preheader);
        else for (const auto p : f.blocks[b].preds) block.preds.push_back(block_copy.at(p));
        // The copy's back edges go on into the loop.
        for (auto& s : block.succs) {
            if (s != head && loop.in_body[s]) s = block_copy.at(s);
        }
        if (block.loop_depth != 0) --block.loop_depth;
        f.blocks.push_back(std::move(block));
    }
    for (const auto& [id, to] : copied) {
        Inst in = f.insts[id];
        for (auto& operand : in.operands) {
            if (operand != none) operand = map(operand);
        }
        if (in.count != 0) {
            const auto from = in.extra;
            in.extra = static_cast<std::uint32_t>(f.extras.size());
            for (std::uint32_t i = 0; i < in.count; ++i) f.extras.push_back(f.extras[from + i]);
            for_each_operand_position(in, [&](unsigned position) {
                if (position < operand_slots) return;
                auto& v = f.extras[in.extra + position - operand_slots];
                if (v != none) v = map(v);
            });
        }
        if (in.guard != none) in.guard = map(in.guard);
        f.insts[to] = std::move(in);
    }
    std::map<std::uint32_t, std::uint32_t> states;
    for (const auto& [id, to] : copied) {
        if (f.insts[to].state != none) f.insts[to].state = copy_state(f, f.insts[to].state, states, map);
    }

    // The preheader enters the copy, and the copy's latches the loop. Every
    // entry still passes through the preheader, whose guards cover both.
    std::replace(f.blocks[preheader].succs.begin(), f.blocks[preheader].succs.end(), head, block_copy.at(head));
    const auto old_preds = f.blocks[head].preds;
    std::vector<std::uint32_t> preds;
    for (const auto p : old_preds) {
        if (p != preheader) preds.push_back(block_copy.at(p));
    }
    for (const auto p : old_preds) {
        if (p != preheader) preds.push_back(p);
    }
    for (const auto id : f.blocks[head].insts) {
        if (f.insts[id].op != Op::Phi) break;
        std::vector<std::uint32_t> back;
        for (std::size_t k = 0; k < old_preds.size(); ++k) {
            if (old_preds[k] != preheader) back.push_back(f.extras[f.insts[id].extra + k]);
        }
        f.insts[id].extra = static_cast<std::uint32_t>(f.extras.size());
        f.insts[id].count = static_cast<std::uint32_t>(2 * back.size());
        for (const auto v : back) f.extras.push_back(map(v));
        for (const auto v : back) f.extras.push_back(v);
    }
    f.blocks[head].preds = std::move(preds);

    // Each edge out of the loop has a copy, with the copies' values.
    for (std::uint32_t b = 0; b < first_new; ++b) {
        if (b < loop.in_body.size() && loop.in_body[b]) continue;
        const auto before = f.blocks[b].preds;
        std::vector<std::size_t> exits;
        for (std::size_t k = 0; k < before.size(); ++k) {
            if (before[k] < loop.in_body.size() && loop.in_body[before[k]]) exits.push_back(k);
        }
        if (exits.empty()) continue;
        for (const auto k : exits) f.blocks[b].preds.push_back(block_copy.at(before[k]));
        for (const auto id : f.blocks[b].insts) {
            if (f.insts[id].op != Op::Phi) break;
            const auto old = f.insts[id].extra;
            const auto extra = static_cast<std::uint32_t>(f.extras.size());
            for (std::size_t k = 0; k < before.size(); ++k) f.extras.push_back(f.extras[old + k]);
            for (const auto k : exits) f.extras.push_back(map(f.extras[old + k]));
            f.insts[id].extra = extra;
            f.insts[id].count = static_cast<std::uint32_t>(before.size() + exits.size());
        }
    }

    // A value of the loop read behind it is now the loop's or the copy's:
    // the one that reaches the reader, through phis where both do.
    const auto in_loop = [&](std::uint32_t b) { return b < loop.in_body.size() && loop.in_body[b] != 0; };
    const auto from_loop = [&](std::uint32_t v) { return defined_in(f, places, loop, v) && f.insts[v].op != Op::Const; };
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> at_start;  // (value, block)
    std::function<std::uint32_t(std::uint32_t, std::uint32_t)> reaching;
    const auto at_end = [&](std::uint32_t v, std::uint32_t b) {
        if (in_loop(b)) return v;
        if (b >= first_new) return map(v);
        return reaching(v, b);
    };
    reaching = [&](std::uint32_t v, std::uint32_t b) -> std::uint32_t {
        // Through the blocks with one predecessor to a join or the loop.
        std::vector<std::uint32_t> passed;
        std::uint32_t value = none;
        while (value == none) {
            if (const auto found = at_start.find({v, b}); found != at_start.end()) {
                value = found->second;
                break;
            }
            const auto& before = f.blocks[b].preds;
            if (before.empty()) throw std::logic_error("tier 3: a value of a peeled loop reaches a block without it");
            if (before.size() == 1) {
                passed.push_back(b);
                const auto p = before[0];
                if (in_loop(p)) value = v;
                else if (p >= first_new) value = map(v);
                else b = p;
                continue;
            }
            Inst phi;
            phi.op = Op::Phi;
            phi.type = f.insts[v].type;
            phi.origin_block = f.blocks[b].origin_block;
            phi.origin_function = f.blocks[b].origin_function;
            value = static_cast<std::uint32_t>(f.insts.size());
            f.insts.push_back(phi);
            at_start[{v, b}] = value;
            f.blocks[b].insts.insert(f.blocks[b].insts.begin(), value);
            std::vector<std::uint32_t> inputs;
            for (const auto p : std::vector<std::uint32_t>(before)) inputs.push_back(at_end(v, p));
            f.insts[value].extra = static_cast<std::uint32_t>(f.extras.size());
            f.insts[value].count = static_cast<std::uint32_t>(inputs.size());
            f.extras.insert(f.extras.end(), inputs.begin(), inputs.end());
        }
        for (const auto p : passed) at_start[{v, p}] = value;
        return value;
    };
    for (std::uint32_t b = 0; b < first_new; ++b) {
        if (in_loop(b)) continue;
        std::map<std::uint32_t, std::uint32_t> rewritten;  // states, for the readers in this block
        const auto here = [&](std::uint32_t v) { return from_loop(v) ? reaching(v, b) : v; };
        for (const auto id : std::vector<std::uint32_t>(f.blocks[b].insts)) {
            if (f.insts[id].op == Op::Phi) {
                for (std::uint32_t k = 0; k < f.insts[id].count; ++k) {
                    const auto p = f.blocks[b].preds[k];
                    const auto v = f.extras[f.insts[id].extra + k];
                    if (in_loop(p) || p >= first_new || !from_loop(v)) continue;
                    const auto now = at_end(v, p);
                    f.extras[f.insts[id].extra + k] = now;
                }
                continue;
            }
            std::vector<std::pair<unsigned, std::uint32_t>> reads;
            for_each_operand_position(f.insts[id], [&](unsigned position) {
                const auto v = operand_value(f, f.insts[id], position);
                if (v != none && from_loop(v)) reads.emplace_back(position, v);
            });
            for (const auto& [position, v] : reads) {
                const auto now = here(v);
                if (position < operand_slots) f.insts[id].operands[position] = now;
                else f.extras[f.insts[id].extra + position - operand_slots] = now;
            }
            if (f.insts[id].state == none) continue;
            bool named = false;
            for_each_state_value(f, f.insts[id].state, [&](std::uint32_t v) { named = named || from_loop(v); });
            if (named) {
                const auto state = copy_state(f, f.insts[id].state, rewritten, here);
                f.insts[id].state = state;
            }
        }
    }
}

} // namespace

bool peel_loops(Function& f, Counts& counts) {
    bool changed = false;
    std::size_t growth = 0;
    // The heads that were looked at; a head keeps its number, since a peel
    // only adds blocks.
    std::vector<std::uint32_t> seen;
    for (bool again = true; again;) {
        again = false;
        const Cfg cfg(f);
        const auto loops = find_loops(f, cfg);
        const Places places(f);
        for (const auto& loop : loops) {
            if (std::find(seen.begin(), seen.end(), loop.header) != seen.end()) continue;
            seen.push_back(loop.header);
            // Innermost loops only: a copy holds no loop.
            const bool innermost = std::none_of(loops.begin(), loops.end(), [&](const Loop& other) {
                return other.header != loop.header && loop.in_body[other.header];
            });
            if (!innermost || !settles_after_a_turn(f, places, loop)) continue;
            const auto size = loop_size(f, places, loop);
            if (size == kNoSize || size > kMaxLoop || growth + size > kMaxGrowth) continue;
            peel(f, loop, places);
            growth += size;
            ++counts["peel.loop"];
            changed = again = true;
            break;  // the graph is another one
        }
    }
    // A join behind a loop that no second value reaches has a phi of one
    // value: a check and the access it covers name the same index again.
    if (changed) copy_phis(f, counts);
    return changed;
}

} // namespace neura::nvm::tier3::detail
