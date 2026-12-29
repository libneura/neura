// Counted loops that run their turns against a bound in place of a Budget
// (docs/runtime/NVM.md, "Steps and checks").
//
// A loop head H starts with a Budget, which every turn pays for: a load, an
// addition and a compare. Where the loop counts i up by one and goes on
// while i < n (or i <= n), the number of turns that fit the room is known
// when the loop is entered, so the test of the room can be made once for
// many turns:
//
//     H:  i = phi(...), b = phi(entry: i's entry value, back: b')
//         ...the head's other instructions...
//         branch i < b -> HT, X
//     HT: budgetheld C; jump T
//     X:  budget C (the head's, with its state); c = i < n (the loop's test)
//         l = loopbound C, i, n
//         branch c -> XT, the loop's exit
//     XT: jump T
//     T:  b' = phi(HT: b, XT: l)
//         ...the loop goes on as it did...
//
// The first arrival finds b = i and goes to X, as does every arrival once i
// has reached the bound. X is the head's Budget and test as they were: a
// run that enters the loop, leaves it, or runs out of room, does so there,
// at the head's state, with the counts of tier 0; an entry of the program at
// the head still meets a Budget before it runs a block. LoopBound gives the
// bound below which the turns that follow fit the room the Budget left, so
// the turns that take HT need no test of the room: BudgetHeld states what
// they would have tested, and the interpreter of the IR checks it.
//
// What it costs: a run of the loop passes X at least twice, on its way in and
// on its way out, where it passed the head's Budget once a turn. A loop of a
// few turns is slower for it, and nothing in the IR says how many turns a
// loop takes, so the pass is off unless asked for (Function::loop_bounds;
// docs/runtime/NVM.md has the measurements).
//
// What the bound rests on, and the verifier checks again (V13): between two
// arrivals at X the bound does not change and i grows by one a turn; and
// nothing in the loop but its CounterAdds moves C, the kernel steps or the
// room. A loop with a call, a helper, an inline kernel, an allocation or a
// second checkpoint is left as it is.

#include "tier3_passes.hpp"

#include <algorithm>

namespace neura::nvm::tier3::detail {

// The ops a chunked loop may not hold: they move C other than by a
// CounterAdd, charge steps that are not in C, change the room, or start a
// run of their own. The verifier's rule V13 has the same list.
bool leaves_chunk(Op op) {
    switch (op) {
    case Op::Budget:
    case Op::BudgetHeld:
    case Op::LoopBound:
    case Op::EntryCounter:
    case Op::StateCall:
    case Op::WriteBack:
    case Op::Helper:
    case Op::Call:
    case Op::ResultWord:
    case Op::Return:
    case Op::Leave:
    case Op::Deopt:
    case Op::Dispatch:
    case Op::AllocObject:
    case Op::Append:
    case Op::TextRun:
    case Op::RunCounter:
    case Op::TextKernel:
    case Op::PureKernel:
    case Op::FastOp: return true;
    default: return false;
    }
}

namespace {

struct Candidate {
    std::uint32_t head = none;
    std::uint32_t budget = none;
    std::uint32_t branch = none;
    std::uint32_t test = none;
    std::uint32_t counter = none;
    std::uint32_t limit = none;
};

bool counted(const Function& f, const Places& places, const std::vector<Loop>& loops, const Loop& loop, Candidate& out) {
    const auto h = loop.header;
    const auto& head = f.blocks[h];
    for (const auto& other : loops) {
        if (other.header != h && loop.in_body[other.header]) return false;
    }
    // The head: its Budget first, no effect and no step of its own, and a
    // branch on the loop's test.
    std::uint32_t budget = none;
    for (const auto id : head.insts) {
        const auto& in = f.insts[id];
        if (in.op == Op::Phi) continue;
        if (budget == none) {
            if (in.op != Op::Budget || in.state == none) return false;
            budget = id;
            continue;
        }
        if (is_effect(in) || in.op == Op::CounterAdd || leaves_chunk(in.op)) return false;
    }
    if (budget == none || head.succs.size() != 2) return false;
    const auto& branch = f.insts[head.insts.back()];
    if (branch.op != Op::Branch) return false;
    const auto test = branch.operands[0];
    if (test == none || places.block[test] != h) return false;
    const auto& compare = f.insts[test];
    if (compare.op != Op::Lift || (compare.lifted.op != lift::Opcode::Less && compare.lifted.op != lift::Opcode::LessEqual)) {
        return false;
    }
    const auto width = compare.lifted.width;
    if (width == 0 || width > 64) return false;
    const auto counter = compare.operands[0];
    const auto limit = compare.operands[1];
    if (counter == none || limit == none) return false;
    const auto& i = f.insts[counter];
    if (i.op != Op::Phi || places.block[counter] != h || i.type.type != Type::Int || i.type.width != width) return false;
    const auto& n = f.insts[limit];
    if (n.type.type != Type::Int || n.type.width > width) return false;
    // The limit does not change in the loop.
    if (n.op != Op::Const && (places.block[limit] == none || loop.in_body[places.block[limit]])) return false;
    // The loop goes on at the first successor, which only the head reaches,
    // and ends at the second.
    const auto on = head.succs[0];
    const auto off = head.succs[1];
    if (!loop.in_body[on] || loop.in_body[off] || on == h) return false;
    if (f.blocks[on].preds.size() != 1) return false;
    for (const auto id : f.blocks[on].insts) {
        if (f.insts[id].op == Op::Phi) return false;
    }
    // Every turn adds one to the counter. With <=, a turn can run with the
    // counter at the limit, and the limit can be the type's last value: the
    // addition must then be the checked one of the test's order, which
    // leaves the loop where a wrapping one would start the count again.
    for (std::uint32_t k = 0; k < head.preds.size(); ++k) {
        if (!loop.in_body[head.preds[k]]) continue;
        const auto next = f.extras[i.extra + k];
        const auto& add = f.insts[next];
        if (add.op != Op::Lift || add.operands[0] != counter || add.operands[1] == none || add.lifted.width != width) return false;
        const auto& one = f.insts[add.operands[1]];
        if (one.op != Op::Const || one.imm != 1) return false;
        if (compare.lifted.op == lift::Opcode::Less) {
            if (add.lifted.op != lift::Opcode::Add && add.lifted.op != lift::Opcode::AddWrapping) return false;
        } else if (add.lifted.op != lift::Opcode::Add || (add.flags & Checked) == 0 ||
                   add.lifted.is_signed != compare.lifted.is_signed) {
            return false;
        }
    }
    // Nothing in the loop but its CounterAdds moves C, K or the room.
    for (const auto b : loop.body) {
        for (const auto id : f.blocks[b].insts) {
            if (id != budget && leaves_chunk(f.insts[id].op)) return false;
        }
    }
    out = {h, budget, head.insts.back(), test, counter, limit};
    return true;
}

std::uint32_t new_block(Function& f, std::uint32_t like) {
    Block block;
    block.origin_block = f.blocks[like].origin_block;
    block.origin_function = f.blocks[like].origin_function;
    block.loop_depth = f.blocks[like].loop_depth;
    block.first_turn = f.blocks[like].first_turn;
    f.blocks.push_back(std::move(block));
    return static_cast<std::uint32_t>(f.blocks.size() - 1);
}

std::uint32_t new_inst(Function& f, std::uint32_t block, Inst in) {
    in.origin_block = f.blocks[block].origin_block;
    in.origin_function = f.blocks[block].origin_function;
    f.insts.push_back(std::move(in));
    return static_cast<std::uint32_t>(f.insts.size() - 1);
}

std::uint32_t new_phi(Function& f, std::uint32_t block, ValueType type, const std::vector<std::uint32_t>& inputs) {
    Inst phi;
    phi.op = Op::Phi;
    phi.type = type;
    phi.extra = static_cast<std::uint32_t>(f.extras.size());
    phi.count = static_cast<std::uint32_t>(inputs.size());
    f.extras.insert(f.extras.end(), inputs.begin(), inputs.end());
    return new_inst(f, block, std::move(phi));
}

void chunk(Function& f, const Loop& loop, const Candidate& c, bool test_moves) {
    const auto h = c.head;
    const auto on = f.blocks[h].succs[0];
    const auto off = f.blocks[h].succs[1];
    const auto x = new_block(f, h);
    const auto ht = new_block(f, h);
    const auto xt = new_block(f, h);
    const auto type = f.insts[c.counter].type;
    const auto budget = f.insts[c.budget];
    const auto compare = f.insts[c.test];

    // X's LoopBound and the bound's two phis: the head's, which an entry
    // gives the counter itself, and the one that joins HT and XT.
    Inst bound;
    bound.op = Op::LoopBound;
    bound.type = type;
    bound.operands[0] = budget.operands[0];
    bound.operands[1] = budget.operands[1];
    bound.operands[2] = c.counter;
    bound.operands[3] = c.limit;
    bound.lifted.op = compare.lifted.op;
    bound.lifted.width = compare.lifted.width;
    bound.lifted.is_signed = compare.lifted.is_signed;
    const auto l = new_inst(f, x, std::move(bound));
    const auto joined = static_cast<std::uint32_t>(f.insts.size() + 1);
    std::vector<std::uint32_t> inputs;
    for (std::uint32_t k = 0; k < f.blocks[h].preds.size(); ++k) {
        inputs.push_back(loop.in_body[f.blocks[h].preds[k]] ? joined : f.extras[f.insts[c.counter].extra + k]);
    }
    const auto b = new_phi(f, h, type, inputs);
    [[maybe_unused]] const auto b2 = new_phi(f, on, type, {b, l});

    // The head: i < b in place of the loop's test.
    Inst below;
    below.op = Op::Lift;
    below.type = compare.type;
    below.operands[0] = c.counter;
    below.operands[1] = b;
    below.lifted.op = lift::Opcode::Less;
    below.lifted.width = compare.lifted.width;
    below.lifted.is_signed = compare.lifted.is_signed;
    const auto t = new_inst(f, h, std::move(below));
    Inst held;
    held.op = Op::BudgetHeld;
    held.operands[0] = budget.operands[0];
    held.operands[1] = budget.operands[1];
    const auto held_id = new_inst(f, ht, std::move(held));
    Inst jump;
    jump.op = Op::Jump;
    const auto jump_ht = new_inst(f, ht, jump);
    const auto jump_xt = new_inst(f, xt, jump);
    Inst branch;
    branch.op = Op::Branch;
    branch.operands[0] = c.test;
    const auto branch_x = new_inst(f, x, std::move(branch));

    auto& head = f.blocks[h].insts;
    head.erase(std::find(head.begin(), head.end(), c.budget));
    if (test_moves) head.erase(std::find(head.begin(), head.end(), c.test));
    head.insert(head.begin(), b);
    head.insert(head.end() - 1, t);
    f.insts[c.branch].operands[0] = t;
    f.blocks[x].insts = {c.budget};
    if (test_moves) f.blocks[x].insts.push_back(c.test);
    f.blocks[x].insts.push_back(l);
    f.blocks[x].insts.push_back(branch_x);
    f.blocks[ht].insts = {held_id, jump_ht};
    f.blocks[xt].insts = {jump_xt};
    f.blocks[on].insts.insert(f.blocks[on].insts.begin(), b2);

    f.blocks[h].succs = {ht, x};
    f.blocks[ht].preds = {h};
    f.blocks[ht].succs = {on};
    f.blocks[x].preds = {h};
    f.blocks[x].succs = {xt, off};
    f.blocks[xt].preds = {x};
    f.blocks[xt].succs = {on};
    f.blocks[on].preds = {ht, xt};
    std::replace(f.blocks[off].preds.begin(), f.blocks[off].preds.end(), h, x);
    // Twice a run of the loop, not once a turn: out of the loop's line.
    f.blocks[x].cold = true;
    f.blocks[xt].cold = true;
}

} // namespace

bool chunk_counted_loops(Function& f, Counts& counts) {
    if (!f.loop_bounds) return false;
    const Cfg cfg(f);
    const auto loops = find_loops(f, cfg);
    if (loops.empty()) return false;
    const Places places(f);
    // The loop's test moves to X when only the head's branch reads it.
    std::vector<std::uint32_t> uses(f.insts.size(), 0);
    for (const auto& block : f.blocks) {
        for (const auto id : block.insts) {
            for_each_operand(f, f.insts[id], [&](std::uint32_t v) { ++uses[v]; });
            if (f.insts[id].state != none) for_each_state_value(f, f.insts[id].state, [&](std::uint32_t v) { ++uses[v]; });
        }
    }
    bool changed = false;
    for (const auto& loop : loops) {
        Candidate candidate;
        if (!counted(f, places, loops, loop, candidate)) continue;
        chunk(f, loop, candidate, uses[candidate.test] == 1);
        ++counts["chunk.loop"];
        changed = true;
    }
    // The new blocks start and end runs: every P is counted again, and the
    // bounds get theirs.
    if (changed) compute_budgets(f);
    return changed;
}

} // namespace neura::nvm::tier3::detail
