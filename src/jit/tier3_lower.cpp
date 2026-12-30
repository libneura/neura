// The lowering of tier 3 (tier3_lower.hpp): IR to machine IR.
//
// - Blocks are laid out with the entry blocks first, then in reverse
//   postorder with every loop's blocks together. An edge from a block with
//   several successors to a block with several predecessors, and every edge
//   that repeats a successor, gets a block of its own, so that the moves on
//   the edge have a place.
// - Every IR value is one virtual register, except the block counter C,
//   which lives in r12: its values (EntryCounter 0, CounterAdd, and phis of
//   them) must form one chain, each the successor of the last, so that the
//   counter any instruction reads is the one r12 holds. A function where that
//   is not so is refused.
// - Constants are encoded as immediates where an instruction can take one,
//   and materialized only for the operands that need a register.
// - A check's frame state becomes the instruction's state uses: the values
//   its stub stores. A write-back's frame state becomes its uses.
// - A spill home (mir::Function::spill_home) is a slot of the physical frame
//   whose current value the virtual register is wherever it is live (see
//   assign_homes).
#include "nvm/tier3_kernels.hpp"
#include "jit/tier3_lower.hpp"
#include "jit/tier3_native.hpp"

#include "lift/evaluate.hpp"
#include "nvm/heap.hpp"
#include "nvm/tier3_passes.hpp"

#include <algorithm>
#include <bit>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <tuple>
#include <utility>

namespace neura::jit::native {
namespace {

namespace t3 = nvm::tier3;
using t3::Op;
using lift::Opcode;

constexpr std::uint64_t bit(unsigned r) { return std::uint64_t{1} << r; }
constexpr std::uint8_t rax = 0, rcx = 1, rdx = 2, rbx = 3, rbp = 5, rsi = 6, rdi = 7, r8 = 8, r9 = 9, r10 = 10,
                       r14 = 14;
constexpr std::uint64_t allocatable_gpr = bit(rax) | bit(rcx) | bit(rdx) | bit(rbx) | bit(rbp) | bit(rsi) | bit(rdi) |
                                          bit(r8) | bit(r9) | bit(r10) | bit(r14);
constexpr std::uint64_t allocatable_xmm = 0x7FFF;
// What a call into C++ destroys of the allocatable registers (System V).
constexpr std::uint64_t caller_saved_gpr =
    bit(rax) | bit(rcx) | bit(rdx) | bit(rsi) | bit(rdi) | bit(r8) | bit(r9) | bit(r10);

[[noreturn]] void refuse(const std::string& why) { throw LoweringError(why); }

bool is_float_op(Opcode op) { return lift::float_opcode(op); }

bool hardware_float(lift::FloatType type) {
    return type == lift::FloatType::Binary32 || type == lift::FloatType::Binary64;
}

bool is_compare(Opcode op) {
    switch (op) {
    case Opcode::Equal:
    case Opcode::NotEqual:
    case Opcode::Less:
    case Opcode::LessEqual:
    case Opcode::Greater:
    case Opcode::GreaterEqual: return true;
    default: return false;
    }
}

bool is_float_compare(Opcode op) {
    switch (op) {
    case Opcode::FloatEqual:
    case Opcode::FloatNotEqual:
    case Opcode::FloatLess:
    case Opcode::FloatLessEqual:
    case Opcode::FloatGreater:
    case Opcode::FloatGreaterEqual: return true;
    default: return false;
    }
}

// The blocks reachable from `roots`, in reverse postorder, and the natural
// loops among them, by header: the targets of retreating edges. `nests`
// gives, for a header with several retreating edges, the loops inside the
// whole one that share its header, innermost first: the shape of an outer
// loop that is entered at its inner loop's header.
struct Cfg {
    std::vector<std::uint32_t> rpo;
    std::vector<std::uint32_t> number;  // position in rpo; none: unreachable
    std::map<std::uint32_t, std::vector<std::uint8_t>> loops;
    std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> nests;
};

Cfg analyze(const t3::Function& f, const std::vector<std::uint32_t>& roots) {
    const auto nb = static_cast<std::uint32_t>(f.blocks.size());
    Cfg cfg;
    std::vector<std::uint8_t> state(nb, 0);
    std::vector<std::uint32_t> post;
    for (const auto root : roots) {
        if (root >= nb || state[root] != 0) continue;
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root, 0}};
        state[root] = 1;
        while (!stack.empty()) {
            auto& [b, next] = stack.back();
            const auto& succs = f.blocks[b].succs;
            if (next < succs.size()) {
                const auto s = succs[next++];
                if (s >= nb) refuse("a successor out of range");
                if (state[s] == 0) {
                    state[s] = 1;
                    stack.emplace_back(s, 0);
                }
                continue;
            }
            post.push_back(b);
            stack.pop_back();
        }
    }
    cfg.rpo.assign(post.rbegin(), post.rend());
    cfg.number.assign(nb, t3::none);
    for (std::uint32_t i = 0; i < cfg.rpo.size(); ++i) cfg.number[cfg.rpo[i]] = i;
    // The loop of one retreating edge u -> h, added to `body`.
    const auto add_loop = [&](std::vector<std::uint8_t>& body, std::uint32_t u, std::uint32_t h) {
        if (body.empty()) body.assign(nb, 0);
        body[h] = 1;
        std::vector<std::uint32_t> work;
        if (!body[u]) {
            body[u] = 1;
            work.push_back(u);
        }
        while (!work.empty()) {
            const auto x = work.back();
            work.pop_back();
            for (const auto p : f.blocks[x].preds) {
                if (cfg.number[p] == t3::none || body[p]) continue;
                body[p] = 1;
                work.push_back(p);
            }
        }
    };
    std::map<std::uint32_t, std::vector<std::uint32_t>> latches;
    for (const auto u : cfg.rpo) {
        for (const auto h : f.blocks[u].succs) {
            if (cfg.number[h] > cfg.number[u]) continue;
            add_loop(cfg.loops[h], u, h);
            latches[h].push_back(u);
        }
    }
    for (const auto& [h, sources] : latches) {
        if (sources.size() < 2) continue;
        // An edge on which a phi of the header keeps its own value belongs
        // to a loop inside the one that changes it: the edges that keep more
        // phis are the inner ones, and edges that keep equally many are one
        // loop.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> ranked;  // (phis kept, source)
        const auto& preds = f.blocks[h].preds;
        for (const auto u : sources) {
            const auto k = static_cast<std::uint32_t>(std::find(preds.begin(), preds.end(), u) - preds.begin());
            std::uint32_t kept = 0;
            for (const auto id : f.blocks[h].insts) {
                const auto& in = f.insts[id];
                if (in.op != Op::Phi) break;
                if (k < preds.size() && f.extras[in.extra + k] == id) ++kept;
            }
            ranked.emplace_back(kept, u);
        }
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::vector<std::vector<std::uint8_t>> nest;
        std::vector<std::uint8_t> body;
        for (std::size_t i = 0; i + 1 < ranked.size(); ++i) {
            add_loop(body, ranked[i].second, h);
            if (ranked[i + 1].first != ranked[i].first) nest.push_back(body);
        }
        if (!nest.empty()) cfg.nests.emplace(h, std::move(nest));
    }
    return cfg;
}

class Lowering {
public:
    Lowering(const t3::Function& f, const std::vector<std::uint32_t>& entries, std::uint32_t long_join_texts)
        : f_(f), entries_(entries), long_join_texts_(long_join_texts) {}

    Lowered run() {
        if (f_.blocks.empty() || f_.entries.empty()) refuse("a function without entries");
        count_uses();
        find_counters();
        layout();
        simplify_phis();
        decide_constants();
        build_blocks();
        for (const auto b : order_) lower_block(b);
        // The constants phis take on edges, made at the end of the edge's
        // predecessor so that they live only across the edge.
        for (std::uint32_t m = 0; m < edge_constants_.size(); ++m) {
            for (const auto& constant : edge_constants_[m]) {
                Step step;
                step.kind = Kind::Const;
                step.imm = constant.bits;
                current_ = m;
                emit(std::move(step)).defs.push_back(reg({constant.vreg, constant.cls}));
            }
        }
        for (std::uint32_t m = 0; m < edge_converts_.size(); ++m) {
            for (const auto& convert : edge_converts_[m]) {
                Step step;
                step.kind = Kind::Convert;
                step.width = convert.width;
                current_ = m;
                auto& inst = emit(std::move(step));
                inst.uses.push_back(reg(convert.from));
                inst.defs.push_back(reg(convert.to));
            }
        }
        for (std::uint32_t m = 0; m < edge_flags_.size(); ++m) {
            for (const auto& [v, slot] : edge_flags_[m]) {
                Step step;
                step.kind = Kind::EntryFlag;
                step.index = slot;
                current_ = m;
                emit(std::move(step)).defs.push_back(reg({v, mir::RegClass::Gpr}));
            }
        }
        check_counter();
        out_.function.allocatable_gpr = allocatable_gpr;
        out_.function.allocatable_xmm = allocatable_xmm;
        out_.function.vreg_count = static_cast<std::uint32_t>(out_.function.classes.size());
        assign_homes();
        defer_entry_state_loads();
        return std::move(out_);
    }

private:
    const t3::Function& f_;
    // The IR entries this unit's code has.
    const std::vector<std::uint32_t>& entries_;
    std::uint32_t long_join_texts_;
    Lowered out_;
    // The IR blocks of the unit, and the predecessors of each among them (by
    // index in Block::preds).
    std::vector<std::uint8_t> in_unit_;
    std::vector<std::vector<std::uint32_t>> unit_preds_;

    // Uses of each IR value, by operands, extras and frame states.
    std::vector<std::uint32_t> uses_;
    // The value's single user (when uses_ is 1).
    std::vector<std::uint32_t> user_;
    std::vector<std::uint8_t> counter_;
    // The IR block of each instruction.
    std::vector<std::uint32_t> block_of_;

    std::vector<std::uint32_t> order_;   // IR blocks in layout order
    std::vector<std::uint32_t> mir_of_;  // IR block -> machine block
    // By IR block and successor index: the machine block the edge enters.
    std::vector<std::vector<std::uint32_t>> edge_target_;
    std::vector<std::uint8_t> loop_head_;
    std::vector<std::vector<std::uint8_t>> loops_;  // by loop: which IR blocks are in it
    std::vector<std::uint8_t> in_loop_;

    // IR value -> the value it is in this unit: a phi whose inputs from the
    // unit's predecessors are one value (or itself) is that value.
    std::vector<std::uint32_t> canon_;
    // Values whose bits are known in this unit, and the bits.
    std::vector<std::uint8_t> known_;
    std::vector<std::uint64_t> known_value_;
    std::vector<std::uint8_t> fused_;      // compares a branch encodes
    std::vector<std::uint8_t> flag_kept_;  // entry flags made at their entry
    std::vector<std::uint8_t> needed_;     // constants some operand needs in a register
    std::vector<std::uint32_t> vreg_;      // IR value -> vreg (none: not yet)

    // ---- uses -------------------------------------------------------------

    // The image constant that a TextRun appends without its entry; none for
    // any other op.
    std::uint32_t literal_of(const t3::Inst& in) const {
        if (in.op != Op::TextRun || in.count != 2) return t3::none;
        const auto& text = f_.insts[f_.extras[in.extra + 1]];
        return text.op == Op::RunConst ? static_cast<std::uint32_t>(text.imm) : t3::none;
    }

    // Whether the end of a TextRun is the length of its own text, or that
    // length converted: a conversion that reports a failure keeps the value of
    // a length that fits, and a proven one has a length that fits.
    bool runs_to_length(const t3::Inst& in) const {
        auto end = in.operands[3];
        while (end != t3::none && f_.insts[end].op == Op::Lift &&
               f_.insts[end].lifted.op == lift::Opcode::ConvertInteger && f_.insts[end].type.type == t3::Type::Int) {
            end = f_.insts[end].operands[0];
        }
        return end != t3::none && f_.insts[end].op == Op::LoadLength &&
               f_.insts[end].operands[0] == f_.extras[in.extra + 1];
    }

    template <typename F>
    void for_each_value_use(const t3::Inst& in, F&& f) const {
        if (literal_of(in) != t3::none) {
            // The end and the text are in the code.
            for (unsigned k = 0; k < 3; ++k) {
                if (in.operands[k] != t3::none) f(in.operands[k]);
            }
            f(f_.extras[in.extra]);
            return;
        }
        for (const auto operand : in.operands) {
            if (operand != t3::none) f(operand);
        }
        if (in.op == Op::Phi || in.op == Op::StateCall || in.op == Op::Helper || in.op == Op::Call || in.op == Op::Select ||
            in.op == Op::AllocObject || in.op == Op::Append || in.op == Op::FastOp || in.op == Op::TextRun ||
            in.op == Op::PureKernel || in.op == Op::Return) {
            for (std::uint32_t i = 0; i < in.count; ++i) f(f_.extras[in.extra + i]);
        } else if (in.op == Op::Gather) {
            for (std::uint32_t i = 0; i < in.count; i += 2) f(f_.extras[in.extra + i]);
        }
    }

    // The slot and flag values a frame state names, at every level of its
    // chain (a deoptimization materializes the inlined frames too), K, and the
    // tag of a dispatch.
    template <typename F>
    void for_each_state_value(std::uint32_t s, F&& f) const {
        for (std::uint32_t depth = 0; s != t3::none; s = f_.states[s].caller) {
            if (s >= f_.states.size() || ++depth > 64) refuse("a frame state chain that does not end");
            const auto& state = f_.states[s];
            if (state.kernel_steps != t3::none) f(state.kernel_steps);
            if (state.tag != t3::none) f(state.tag);
            for (const auto& slot : state.slots) {
                if (slot.kind == t3::StateSlot::Kind::Value) f(static_cast<std::uint32_t>(slot.value));
            }
            for (const auto& flag : state.flags) {
                if (flag.kind == t3::StateFlag::Kind::Value) f(flag.value);
            }
        }
    }

    // The level of a frame state's chain that describes the physical frame.
    std::uint32_t physical(std::uint32_t s) const {
        for (std::uint32_t depth = 0; f_.states[s].caller != t3::none; ++depth) {
            if (depth > 64) refuse("a frame state chain that does not end");
            s = f_.states[s].caller;
        }
        return s;
    }

    void count_uses() {
        const auto n = f_.insts.size();
        uses_.assign(n, 0);
        user_.assign(n, t3::none);
        block_of_.assign(n, t3::none);
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            for (const auto id : f_.blocks[b].insts) {
                if (id >= n) refuse("an instruction out of range");
                block_of_[id] = b;
            }
        }
        const auto use = [&](std::uint32_t v, std::uint32_t by) {
            if (v >= n) refuse("an operand out of range");
            ++uses_[v];
            user_[v] = by;
        };
        for (std::uint32_t b = 0; b < f_.blocks.size(); ++b) {
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                for_each_value_use(in, [&](std::uint32_t v) { use(v, id); });
                if (in.state != t3::none) {
                    for_each_state_value(in.state, [&](std::uint32_t v) { use(v, id); });
                    use(f_.states[in.state].blocks, id);
                }
            }
        }
    }

    // ---- the counter C ----------------------------------------------------

    // The values of C: EntryCounter 0, the CounterAdds of C and the phis of
    // them (a greatest fixed point: every candidate stays unless one of its
    // inputs is not one). K (EntryCounter 1 and its CounterAdds) is an
    // ordinary value.
    void find_counters() {
        const auto n = f_.insts.size();
        counter_.assign(n, 0);
        std::vector<std::uint32_t> candidates;
        for (std::uint32_t id = 0; id < n; ++id) {
            const auto& in = f_.insts[id];
            // An instruction in no block is dead (the passes leave them).
            if (block_of_[id] == t3::none) continue;
            if ((in.op == Op::EntryCounter && in.imm == 0) || in.op == Op::CounterAdd || in.op == Op::RunCounter ||
                in.op == Op::Phi) {
                counter_[id] = 1;
                candidates.push_back(id);
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto id : candidates) {
                if (!counter_[id]) continue;
                const auto& in = f_.insts[id];
                bool keep = true;
                if (in.op == Op::CounterAdd || in.op == Op::RunCounter) {
                    keep = in.operands[0] < n && counter_[in.operands[0]];
                } else if (in.op == Op::Phi) {
                    for (std::uint32_t i = 0; i < in.count && keep; ++i) {
                        const auto v = f_.extras[in.extra + i];
                        keep = v == id || (v < n && counter_[v]);
                    }
                }
                if (!keep) {
                    counter_[id] = 0;
                    changed = true;
                }
            }
        }
        for (const auto id : candidates) {
            const auto& in = f_.insts[id];
            if (in.op != Op::Phi || counter_[id]) continue;
            for (std::uint32_t i = 0; i < in.count; ++i) {
                const auto v = f_.extras[in.extra + i];
                if (v < n && counter_[v]) refuse("a phi joins the block counter with another value");
            }
        }
    }

    // Each instruction reads the counter r12 holds: the chain of counter
    // values is linear. Checked over every edge.
    void check_counter() {
        const auto nb = f_.blocks.size();
        std::vector<std::uint32_t> start(nb, t3::none), end(nb, t3::none);
        std::vector<std::uint8_t> done(nb, 0);
        for (const auto b : order_) {
            const auto& block = f_.blocks[b];
            std::uint32_t current = t3::none;
            std::uint32_t phi = t3::none;
            for (const auto id : block.insts) {
                if (f_.insts[id].op != Op::Phi) break;
                if (counter_[id]) {
                    if (phi != t3::none) refuse("two counter phis in a block");
                    phi = id;
                }
            }
            if (phi != t3::none) {
                current = phi;
            } else {
                for (const auto p : block.preds) {
                    if (done[p]) {
                        current = end[p];
                        break;
                    }
                }
            }
            start[b] = current;
            const auto expect = [&](std::uint32_t v) {
                if (v != current || v == t3::none) refuse("the block counter is not the one in r12");
            };
            for (const auto id : block.insts) {
                const auto& in = f_.insts[id];
                if (in.op == Op::Phi) {
                    if (!counter_[id]) {
                        for (std::uint32_t i = 0; i < in.count; ++i) {
                            if (counter_[f_.extras[in.extra + i]]) refuse("the block counter is a phi input");
                        }
                    }
                    continue;
                }
                if (in.state != t3::none) expect(f_.states[in.state].blocks);
                switch (in.op) {
                case Op::EntryCounter:
                    if (counter_[id]) current = id;
                    break;
                case Op::CounterAdd:
                    if (!counter_[id]) {
                        if (counter_[in.operands[0]]) refuse("the block counter as a value");
                        break;
                    }
                    expect(in.operands[0]);
                    current = id;
                    break;
                case Op::RunCounter:
                    // The code of its TextRun has added the turns to r12.
                    if (!counter_[id]) refuse("a run of turns that the block counter does not count");
                    expect(in.operands[0]);
                    if (id_before(block, id) != in.operands[1]) refuse("a run's count that does not follow it");
                    current = id;
                    break;
                case Op::Budget:
                case Op::BudgetHeld:
                case Op::LoopBound:
                case Op::Helper:
                case Op::Call:
                case Op::Return:
                case Op::Leave:
                case Op::Deopt:
                case Op::AllocObject:
                case Op::Append:
                case Op::FastOp:
                case Op::TextKernel:
                case Op::PureKernel:
                case Op::TextRun:
                    expect(in.operands[0]);
                    for (int k = 1; k < 4; ++k) {
                        if (in.operands[k] != t3::none && counter_[in.operands[k]]) refuse("the block counter as a value");
                    }
                    for_each_extra(in, [&](std::uint32_t v) {
                        if (counter_[v]) refuse("the block counter as an argument");
                    });
                    break;
                default:
                    for_each_value_use(in, [&](std::uint32_t v) {
                        if (counter_[v]) refuse("the block counter as a value");
                    });
                    break;
                }
            }
            end[b] = current;
            done[b] = 1;
        }
        for (std::uint32_t s = 0; s < nb; ++s) {
            const auto& block = f_.blocks[s];
            if (!done[s]) continue;
            const auto phi = start[s] != t3::none && f_.insts[start[s]].op == Op::Phi && counter_[start[s]] &&
                                     block_of_[start[s]] == s
                                 ? start[s]
                                 : t3::none;
            for (std::size_t i = 0; i < block.preds.size(); ++i) {
                const auto p = block.preds[i];
                if (!done[p]) continue;
                const auto arriving = end[p];
                const auto wanted = phi != t3::none ? f_.extras[f_.insts[phi].extra + i] : start[s];
                if (arriving != wanted) refuse("the block counter differs along an edge");
            }
        }
    }

    // The instruction before `id` in its block.
    static std::uint32_t id_before(const t3::Block& block, std::uint32_t id) {
        const auto found = std::find(block.insts.begin(), block.insts.end(), id);
        return found == block.insts.begin() || found == block.insts.end() ? t3::none : *(found - 1);
    }

    template <typename F>
    void for_each_extra(const t3::Inst& in, F&& f) const {
        if (in.op == Op::StateCall || in.op == Op::Helper || in.op == Op::Call || in.op == Op::Select ||
            in.op == Op::AllocObject || in.op == Op::Append || in.op == Op::FastOp || in.op == Op::TextRun ||
            in.op == Op::PureKernel) {
            for (std::uint32_t i = 0; i < in.count; ++i) f(f_.extras[in.extra + i]);
        }
    }

    // ---- layout -----------------------------------------------------------

    void layout() {
        const auto nb = static_cast<std::uint32_t>(f_.blocks.size());
        const auto entries = static_cast<std::uint32_t>(f_.entries.size());
        for (std::uint32_t e = 0; e < entries; ++e) {
            if (f_.entries[e].ir_block != e || !f_.blocks[e].preds.empty()) refuse("entry blocks are not first");
        }
        for (std::uint32_t b = entries; b < nb; ++b) {
            if (f_.blocks[b].entry != t3::none) refuse("an entry block after the first blocks");
        }
        std::vector<std::uint32_t> roots;
        for (const auto e : entries_) {
            if (e >= entries) refuse("an entry out of range");
            roots.push_back(e);
        }
        const auto cfg = analyze(f_, roots);
        in_unit_.assign(nb, 0);
        for (const auto b : cfg.rpo) in_unit_[b] = 1;
        unit_preds_.assign(nb, {});
        for (const auto b : cfg.rpo) {
            const auto& preds = f_.blocks[b].preds;
            for (std::uint32_t i = 0; i < preds.size(); ++i) {
                if (in_unit_[preds[i]]) unit_preds_[b].push_back(i);
            }
        }
        loop_head_.assign(nb, 0);
        in_loop_.assign(nb, 0);
        for (const auto& [header, body] : cfg.loops) {
            loop_head_[header] = 1;
            loops_.push_back(body);
            for (std::uint32_t b = 0; b < nb; ++b) in_loop_[b] |= body[b];
        }
        std::vector<std::uint8_t> placed(nb, 0);
        for (const auto e : entries_) {
            order_.push_back(e);
            placed[e] = 1;
        }
        // Places the blocks of `members` in reverse postorder, each inner
        // loop's blocks together when its header comes. A loop that is being
        // placed as part of a larger one with the same header (`header` is
        // placed already) places only what is left of it.
        std::function<void(const std::vector<std::uint8_t>*, std::uint32_t)> place =
            [&](const std::vector<std::uint8_t>* members, std::uint32_t header) {
                for (const auto v : cfg.rpo) {
                    if (placed[v] || (members && !(*members)[v])) continue;
                    const auto found = cfg.loops.find(v);
                    if (v != header && found != cfg.loops.end()) {
                        // Loops that share this header: the innermost first,
                        // so that each one's blocks stay together.
                        const auto nest = cfg.nests.find(v);
                        if (nest != cfg.nests.end()) {
                            for (const auto& inner : nest->second) place(&inner, v);
                        }
                        place(&found->second, v);
                        continue;
                    }
                    placed[v] = 1;
                    order_.push_back(v);
                }
            };
        place(nullptr, t3::none);
    }

    // ---- phis of one value ---------------------------------------------------

    std::uint32_t canon(std::uint32_t v) {
        if (v == t3::none || v >= canon_.size()) return v;
        while (canon_[v] != v) {
            canon_[v] = canon_[canon_[v]];
            v = canon_[v];
        }
        return v;
    }

    // Whether the bits of an integer op's result are those of its operand: a
    // mask, an index or a conversion that the operand's width or a proof of
    // the passes makes an identity. The two are then one value here.
    bool copies_its_operand(const t3::Inst& in) const {
        if ((in.op != Op::Mask && in.op != Op::Lift) || (in.flags & t3::Checked) != 0) return false;
        const auto from = in.operands[0];
        if (from == t3::none || in.type.type != t3::Type::Int) return false;
        const auto& source = f_.insts[from];
        if (source.type.type != t3::Type::Int) return false;
        // Constants, the counters and the entry flags have rules of their own.
        if (source.op == Op::Const || source.op == Op::EntryFlag || source.op == Op::EntryCounter ||
            source.op == Op::CounterAdd) {
            return false;
        }
        const unsigned width = width_of(from);
        if (in.op == Op::Mask) return width <= in.imm;
        const auto& op = in.lifted;
        if (op.op == lift::Opcode::Index) return true;
        if (op.op != lift::Opcode::ConvertInteger || width > op.width) return false;
        return op.is_signed ? op.to_width == op.width : op.to_width >= width;
    }

    // Whether the CheckIndex that reads the checked signed Index `id` can
    // report its failure too. A negative operand, sign-extended to 64 bits,
    // is at least 2^63 as the unsigned word the check compares, and so not
    // below the length of an entry or a nonnegative constant. Both deoptimize
    // before any effect to one frame state, which replays the block and fails
    // where the program does. Nothing reads the index before the check, and
    // after it the operand is nonnegative and the two extensions are equal.
    bool sign_checked_by_bounds(std::uint32_t id, const t3::Inst& in) {
        if (in.lifted.op != lift::Opcode::Index || !in.lifted.is_signed || (in.flags & t3::Checked) == 0) return false;
        const auto& insts = f_.blocks[block_of_[id]].insts;
        for (auto it = std::next(std::find(insts.begin(), insts.end(), id)); it != insts.end(); ++it) {
            const auto& next = f_.insts[*it];
            if (next.op == Op::CheckIndex && next.operands[0] == id) {
                const auto length = canon(next.operands[1]);
                const bool bounded = f_.insts[length].op == Op::LoadLength ||
                                     (known(length) && (known_value(length) >> 63) == 0);
                return bounded && same_state(in.state, next.state);
            }
            bool reads = false;
            for_each_value_use(next, [&](std::uint32_t v) { reads = reads || v == id; });
            if (reads || t3::detail::is_effect(next)) return false;
            if (next.state != t3::none && !same_state(in.state, next.state)) return false;
        }
        return false;
    }

    // Whether two frame states describe the same frames, slot for slot.
    bool same_state(std::uint32_t x, std::uint32_t y) const {
        for (std::uint32_t depth = 0; x != y; ++depth) {
            if (x == t3::none || y == t3::none || depth > 64) return false;
            const auto& a = f_.states[x];
            const auto& b = f_.states[y];
            if (a.function != b.function || a.block != b.block || a.program != b.program ||
                a.return_slot != b.return_slot || a.return_block != b.return_block || a.blocks != b.blocks ||
                a.kernel_steps != b.kernel_steps || a.loop_preflight != b.loop_preflight ||
                a.input_preflight != b.input_preflight || a.start_guard != b.start_guard ||
                a.outlined_call != b.outlined_call ||
                a.outlined_target != b.outlined_target || a.tag != b.tag || a.table != b.table ||
                !std::ranges::equal(a.slots, b.slots, [](const auto& s, const auto& t) {
                    return s.kind == t.kind && s.value == t.value;
                }) ||
                !std::ranges::equal(a.flags, b.flags, [](const auto& s, const auto& t) {
                    return s.kind == t.kind && s.value == t.value;
                })) {
                return false;
            }
            x = a.caller;
            y = b.caller;
        }
        return true;
    }

    // A loop head that is an entry joins each value with the entry's load;
    // in a unit without that entry, or in the entry's own unit without the
    // code before the loop, the phi has one value (as the builder's removal
    // of trivial phis, Braun et al., over this unit's edges).
    void simplify_phis() {
        canon_.resize(f_.insts.size());
        for (std::uint32_t v = 0; v < canon_.size(); ++v) canon_[v] = v;
        for (const auto b : order_) {
            for (const auto id : f_.blocks[b].insts) {
                if (!copies_its_operand(f_.insts[id])) continue;
                // Every use of the copy is one of the operand; the copy's own
                // use of it goes.
                const auto from = canon(f_.insts[id].operands[0]);
                canon_[id] = from;
                uses_[from] += uses_[id] - 1;
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto b : order_) {
                for (const auto id : f_.blocks[b].insts) {
                    const auto& in = f_.insts[id];
                    if (in.op != Op::Phi) break;
                    if (counter_[id] || canon(id) != id) continue;
                    std::uint32_t same = t3::none;
                    bool trivial = true;
                    for (const auto i : unit_preds_[b]) {
                        const auto x = canon(f_.extras[in.extra + i]);
                        if (x == id || x == same) continue;
                        if (same != t3::none) trivial = false;
                        same = x;
                    }
                    if (trivial && same != t3::none) {
                        canon_[id] = same;
                        changed = true;
                    }
                }
            }
        }
        // Known constants: each Const, and each phi whose inputs over the
        // unit's edges are constants of one value (the initialized flag of a
        // slot assigned on every path, a phi of a Const 1 per block, is the
        // usual one).
        known_.assign(f_.insts.size(), 0);
        known_value_.assign(f_.insts.size(), 0);
        for (std::uint32_t v = 0; v < f_.insts.size(); ++v) {
            if (f_.insts[v].op == Op::Const) {
                known_[v] = 1;
                known_value_[v] = f_.insts[v].imm;
            }
        }
        // The initialized flag of a slot the entry's code reads before writing
        // is 1 there: the run enters only when it is (run_native_program, and
        // tier3_callee_code for entry 0 of a callee, whose reads are
        // parameters).
        if (f_.region != nullptr) {
            for (const auto e : entries_) {
                const auto* entry = f_.region->entry_at(f_.entries[e].block);
                if (!entry) continue;
                const auto& reads = entry->reads;
                for (const auto id : f_.blocks[e].insts) {
                    const auto& in = f_.insts[id];
                    if (in.op == Op::EntryFlag && std::find(reads.begin(), reads.end(), in.imm) != reads.end()) {
                        known_[id] = 1;
                        known_value_[id] = 1;
                    }
                }
            }
        }
        // The initialized flag of a slot that is not a parameter, at entry 0
        // of a function program (the entry at image block 0), is 0: the
        // callee's frame is fresh (push_frame initializes the parameters
        // only), and the dispatcher refuses entry 0 when another slot is
        // initialized (run_native_program). A slot the entry reads is the
        // case above (that entry is refused).
        if (f_.region != nullptr && f_.region->program) {
            for (const auto e : entries_) {
                if (f_.entries[e].block != 0 || !f_.region->entry_at(0)) continue;
                for (const auto id : f_.blocks[e].insts) {
                    const auto& in = f_.insts[id];
                    if (in.op == Op::EntryFlag && in.imm >= f_.region->parameter_count && !known_[id]) {
                        known_[id] = 1;
                        known_value_[id] = 0;
                    }
                }
                // A slot of Entry::unset is never read there, but its word
                // may be carried along: it is zero, as clear_unset_slots makes
                // it where the dispatcher enters, whatever the frame that a
                // native call pushed holds (tier3_emit.cpp, inline_push).
                const auto& unset = f_.region->entry_at(0)->unset;
                for (const auto id : f_.blocks[e].insts) {
                    const auto& in = f_.insts[id];
                    if (in.op == Op::EntryLoad && (in.type.type == t3::Type::Int || in.type.type == t3::Type::Ref) &&
                        std::ranges::binary_search(unset, in.imm)) {
                        known_[id] = 1;
                        known_value_[id] = 0;
                    }
                }
            }
        }
        // The flags the image proves at an entry's block (tier2.cpp,
        // analyse_flags): a flag every frame there has as 0 or as 1 is known,
        // and the entry flags of slots whose flags are equal in every frame
        // are one value, which joins the flag phis of the slots a loop
        // assigns together. A fact is a proof about the frames that arrive at
        // the block, whichever way they got there.
        if (f_.region != nullptr && f_.region->program) {
            for (const auto e : entries_) {
                const auto* entry = f_.region->entry_at(f_.entries[e].block);
                if (!entry) continue;
                const auto& facts = entry->flags;
                std::map<std::uint32_t, std::uint32_t> representative;
                for (const auto id : f_.blocks[e].insts) {
                    const auto& in = f_.insts[id];
                    if (in.op != Op::EntryFlag || in.imm >= facts.size() || known_[id]) continue;
                    const auto fact = facts[in.imm];
                    if (fact == nvm::tier2::Region::flag_unknown) continue;
                    if (fact <= 1) {
                        known_[id] = 1;
                        known_value_[id] = fact;
                    } else if (const auto [it, first] = representative.try_emplace(fact, id); !first) {
                        canon_[id] = it->second;
                    }
                }
            }
        }
        std::vector<std::uint32_t> phis;
        for (const auto b : order_) {
            for (const auto id : f_.blocks[b].insts) {
                if (f_.insts[id].op != Op::Phi) break;
                if (!counter_[id] && canon(id) == id) phis.push_back(id);
            }
        }
        // Optimistic: every phi is a constant until an input says otherwise.
        std::vector<std::uint8_t> maybe(f_.insts.size(), 0);
        for (const auto id : phis) maybe[id] = 1;
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto id : phis) {
                if (!maybe[id]) continue;
                const auto& in = f_.insts[id];
                bool have = false;
                std::uint64_t value = 0;
                bool constant = true;
                for (const auto i : unit_preds_[block_of_[id]]) {
                    const auto x = canon(f_.extras[in.extra + i]);
                    if (x == id || (maybe[x] && !known_[x])) continue;
                    if (!known_[x] || (have && known_value_[x] != value)) {
                        constant = false;
                        break;
                    }
                    have = true;
                    value = known_value_[x];
                }
                if (!constant || !have) {
                    // No longer a constant: no phi may take it for one.
                    maybe[id] = 0;
                    known_[id] = 0;
                    known_value_[id] = 0;
                    changed = true;
                } else if (!known_[id] || known_value_[id] != value) {
                    known_[id] = 1;
                    known_value_[id] = value;
                    changed = true;
                }
            }
        }
        for (const auto id : phis) {
            if (!maybe[id]) {
                known_[id] = 0;
                known_value_[id] = 0;
            }
        }
        merge_congruent_phis(phis);
    }

    // Phis of one block that take congruent values on every edge of the unit
    // are one value (the initialized flags of the slots a loop assigns, each
    // 0 on entry and 1 after a write, are the usual ones). Congruence is the
    // greatest one: phis of one block and type start in one class, a known
    // value is in the class of its type and bits, and a class is split while
    // its phis' inputs fall in different classes (Alpern, Wegman and Zadeck,
    // partitioning to find equal values).
    void merge_congruent_phis(const std::vector<std::uint32_t>& phis) {
        std::vector<std::uint32_t> candidates;
        for (const auto id : phis) {
            if (!known_[id] && canon(id) == id) candidates.push_back(id);
        }
        if (candidates.size() < 2) return;
        // Classes of the values that are not candidates, made on demand.
        std::map<std::tuple<std::uint8_t, std::uint8_t, std::uint64_t>, std::uint32_t> known_class;
        std::map<std::tuple<std::uint32_t, std::uint8_t, std::uint8_t>, std::uint32_t> phi_class;
        std::map<std::uint32_t, std::uint32_t> other_class;
        std::vector<std::uint32_t> cls(f_.insts.size(), t3::none);
        std::uint32_t next = 0;
        for (const auto id : candidates) {
            const auto& type = f_.insts[id].type;
            const auto key = std::make_tuple(block_of_[id], static_cast<std::uint8_t>(type.type), type.width);
            const auto [it, fresh_class] = phi_class.try_emplace(key, next);
            if (fresh_class) ++next;
            cls[id] = it->second;
        }
        std::vector<std::uint8_t> is_candidate(f_.insts.size(), 0);
        for (const auto id : candidates) is_candidate[id] = 1;
        const auto class_of = [&](std::uint32_t input) {
            const auto x = canon(input);
            if (is_candidate[x]) return cls[x];
            if (known_[x]) {
                const auto& type = f_.insts[x].type;
                const auto key = std::make_tuple(static_cast<std::uint8_t>(type.type), type.width, known_value_[x]);
                const auto [it, fresh_class] = known_class.try_emplace(key, next);
                if (fresh_class) ++next;
                return it->second;
            }
            const auto [it, fresh_class] = other_class.try_emplace(x, next);
            if (fresh_class) ++next;
            return it->second;
        };
        std::size_t classes = phi_class.size();
        for (;;) {
            std::map<std::pair<std::uint32_t, std::vector<std::uint32_t>>, std::uint32_t> refined;
            std::vector<std::uint32_t> assigned(candidates.size());
            for (std::size_t k = 0; k < candidates.size(); ++k) {
                const auto id = candidates[k];
                const auto& in = f_.insts[id];
                std::vector<std::uint32_t> signature;
                for (const auto i : unit_preds_[block_of_[id]]) signature.push_back(class_of(f_.extras[in.extra + i]));
                const auto [it, inserted] = refined.try_emplace({cls[id], std::move(signature)}, next);
                if (inserted) ++next;
                assigned[k] = it->second;
            }
            for (std::size_t k = 0; k < candidates.size(); ++k) cls[candidates[k]] = assigned[k];
            // Classes only split: no split, no change.
            if (refined.size() == classes) break;
            classes = refined.size();
        }
        std::map<std::uint32_t, std::uint32_t> representative;
        for (const auto id : candidates) {
            const auto [it, first] = representative.try_emplace(cls[id], id);
            if (!first) canon_[id] = it->second;
        }
    }

    bool known(std::uint32_t v) { return v != t3::none && known_[canon(v)] != 0; }
    std::uint64_t known_value(std::uint32_t v) { return known_value_[canon(v)]; }

    // ---- constants and fused compares ---------------------------------------

    std::uint8_t width_of(std::uint32_t v) const {
        const auto& in = f_.insts[v];
        switch (in.type.type) {
        case t3::Type::F32:
            // The slot type describes the numeric lane. Only an admitted
            // entry slot, a masked run constant, known bits or a fresh
            // arithmetic result bounds the whole word. A heap read, opaque
            // return, selection, phi, Canon or FloatNegate may preserve it.
            if (in.op == Op::EntryLoad || in.op == Op::RunConst || t3::detail::rounded_binary32(in)) return 32;
            if (in.op == Op::Const && (in.imm >> 32) == 0) return 32;
            return 64;
        case t3::Type::Int:
        case t3::Type::F64: return in.type.width;
        case t3::Type::Ref:
        case t3::Type::Ptr: return 64;
        default: refuse("a value of a type the code generator does not handle");
        }
    }

    bool is_const(std::uint32_t v) { return known(v); }

    Step lift_step(std::uint32_t id) {
        const auto& in = f_.insts[id];
        Step step;
        step.kind = Kind::Lift;
        step.inst = id;
        step.checked = (in.flags & t3::Checked) != 0;
        const auto n = lift_arity(in.lifted);
        if (n >= 1) step.a_width = width_of(in.operands[0]);
        if (n >= 2) {
            step.b_width = width_of(in.operands[1]);
            if (is_const(in.operands[1])) {
                step.b_constant = true;
                step.b_value = known_value(in.operands[1]);
            }
        }
        return step;
    }

    struct RotateMatch {
        std::uint32_t value = t3::none;
        std::uint32_t a = t3::none;
        std::uint32_t b = t3::none;
        std::uint8_t width = 0;
        std::uint8_t amount = 0;
    };

    // Recognizes (x >> k) | (x << (W - k)) for unsigned 32- or 64-bit x and
    // constant 0 < k < W when both shifts are unchecked.
    std::optional<RotateMatch> match_rotate(const t3::Inst& in) {
        if (in.op != Op::Lift || in.lifted.op != lift::Opcode::BitOr || (in.flags & t3::Checked) != 0) return std::nullopt;
        const auto w = in.lifted.width;
        if (w != 32 && w != 64) return std::nullopt;
        const auto a = in.operands[0], b = in.operands[1];
        if (a == t3::none || b == t3::none) return std::nullopt;
        const auto ca = canon(a), cb = canon(b);
        const auto& ia = f_.insts[ca];
        const auto& ib = f_.insts[cb];
        if (ia.op != Op::Lift || ib.op != Op::Lift) return std::nullopt;
        if ((ia.flags & t3::Checked) != 0 || (ib.flags & t3::Checked) != 0) return std::nullopt;
        if (ia.lifted.width != w || ib.lifted.width != w || ia.lifted.is_signed || ib.lifted.is_signed) return std::nullopt;
        const auto check_pair = [&](const t3::Inst& shr, const t3::Inst& shl) -> std::optional<RotateMatch> {
            if (shr.lifted.op != lift::Opcode::ShiftRight || shl.lifted.op != lift::Opcode::ShiftLeft) return std::nullopt;
            if (shr.operands[0] == t3::none || shl.operands[0] == t3::none) return std::nullopt;
            if (canon(shr.operands[0]) != canon(shl.operands[0])) return std::nullopt;
            if (!is_const(shr.operands[1]) || !is_const(shl.operands[1])) return std::nullopt;
            const auto kr = known_value(shr.operands[1]);
            const auto kl = known_value(shl.operands[1]);
            if (kr == 0 || kr >= w || kl != w - kr) return std::nullopt;
            return RotateMatch{shr.operands[0], ca, cb, static_cast<std::uint8_t>(w), static_cast<std::uint8_t>(kr)};
        };
        if (auto m = check_pair(ia, ib)) return m;
        return check_pair(ib, ia);
    }

    // ~x & y, whose complement nothing else reads.
    struct AndNotMatch {
        std::uint32_t complement = t3::none;
        std::uint32_t x = t3::none;
        std::uint32_t y = t3::none;
    };

    std::optional<AndNotMatch> match_and_not(const t3::Inst& in) {
        if (!features().bmi || in.op != Op::Lift || in.lifted.op != Opcode::BitAnd || (in.flags & t3::Checked) != 0) {
            return std::nullopt;
        }
        for (const unsigned k : {0U, 1U}) {
            const auto c = in.operands[k];
            const auto y = in.operands[1 - k];
            if (c == t3::none || y == t3::none || canon(c) != c || uses_[c] != 1 || is_const(c) || is_const(y)) continue;
            const auto& complement = f_.insts[c];
            if (complement.op != Op::Lift || complement.lifted.op != Opcode::BitNot ||
                (complement.flags & t3::Checked) != 0 || complement.lifted.width != in.lifted.width) {
                continue;
            }
            const auto x = complement.operands[0];
            if (is_const(x)) continue;
            return AndNotMatch{c, x, y};
        }
        return std::nullopt;
    }

    // (x & bits) == 0 or != 0, where nothing else reads the masked value: one
    // test of x, which leaves x as it is. The bits are such that an
    // instruction can hold them.
    struct BitTest {
        std::uint32_t masked = t3::none;
        std::uint32_t x = t3::none;
        std::uint64_t bits = 0;
    };

    std::optional<BitTest> match_bit_test(const t3::Inst& compare, std::uint32_t b) {
        if (compare.lifted.op != Opcode::Equal && compare.lifted.op != Opcode::NotEqual) return std::nullopt;
        const auto masked = compare.operands[0];
        const auto zero = compare.operands[1];
        if (!is_const(zero) || known_value(zero) != 0 || is_const(masked)) return std::nullopt;
        if (canon(masked) != masked || uses_[masked] != 1 || block_of_[masked] != b) return std::nullopt;
        const auto& in = f_.insts[masked];
        BitTest found{masked, in.operands[0], 0};
        if (in.op == Op::Mask) {
            found.bits = lift::mask_of(static_cast<unsigned>(in.imm));
        } else if (in.op == Op::Lift && in.lifted.op == Opcode::BitAnd && (in.flags & t3::Checked) == 0) {
            const unsigned k = is_const(in.operands[1]) ? 1 : 0;
            if (!is_const(in.operands[k])) return std::nullopt;
            found.x = in.operands[1 - k];
            found.bits = known_value(in.operands[k]);
            if (width_of(in.operands[0]) > in.lifted.width || width_of(in.operands[1]) > in.lifted.width) return std::nullopt;
        }
        if (found.bits == 0 || found.bits > 0xFFFFFFFFU || is_const(found.x)) return std::nullopt;
        return found;
    }

    // A binary32 read from four-byte storage clears the high bits in
    // XMM. A mask on its way to another XMM operand would copy it into
    // a general register and back. A widened list must keep that mask.
    void fold_float_mask(std::uint32_t id) {
        const auto& mask = f_.insts[id];
        if (mask.imm != 32 || canon(id) != id || uses_[id] != 1 || user_[id] == t3::none) return;
        const auto& use = f_.insts[user_[id]];
        if (use.op != Op::Lift || use.lifted.format != lift::FloatType::Binary32) return;
        const auto shape = lift_shape(use.lifted, Step{});
        if (!(shape.a_xmm && use.operands[0] == id) && !(shape.b_xmm && use.operands[1] == id)) return;
        const auto source = canon(mask.operands[0]);
        const auto& load = f_.insts[source];
        if (load.op == Op::LoadElement && load.type.type == t3::Type::F32 && load.imm == 4 &&
            known(load.operands[2]) && known_value(load.operands[2]) == 4) {
            canon_[id] = source;
        }
    }

    // Compares whose only use is the branch that ends their block, and the
    // constants that some operand needs in a register.
    void decide_constants() {
        const auto n = f_.insts.size();
        fused_.assign(n, 0);
        needed_.assign(n, 0);
        for (const auto b : order_) {
            const auto& insts = f_.blocks[b].insts;
            if (insts.empty()) continue;
            // Keep the owner and index in registers until the load. Require
            // adjacent reads so no widening, growth or collection can
            // intervene between the original reads and the combined one.
            for (std::size_t i = 2; i < insts.size(); ++i) {
                const auto& load = f_.insts[insts[i]];
                if (load.op != Op::LoadElement || load.imm == 8) continue;
                const auto data = insts[i - 2], storage = insts[i - 1];
                if (load.operands[0] == data && load.operands[2] == storage &&
                    uses_[data] == 1 && uses_[storage] == 1 && f_.insts[data].op == Op::LoadData &&
                    f_.insts[storage].op == Op::LoadStorage &&
                    f_.insts[data].operands[0] == f_.insts[storage].operands[0]) {
                    fused_[data] = fused_[storage] = 1;
                }
            }
            for (const auto id : insts) {
                if (f_.insts[id].op == Op::Mask) fold_float_mask(id);
                if (const auto r = match_rotate(f_.insts[id])) {
                    if (uses_[r->a] == 1 && block_of_[r->a] == b) fused_[r->a] = 1;
                    if (uses_[r->b] == 1 && block_of_[r->b] == b) fused_[r->b] = 1;
                }
                if (const auto m = match_and_not(f_.insts[id]); m && block_of_[m->complement] == b) fused_[m->complement] = 1;
            }
            // An integer compare that one Guard of its block reads.
            for (const auto id : insts) {
                const auto& guard = f_.insts[id];
                const auto c = guard.operands[0];
                if (guard.op != Op::Guard || c == t3::none || uses_[c] != 1 || block_of_[c] != b) continue;
                const auto& compare = f_.insts[c];
                if (compare.op != Op::Lift || (compare.flags & t3::Checked) != 0 || !is_compare(compare.lifted.op)) continue;
                if (!lift_shape(compare.lifted, lift_step(c)).evaluate) fused_[c] = 1;
            }
            const auto last = insts.back();
            const auto& branch = f_.insts[last];
            if (branch.op != Op::Branch) continue;
            const auto c = branch.operands[0];
            if (c == t3::none || uses_[c] != 1 || block_of_[c] != b) continue;
            const auto& compare = f_.insts[c];
            if (compare.op != Op::Lift || (compare.flags & t3::Checked) != 0) continue;
            if (!is_compare(compare.lifted.op) && !is_float_compare(compare.lifted.op)) continue;
            if (lift_shape(compare.lifted, lift_step(c)).evaluate) continue;
            fused_[c] = 1;
            if (const auto bits = match_bit_test(compare, b)) fused_[bits->masked] = 1;
        }
        // A known value is materialized only for an operand that needs it
        // in a register (frame states and write-backs store its bits), at
        // its definition (a phi's: the start of its block).
        const auto need = [&](std::uint32_t v) {
            if (is_const(v)) needed_[canon(v)] = 1;
        };
        const auto need_as = [&](std::uint32_t v, mir::RegClass cls) {
            if (is_const(v) && home_class(canon(v)) == cls) needed_[canon(v)] = 1;
        };
        // Entry flags used other than as phi inputs (which read them again
        // on the edge): states that name them, and operands.
        flag_kept_.assign(n, 0);
        const auto keep = [&](std::uint32_t v) {
            if (v != t3::none) flag_kept_[canon(v)] = 1;
        };
        for (const auto b : order_) {
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                if (in.op == Op::Phi) continue;
                for_each_value_use(in, keep);
                if (in.state == t3::none) continue;
                for (auto s = in.state; s != t3::none; s = f_.states[s].caller) {
                    for (const auto& flag : f_.states[s].flags) {
                        if (flag.kind == t3::StateFlag::Kind::Value) keep(flag.value);
                    }
                }
            }
        }
        for (const auto b : order_) {
            for (const auto id : f_.blocks[b].insts) {
                const auto& in = f_.insts[id];
                // A phi's known inputs are made on its edges.
                if (in.op == Op::Phi) continue;
                if (in.op == Op::Lift) {
                    if (fused_[id]) continue;
                    if (const auto x = t3::detail::abs_operand(f_, in); x != t3::none) {
                        need_as(x, mir::RegClass::Xmm);
                        continue;
                    }
                    if (const auto r = match_rotate(in)) {
                        need_as(r->value, mir::RegClass::Gpr);
                        continue;
                    }
                    // Neither operand of an and-not is known.
                    if (const auto m = match_and_not(in); m && fused_[m->complement]) continue;
                    const auto step = lift_step(id);
                    const auto shape = lift_shape(in.lifted, step);
                    need_as(in.operands[0], file(shape.a_xmm));
                    if (shape.b != LiftShape::Use::Immediate && shape.b != LiftShape::Use::None) {
                        need_as(in.operands[1], file(shape.b_xmm));
                    }
                    continue;
                }
                if ((in.op == Op::Branch || in.op == Op::Guard) && fused_[in.operands[0]]) {
                    const auto c = in.operands[0];
                    const auto& cmp = f_.insts[c];
                    const auto step = lift_step(c);
                    const auto shape = lift_shape(cmp.lifted, step);
                    need_as(cmp.operands[0], file(shape.a_xmm));
                    if (shape.b != LiftShape::Use::Immediate && shape.b != LiftShape::Use::None) {
                        need_as(cmp.operands[1], file(shape.b_xmm));
                    }
                    continue;
                }
                if (in.op == Op::WriteBack) continue;
                if (in.op == Op::LoadElement || in.op == Op::StoreElement) {
                    need(in.operands[0]);
                    need(in.operands[1]);
                    const bool fixed_storage =
                        in.imm == 8 || (known(in.operands[2]) && known_value(in.operands[2]) == in.imm);
                    if (!fixed_storage) need(in.operands[2]);
                    if (in.op == Op::StoreElement) need(in.operands[3]);
                    continue;
                }
                for_each_value_use(in, need);
            }
        }
    }

    // ---- blocks -----------------------------------------------------------

    void build_blocks() {
        const auto nb = f_.blocks.size();
        auto& blocks = out_.function.blocks;
        mir_of_.assign(nb, t3::none);
        edge_target_.assign(nb, {});
        // Machine blocks in layout order: each IR block, then the blocks of
        // its edges that need one. An edge out of a loop whose blocks go on
        // gets its block behind the loop, so that the loop is in one piece
        // for the register allocator as well. An edge that carries values
        // of the loop out of it keeps its block: behind the loop it would
        // hold their registers, or their places in memory, until then.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> split_of;  // per machine block: (IR block, succ) or none
        std::vector<std::uint32_t> aside;  // edges whose code comes last (Lowered::code_order)
        struct Behind {
            const std::vector<std::uint8_t>* loop;
            std::uint32_t block, succ;
            std::size_t place;  // in `aside`: the edges' order there is that of their blocks
        };
        std::vector<Behind> behind;
        // The loops that both ends of an edge, or a block and itself, are in.
        const auto depth = [&](std::uint32_t b, std::uint32_t s) {
            return static_cast<std::uint32_t>(std::ranges::count_if(loops_, [&](const auto& loop) { return loop[b] && loop[s]; }));
        };
        const auto carries = [&](std::uint32_t b, std::uint32_t s, const std::vector<std::uint8_t>& loop) {
            for (const auto id : f_.blocks[s].insts) {
                const auto& in = f_.insts[id];
                if (in.op != Op::Phi) break;
                if (counter_[id]) continue;
                for (std::uint32_t i = 0; i < in.count; ++i) {
                    if (f_.blocks[s].preds[i] != b) continue;
                    const auto v = canon(f_.extras[in.extra + i]);
                    if (!known(v) && loop[block_of_[v]]) return true;
                }
            }
            return false;
        };
        const auto add_edge = [&](std::uint32_t b, std::uint32_t k) {
            blocks.emplace_back();
            blocks.back().loop_depth = depth(b, f_.blocks[b].succs[k]);
            out_.loop_head.push_back(false);
            split_of.emplace_back(b, k);
            return edge_target_[b][k] = static_cast<std::uint32_t>(blocks.size() - 1);
        };
        for (std::size_t i = 0; i < order_.size(); ++i) {
            const auto b = order_[i];
            mir_of_[b] = static_cast<std::uint32_t>(blocks.size());
            out_.code_order.push_back(mir_of_[b]);
            blocks.emplace_back();
            blocks.back().loop_depth = depth(b, b);
            out_.loop_head.push_back(loop_head_[b] != 0);
            split_of.emplace_back(t3::none, 0);
            const auto& succs = f_.blocks[b].succs;
            edge_target_[b].assign(succs.size(), t3::none);
            for (std::uint32_t k = 0; k < succs.size(); ++k) {
                const auto s = succs[k];
                const bool repeated = std::count(succs.begin(), succs.end(), s) > 1;
                const bool critical = succs.size() > 1 && unit_preds_[s].size() > 1;
                if (!repeated && !critical) continue;
                // The largest loop that the edge leaves and that goes on.
                const std::vector<std::uint8_t>* left = nullptr;
                for (const auto& loop : loops_) {
                    if (i + 1 == order_.size() || !loop[b] || !loop[order_[i + 1]] || loop[s]) continue;
                    if (!left || std::ranges::count(loop, 1) > std::ranges::count(*left, 1)) left = &loop;
                }
                if (left && carries(b, s, *left)) {
                    aside.push_back(add_edge(b, k));
                } else if (left) {
                    behind.push_back({left, b, k, aside.size()});
                    aside.push_back(t3::none);
                } else {
                    out_.code_order.push_back(add_edge(b, k));
                }
            }
            std::erase_if(behind, [&](const Behind& edge) {
                if (i + 1 < order_.size() && (*edge.loop)[order_[i + 1]]) return false;
                aside[edge.place] = add_edge(edge.block, edge.succ);
                return true;
            });
        }
        out_.code_order.insert(out_.code_order.end(), aside.begin(), aside.end());
        for (const auto b : order_) {
            const auto& succs = f_.blocks[b].succs;
            for (std::uint32_t k = 0; k < succs.size(); ++k) {
                const auto target = mir_of_[succs[k]];
                if (edge_target_[b][k] == t3::none) {
                    edge_target_[b][k] = target;
                    blocks[mir_of_[b]].succs.push_back(target);
                } else {
                    const auto split = edge_target_[b][k];
                    blocks[mir_of_[b]].succs.push_back(split);
                    blocks[split].preds.push_back(mir_of_[b]);
                    blocks[split].succs.push_back(target);
                }
            }
        }
        // Predecessors of each IR block's machine block, in IR pred order:
        // the i-th occurrence of p among s's preds is p's i-th edge to s.
        for (const auto s : order_) {
            const auto& preds = f_.blocks[s].preds;
            for (const auto i : unit_preds_[s]) {
                const auto p = preds[i];
                const auto occurrence = std::count(preds.begin(), preds.begin() + static_cast<std::ptrdiff_t>(i), p);
                std::ptrdiff_t seen = 0;
                std::uint32_t from = t3::none;
                const auto& succs = f_.blocks[p].succs;
                for (std::uint32_t k = 0; k < succs.size(); ++k) {
                    if (succs[k] != s) continue;
                    if (seen++ == occurrence) {
                        from = edge_target_[p][k] == mir_of_[s] ? mir_of_[p] : edge_target_[p][k];
                        break;
                    }
                }
                if (from == t3::none) refuse("a predecessor without its edge");
                blocks[mir_of_[s]].preds.push_back(from);
            }
        }
        for (const auto e : entries_) out_.entry_blocks.push_back(mir_of_[e]);
    }

    // ---- values -----------------------------------------------------------

    static bool float_type(const t3::ValueType& type) {
        return type.type == t3::Type::F32 || type.type == t3::Type::F64;
    }

    // The register file of value `v`'s own virtual register: XMM for a
    // binary32 or binary64 float, except one a helper or call returns (in
    // rax) and one Select chooses as bits in a general register.
    mir::RegClass home_class(std::uint32_t v) {
        v = canon(v);
        const auto& in = f_.insts[v];
        if (!float_type(in.type) || (in.op == Op::LoadElement && in.imm < 4)) return mir::RegClass::Gpr;
        switch (in.op) {
        case Op::Helper:
        case Op::Call:
        case Op::StateCall:
        case Op::Select:
        case Op::ResultWord:
        case Op::AllocObject:
        case Op::FastOp: return mir::RegClass::Gpr;
        default: return mir::RegClass::Xmm;
        }
    }

    // The width of the bits a move between register files carries.
    std::uint8_t move_width(std::uint32_t v) const {
        return f_.insts[v].type.type == t3::Type::F32 ? width_of(v) : 64;
    }

    mir::VReg vreg(std::uint32_t v) {
        if (v == t3::none || v >= f_.insts.size()) refuse("a missing value");
        v = canon(v);
        if (counter_[v]) refuse("the block counter as a value");
        if (vreg_.empty()) vreg_.assign(f_.insts.size(), t3::none);
        const auto cls = home_class(v);
        if (vreg_[v] == t3::none) {
            (void)width_of(v);
            vreg_[v] = static_cast<std::uint32_t>(out_.function.classes.size());
            out_.function.classes.push_back(cls);
            out_.function.spill_home.push_back(-1);
            value_of_.push_back(v);
        }
        return {vreg_[v], cls};
    }

    // Value `v` in a register of file `cls`, for an operand: its own virtual
    // register, or a copy made here in the other file (a known value is
    // made here in that file).
    mir::VReg use_as(std::uint32_t v, mir::RegClass cls) {
        if (v == t3::none || v >= f_.insts.size()) refuse("a missing value");
        const auto c = canon(v);
        if (home_class(c) == cls && (!known(c) || needed_[c])) return vreg(c);
        if (known(c)) {
            Step step;
            step.kind = Kind::Const;
            step.inst = c;
            step.imm = known_value(c);
            const auto copy = fresh(c, cls);
            emit(std::move(step)).defs.push_back(reg({copy, cls}));
            return {copy, cls};
        }
        const auto source = vreg(c);
        Step step;
        step.kind = Kind::Convert;
        step.inst = c;
        step.width = move_width(c);
        const auto copy = fresh(c, cls);
        auto& inst = emit(std::move(step));
        inst.uses.push_back(reg(source));
        inst.defs.push_back(reg({copy, cls}));
        return {copy, cls};
    }

    mir::RegClass file(bool xmm) const { return xmm ? mir::RegClass::Xmm : mir::RegClass::Gpr; }
    std::vector<std::uint32_t> value_of_;  // vreg -> IR value
    // By machine block: the constants to make at its end (vreg, bits).
    struct EdgeConstant {
        std::uint32_t vreg;
        std::uint64_t bits;
        mir::RegClass cls;
    };
    std::vector<std::vector<EdgeConstant>> edge_constants_;
    // By machine block: the phi inputs to copy into the phi's register file
    // at its end.
    struct EdgeConvert {
        mir::VReg to;
        mir::VReg from;
        std::uint8_t width;
    };
    std::vector<std::vector<EdgeConvert>> edge_converts_;
    // By machine block: the initialized flags to read again at its end
    // (vreg, slot).
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> edge_flags_;

    // A virtual register of its own for a copy of IR value `v`.
    std::uint32_t fresh(std::uint32_t v, mir::RegClass cls = mir::RegClass::Gpr) {
        const auto id = static_cast<std::uint32_t>(out_.function.classes.size());
        out_.function.classes.push_back(cls);
        out_.function.spill_home.push_back(-1);
        value_of_.push_back(v);
        return id;
    }

    static mir::Operand reg(mir::VReg v) { return {v, mir::Constraint::Register, 0, 0}; }
    static mir::Operand any(mir::VReg v) { return {v, mir::Constraint::Any, 0, 0}; }
    static mir::Operand fixed(mir::VReg v, std::uint8_t r) { return {v, mir::Constraint::Fixed, r, 0}; }
    static mir::Operand same(mir::VReg v) { return {v, mir::Constraint::SameAsUse, 0, 0}; }

    std::uint32_t current_ = 0;  // machine block being filled

    mir::Inst& emit(Step step) {
        mir::Inst inst;
        inst.opcode = static_cast<std::uint32_t>(out_.steps.size());
        out_.steps.push_back(std::move(step));
        auto& insts = out_.function.blocks[current_].insts;
        insts.push_back(std::move(inst));
        return insts.back();
    }

    // Each emitted step has a distinct opcode. Stamp the original
    // value and the canonical value separately. Several names can map
    // to one register, and every name must still be recoverable.
    struct StateUse {
        std::uint32_t named = t3::none;
        std::uint32_t used = t3::none;
        std::uint32_t index = 0;
    };
    std::vector<StateUse> state_uses_;

    void add_state(mir::Inst& inst, std::uint32_t s) {
        auto& step = out_.steps[inst.opcode];
        step.state = s;
        if (state_uses_.empty()) state_uses_.resize(f_.insts.size());
        for_each_state_value(s, [&](std::uint32_t v) {
            if (v >= state_uses_.size()) refuse("a missing state value");
            if (state_uses_[v].named == inst.opcode) return;
            state_uses_[v].named = inst.opcode;
            const auto value = canon(v);
            if (known_[value]) {
                step.state_constants.emplace_back(v, known_value(value));
                return;
            }
            auto& use = state_uses_[value];
            if (use.used != inst.opcode) {
                use.used = inst.opcode;
                use.index = static_cast<std::uint32_t>(inst.state_uses.size());
                inst.state_uses.push_back(any(vreg(value)));
            }
            step.state_values.emplace_back(use.index, v);
        });
    }

    void add_arguments(mir::Inst& inst, const t3::Inst& in) {
        for (std::uint32_t i = 0; i < in.count; ++i) inst.uses.push_back(any(vreg(f_.extras[in.extra + i])));
        out_.argument_words = std::max(out_.argument_words, in.count);
    }

    void lower_block(std::uint32_t b) {
        const auto& block = f_.blocks[b];
        current_ = mir_of_[b];
        // Phis (the counter's live in r12).
        for (const auto id : block.insts) {
            const auto& in = f_.insts[id];
            if (in.op != Op::Phi) break;
            if (counter_[id] || canon(id) != id) continue;
            if (known(id)) {
                if (!needed_[id]) continue;
                Step step;
                step.kind = Kind::Const;
                step.inst = id;
                step.imm = known_value(id);
                emit(std::move(step)).defs.push_back(reg(vreg(id)));
                continue;
            }
            mir::Phi phi;
            phi.def = vreg(id);
            if (in.count != block.preds.size()) refuse("a phi without one operand per predecessor");
            const auto& preds = out_.function.blocks[current_].preds;
            for (std::size_t k = 0; k < unit_preds_[b].size(); ++k) {
                const auto input = f_.extras[in.extra + unit_preds_[b][k]];
                if (f_.insts[canon(input)].op == Op::EntryFlag && !known(input)) {
                    // A slot's initialized flag at an entry, where the slot
                    // is not assigned on the way to this edge: the frame
                    // still holds it (it is written only after the slot is
                    // assigned), so it is read again at the end of the
                    // predecessor rather than kept from the entry.
                    const auto v = fresh(canon(input));
                    if (edge_flags_.size() < out_.function.blocks.size()) edge_flags_.resize(out_.function.blocks.size());
                    edge_flags_[preds[k]].emplace_back(v, static_cast<std::uint32_t>(f_.insts[canon(input)].imm));
                    phi.inputs.push_back({v, mir::RegClass::Gpr});
                    continue;
                }
                if (!known(input)) {
                    const auto from = vreg(input);
                    if (from.cls == phi.def.cls) {
                        phi.inputs.push_back(from);
                        continue;
                    }
                    // An input in the other register file: copied at the end
                    // of the predecessor.
                    const mir::VReg to{fresh(canon(input), phi.def.cls), phi.def.cls};
                    if (edge_converts_.size() < out_.function.blocks.size()) edge_converts_.resize(out_.function.blocks.size());
                    edge_converts_[preds[k]].push_back({to, from, move_width(canon(input))});
                    phi.inputs.push_back(to);
                    continue;
                }
                // A known input: a constant of its own at the end of the
                // predecessor.
                const auto v = fresh(canon(input), phi.def.cls);
                if (edge_constants_.size() < out_.function.blocks.size()) edge_constants_.resize(out_.function.blocks.size());
                edge_constants_[preds[k]].push_back({v, known_value(input), phi.def.cls});
                phi.inputs.push_back({v, phi.def.cls});
            }
            out_.function.blocks[current_].phis.push_back(std::move(phi));
        }
        for (const auto id : block.insts) {
            const auto& in = f_.insts[id];
            if (in.op != Op::Phi) lower(id, in);
        }
    }

    void lower(std::uint32_t id, const t3::Inst& in) {
        switch (in.op) {
        case Op::Const: {
            if (!needed_[id]) return;
            Step step;
            step.kind = Kind::Const;
            step.inst = id;
            step.imm = in.imm;
            emit(std::move(step)).defs.push_back(reg(vreg(id)));
            return;
        }
        case Op::RunConst: {
            Step step;
            step.kind = Kind::RunConst;
            step.inst = id;
            step.index = static_cast<std::uint32_t>(in.imm);
            step.width = width_of(id);
            emit(std::move(step)).defs.push_back(reg(vreg(id)));
            return;
        }
        case Op::HostReady: {
            Step step;
            step.kind = Kind::HostReady;
            step.inst = id;
            step.index = static_cast<std::uint32_t>(in.imm);
            emit(std::move(step)).defs.push_back(reg(vreg(id)));
            return;
        }
        case Op::EntryLoad:
        case Op::EntryFlag: {
            if (in.imm >= f_.slot_count) refuse("a slot out of range");
            if (in.op == Op::EntryFlag && !known(id) && !flag_kept_[id]) return;
            if (known(id)) {
                // Its bits are known: a constant where an operand needs it.
                if (!needed_[id]) return;
                Step step;
                step.kind = Kind::Const;
                step.inst = id;
                step.imm = known_value(id);
                emit(std::move(step)).defs.push_back(reg(vreg(id)));
                return;
            }
            Step step;
            step.kind = in.op == Op::EntryLoad ? Kind::EntryLoad : Kind::EntryFlag;
            step.inst = id;
            step.index = static_cast<std::uint32_t>(in.imm);
            auto& inst = emit(std::move(step));
            inst.defs.push_back(in.op == Op::EntryLoad ? any(vreg(id)) : reg(vreg(id)));
            inst.frame_load = in.op == Op::EntryLoad;
            inst.loaded_slot = static_cast<std::uint32_t>(in.imm);
            return;
        }
        case Op::EntryCounter: {
            // r12 holds C: set by the trampoline or the caller at an entry,
            // and by the callee after a call. K (in a function with inline
            // kernels) is in the context there.
            if (counter_[id]) return;
            Step step;
            step.kind = Kind::KernelLoad;
            step.inst = id;
            emit(std::move(step)).defs.push_back(reg(vreg(id)));
            return;
        }
        case Op::Phi: return;
        case Op::Lift: {
            if (fused_[id] || canon(id) != id) return;
            if (const auto x = t3::detail::abs_operand(f_, in); x != t3::none) {
                const auto operand = use_as(x, mir::RegClass::Xmm);
                Step step;
                step.kind = Kind::Abs;
                step.inst = id;
                step.width = static_cast<std::uint8_t>(in.type.width);
                auto& inst = emit(std::move(step));
                inst.uses.push_back(reg(operand));
                inst.defs.push_back(same(vreg(id)));
                return;
            }
            if (const auto r = match_rotate(in)) {
                const auto operand = use_as(r->value, mir::RegClass::Gpr);
                Step step;
                step.kind = Kind::RotateRight;
                step.inst = id;
                step.width = r->width;
                step.imm = r->amount;
                auto& inst = emit(std::move(step));
                inst.uses.push_back(reg(operand));
                inst.defs.push_back(features().bmi ? reg(vreg(id)) : same(vreg(id)));
                return;
            }
            if (const auto m = match_and_not(in); m && fused_[m->complement]) {
                const auto x = use_as(m->x, mir::RegClass::Gpr);
                const auto y = use_as(m->y, mir::RegClass::Gpr);
                Step step;
                step.kind = Kind::AndNot;
                step.inst = id;
                auto& inst = emit(std::move(step));
                inst.uses.push_back(reg(x));
                inst.uses.push_back(reg(y));
                inst.defs.push_back(reg(vreg(id)));
                return;
            }
            auto step = lift_step(id);
            step.sign_index = sign_checked_by_bounds(id, in);
            const auto shape = lift_shape(in.lifted, step);
            const bool checked = (in.flags & t3::Checked) != 0;
            step.reason = static_cast<std::uint8_t>(t3::Reason::Checks);
            const auto uses = lift_uses(in, shape);
            auto& inst = emit(std::move(step));
            attach_lift(inst, in, shape, uses, true);
            if (checked && !out_.steps[inst.opcode].sign_index) add_state(inst, in.state);
            if (!inst.defs.empty() && inst.defs[0].vreg.cls != file(shape.def_xmm)) {
                // A result made in the other register file (lift::evaluate's
                // bits of a float): copied into the value's own.
                const auto own = inst.defs[0].vreg;
                const mir::VReg made{fresh(canon(id), file(shape.def_xmm)), file(shape.def_xmm)};
                inst.defs[0].vreg = made;
                Step move;
                move.kind = Kind::Convert;
                move.inst = id;
                move.width = move_width(canon(id));
                auto& copy = emit(std::move(move));
                copy.uses.push_back(reg(made));
                copy.defs.push_back(reg(own));
            }
            return;
        }
        case Op::Canon:
        case Op::Sqrt: {
            const auto operand = use_as(in.operands[0], mir::RegClass::Xmm);
            const auto* late = in.op == Op::Canon && in.aux != t3::none ? &f_.insts[in.aux] : nullptr;
            const auto stored = late != nullptr ? use_as(late->operands[late->op == Op::StoreField ? 1 : 3], mir::RegClass::Xmm)
                                                : mir::VReg{};
            Step step;
            step.kind = in.op == Op::Canon ? Kind::Canon : Kind::Sqrt;
            step.inst = id;
            step.width = static_cast<std::uint8_t>(in.type.width);
            // A Sqrt not Deferred canonicalizes its NaN.
            step.checked = in.op == Op::Sqrt && (in.flags & t3::Deferred) == 0;
            auto& inst = emit(std::move(step));
            if (in.op == Op::Canon) {
                inst.uses.push_back(reg(operand));
                if (late != nullptr) {
                    out_.steps[inst.opcode].settles = in.aux;
                    inst.uses.push_back(reg(stored));
                    inst.uses.push_back(reg(vreg(late->operands[0])));
                    if (late->op == Op::StoreElement) inst.uses.push_back(reg(vreg(late->operands[1])));
                }
                inst.defs.push_back(same(vreg(id)));
            } else {
                inst.uses.push_back(any(operand));
                inst.defs.push_back(reg(vreg(id)));
            }
            return;
        }
        case Op::Mask: {
            if (fused_[id] || canon(id) != id) return;
            const auto operand = use_as(in.operands[0], mir::RegClass::Gpr);
            Step step;
            step.kind = Kind::Mask;
            step.inst = id;
            step.width = static_cast<std::uint8_t>(std::min<std::uint64_t>(in.imm, 64));
            step.a_width = width_of(in.operands[0]);
            auto& inst = emit(std::move(step));
            inst.uses.push_back(reg(operand));
            inst.defs.push_back(same(vreg(id)));
            return;
        }
        case Op::Gather: {
            Step step;
            step.kind = Kind::Gather;
            step.inst = id;
            const std::uint32_t lanes = in.count / 2;
            if (lanes > 64) refuse("a gather wider than a register");
            for (std::uint32_t i = 0; i < lanes; ++i) {
                if (f_.extras[in.extra + 2 * i + 1] >= 64) refuse("a gathered bit outside a register");
            }
            // Runs of one source's bits in order, each with its last bit
            // repeated, take shifts; a sign extension is one such run.
            step.runs = gather_runs(lanes, [&](std::size_t i) {
                return std::pair{f_.extras[in.extra + 2 * i], f_.extras[in.extra + 2 * i + 1]};
            });
            std::vector<mir::Operand> uses;
            for (const auto& run : step.runs) uses.push_back(any(use_as(run.source, mir::RegClass::Gpr)));
            const bool one = uses.size() == 1;
            auto& inst = emit(std::move(step));
            inst.uses = std::move(uses);
            inst.defs.push_back(reg(vreg(id)));
            // Several runs collect in a temporary: the result's register may
            // be a source's.
            if (!one) inst.temps_gpr = 1;
            return;
        }
        case Op::CounterAdd: {
            Step step;
            step.inst = id;
            step.imm = in.imm;
            if (!counter_[id]) {
                // K: an ordinary value.
                step.kind = Kind::KernelAdd;
                const auto operand = vreg(in.operands[0]);
                auto& inst = emit(std::move(step));
                inst.uses.push_back(reg(operand));
                inst.defs.push_back(same(vreg(id)));
                return;
            }
            step.kind = Kind::CounterAdd;
            emit(std::move(step));
            return;
        }
        case Op::Budget: {
            Step step;
            step.kind = Kind::Budget;
            step.inst = id;
            step.imm = in.imm;
            step.reason = static_cast<std::uint8_t>(t3::Reason::Budget);
            auto& inst = emit(std::move(step));
            // K: C + (K - context.K) + P against the room.
            if (in.operands[1] != t3::none) inst.uses.push_back(reg(vreg(in.operands[1])));
            add_state(inst, in.state);
            return;
        }
        case Op::BudgetHeld:
            // A Budget that holds (tier3_chunk.cpp): nothing to test.
            return;
        case Op::FrameEnter: {
            if ((in.flags & t3::Charged) == 0) refuse("the cells of a call that is not inlined");
            Step step;
            step.kind = Kind::FrameEnter;
            step.inst = id;
            step.imm = in.imm;
            step.reason = static_cast<std::uint8_t>(t3::Reason::Exits);
            auto& inst = emit(std::move(step));
            inst.temps_gpr = 2;
            add_state(inst, in.state);
            return;
        }
        case Op::FrameLeave: {
            Step step;
            step.kind = Kind::FrameLeave;
            step.inst = id;
            step.imm = in.imm;
            emit(std::move(step));
            return;
        }
        case Op::LoopBound: {
            const auto counter = use_as(in.operands[2], mir::RegClass::Gpr);
            const auto limit = use_as(in.operands[3], mir::RegClass::Gpr);
            Step step;
            step.kind = Kind::LoopBound;
            step.inst = id;
            step.imm = in.imm;
            step.index = in.aux;
            step.width = in.lifted.width;
            auto& inst = emit(std::move(step));
            inst.uses.push_back(reg(counter));
            inst.uses.push_back(reg(limit));
            if (in.operands[1] != t3::none) inst.uses.push_back(reg(vreg(in.operands[1])));
            // The bound is computed onto the counter; the distance to the
            // limit needs a register of its own.
            inst.defs.push_back(same(vreg(id)));
            inst.temps_gpr = 1;
            return;
        }
        case Op::SwitchCheck:
        case Op::Guard: {
            if (const auto c = in.operands[0]; in.op == Op::Guard && fused_[c]) {
                auto step = lift_step(c);
                step.kind = Kind::GuardCompare;
                step.reason = static_cast<std::uint8_t>(t3::Reason::Guards);
                const auto shape = lift_shape(f_.insts[c].lifted, step);
                const auto uses = lift_uses(f_.insts[c], shape);
                auto& inst = emit(std::move(step));
                attach_lift(inst, f_.insts[c], shape, uses, false);
                add_state(inst, in.state);
                return;
            }
            const auto operand = use_as(in.operands[0], mir::RegClass::Gpr);
            Step step;
            step.kind = in.op == Op::SwitchCheck ? Kind::SwitchCheck : Kind::Guard;
            step.inst = id;
            step.imm = in.imm;
            step.reason = static_cast<std::uint8_t>(in.op == Op::SwitchCheck ? t3::Reason::Selectors : t3::Reason::Guards);
            auto& inst = emit(std::move(step));
            inst.uses.push_back(reg(operand));
            add_state(inst, in.state);
            return;
        }
        case Op::StateCall: {
            Step step;
            step.inst = id;
            if ((in.flags & t3::CheckReference) != 0) {
                step.kind = Kind::CheckReference;
                step.index = static_cast<std::uint32_t>(in.imm);
                step.reason = static_cast<std::uint8_t>(t3::Reason::References);
                const auto operand = use_as(in.operands[0], mir::RegClass::Gpr);
                auto& inst = emit(std::move(step));
                inst.uses.push_back(fixed(operand, rdx));
                inst.clobbers_gpr = caller_saved_gpr;
                inst.clobbers_xmm = allocatable_xmm;
                inst.is_call = true;
                add_state(inst, in.state);
                return;
            }
            step.kind = Kind::StateCall;
            step.index = in.aux;
            step.reason = static_cast<std::uint8_t>(t3::Reason::StateTraps);
            if (in.aux >= f_.exits.size()) refuse("an exit out of range");
            const auto* exit = f_.exits[in.aux];
            if (t3::task_variant(f_.variant) && exit && exit->kind == nvr::ExitKind::Scheduler &&
                exit->scheduler == nvr::SchedulerOp::Take && in.count == 1 && in.type.type == t3::Type::Int) {
                // The builder passes the type of the receiving slot, even
                // when the operation came from an inlined callee.
                const auto& type = f_.insts[f_.extras[in.extra]];
                if (type.op == Op::Const && type.imm < nvr::absent) {
                    step.kind = Kind::Take;
                    step.index = static_cast<std::uint32_t>(type.imm);
                    auto& inst = emit(std::move(step));
                    inst.defs.push_back(reg(vreg(id)));
                    add_state(inst, in.state);
                    return;
                }
            }
            auto& inst = emit(std::move(step));
            add_arguments(inst, in);
            if (in.type.type != t3::Type::None) inst.defs.push_back(fixed(vreg(id), rax));
            inst.clobbers_gpr = caller_saved_gpr;
            inst.clobbers_xmm = allocatable_xmm;
            inst.is_call = true;
            add_state(inst, in.state);
            return;
        }
        case Op::WriteBack: {
            Step step;
            step.kind = Kind::WriteBack;
            step.inst = id;
            step.state = in.state;
            auto& inst = emit(std::move(step));
            // Uses in the order of the state: slot values, then flag values.
            const auto& state = f_.states[in.state];
            if (state.slots.size() != f_.slot_count || state.flags.size() != f_.slot_count) {
                refuse("a frame state without one entry per slot");
            }
            auto& written = out_.steps[inst.opcode];
            const auto value = [&](std::uint32_t v) {
                if (known(v)) {
                    written.state_constants.emplace_back(v, known_value(v));
                } else {
                    inst.uses.push_back(any(vreg(v)));
                }
            };
            for (const auto& slot : state.slots) {
                if (slot.kind == t3::StateSlot::Kind::Value) value(static_cast<std::uint32_t>(slot.value));
            }
            for (const auto& flag : state.flags) {
                if (flag.kind == t3::StateFlag::Kind::Value) value(flag.value);
            }
            inst.temps_gpr = 1;
            return;
        }
        case Op::Helper:
        case Op::Call: {
            Step step;
            step.kind = in.op == Op::Helper ? Kind::Helper : Kind::Call;
            step.inst = id;
            step.index = in.aux;
            step.imm = in.imm;
            if (in.aux >= f_.exits.size()) refuse("an exit out of range");
            auto& inst = emit(std::move(step));
            add_arguments(inst, in);
            // K, stored into the context before the call.
            if (in.operands[1] != t3::none) inst.uses.push_back(any(vreg(in.operands[1])));
            inst.defs.push_back(fixed(vreg(id), rax));
            inst.clobbers_gpr = in.op == Op::Helper ? caller_saved_gpr : allocatable_gpr;
            inst.clobbers_xmm = allocatable_xmm;
            inst.is_call = true;
            return;
        }
        case Op::Return: {
            Step step;
            step.kind = Kind::Return;
            step.inst = id;
            step.reason = static_cast<std::uint8_t>(t3::Reason::Exits);
            step.b_constant = in.operands[1] != t3::none;  // whether a value is returned
            // index: the words after the first (NVR 1.7), whose uses follow the
            // value's, before K's.
            step.index = in.count;
            const auto value =
                in.operands[1] != t3::none ? use_as(in.operands[1], mir::RegClass::Gpr) : mir::VReg{};
            std::vector<mir::VReg> rest;
            for (std::uint32_t i = 0; i < in.count; ++i) rest.push_back(use_as(f_.extras[in.extra + i], mir::RegClass::Gpr));
            auto& inst = emit(std::move(step));
            if (in.operands[1] != t3::none) inst.uses.push_back(fixed(value, rsi));
            for (const auto word : rest) inst.uses.push_back(any(word));
            if (in.operands[2] != t3::none) inst.uses.push_back(any(vreg(in.operands[2])));
            inst.clobbers_gpr = caller_saved_gpr;
            inst.clobbers_xmm = allocatable_xmm;
            inst.is_call = true;
            add_state(inst, in.state);
            return;
        }
        case Op::Leave: {
            Step step;
            step.kind = Kind::Leave;
            step.inst = id;
            step.imm = in.imm;
            auto& inst = emit(std::move(step));
            if (in.operands[1] != t3::none) inst.uses.push_back(any(vreg(in.operands[1])));
            inst.clobbers_gpr = caller_saved_gpr;
            inst.clobbers_xmm = allocatable_xmm;
            inst.is_call = true;
            return;
        }
        case Op::Deopt: {
            Step step;
            step.kind = Kind::Deopt;
            step.inst = id;
            step.reason = static_cast<std::uint8_t>(t3::Reason::Exits);
            add_state(emit(std::move(step)), in.state);
            return;
        }
        case Op::Jump:
            if (f_.blocks[block_of_[id]].succs.size() != 1) refuse("a jump without one successor");
            return;
        case Op::Branch: {
            if (f_.blocks[block_of_[id]].succs.size() != 2) refuse("a branch without two successors");
            const auto c = in.operands[0];
            if (fused_[c]) {
                auto step = lift_step(c);
                step.kind = Kind::CompareBranch;
                if (const auto bits = match_bit_test(f_.insts[c], block_of_[id])) {
                    const auto x = use_as(bits->x, mir::RegClass::Gpr);
                    step.test = bits->bits;
                    emit(std::move(step)).uses.push_back(reg(x));
                    return;
                }
                const auto shape = lift_shape(f_.insts[c].lifted, step);
                const auto uses = lift_uses(f_.insts[c], shape);
                auto& inst = emit(std::move(step));
                attach_lift(inst, f_.insts[c], shape, uses, false);
                return;
            }
            const auto operand = use_as(c, mir::RegClass::Gpr);
            Step step;
            step.kind = Kind::Branch;
            step.inst = id;
            emit(std::move(step)).uses.push_back(reg(operand));
            return;
        }
        case Op::Switch: {
            const auto operand = use_as(in.operands[0], mir::RegClass::Gpr);
            Step step;
            step.kind = Kind::Switch;
            step.inst = id;
            step.imm = f_.blocks[block_of_[id]].succs.size();
            emit(std::move(step)).uses.push_back(reg(operand));
            return;
        }
        case Op::Dispatch: {
            if (in.imm >= f_.dispatch_tables.size()) refuse("a dispatch table out of range");
            const auto& table = f_.dispatch_tables[in.imm];
            const auto succs = f_.blocks[block_of_[id]].succs.size();
            if (table.fallback >= succs) refuse("a dispatch exit out of range");
            for (const auto& [tag, exit] : table.exits) {
                if (exit >= succs) refuse("a dispatch exit out of range");
            }
            const auto operand = use_as(in.operands[0], mir::RegClass::Gpr);
            Step step;
            step.kind = Kind::Dispatch;
            step.inst = id;
            step.imm = in.imm;
            emit(std::move(step)).uses.push_back(reg(operand));
            return;
        }
        default: lower_heap(id, in); return;
        }
        refuse("an operation the code generator does not handle");
    }

    // ---- heap access ------------------------------------------------------

    // The deoptimization reason of a heap check (as the IR interpreter's).
    static std::uint8_t heap_reason(const t3::Inst& in) {
        return static_cast<std::uint8_t>((in.flags & t3::ReferenceCheck) != 0 ? t3::Reason::References : t3::Reason::StateTraps);
    }

    // A heap check, read or write: registers for entries, data, indices and
    // values, a memory operand allowed for a length and a storage width.
    void lower_heap(std::uint32_t id, const t3::Inst& in) {
        // The payload of a direct heap store can stay in its own register
        // file. Other heap operands and helper arguments use general registers.
        const auto payload = in.op == Op::StoreElement && in.imm >= 4 ? 3U : in.op == Op::StoreField ? 1U
                           : in.op == Op::StoreGlobal ? 0U : std::size(in.operands);
        std::map<std::uint32_t, mir::VReg> bits;
        const auto in_gpr = [&](std::uint32_t v) {
            if (v != t3::none && v < f_.insts.size() && home_class(v) == mir::RegClass::Xmm) {
                bits.emplace(canon(v), use_as(v, mir::RegClass::Gpr));
            }
        };
        for (unsigned i = 0; i < std::size(in.operands); ++i) {
            if (i != payload) in_gpr(in.operands[i]);
        }
        if (in.op == Op::Select) {
            for (std::uint32_t i = 0; i < in.count; ++i) in_gpr(f_.extras[in.extra + i]);
        }
        const auto value = [&](std::uint32_t v) {
            const auto found = v == t3::none ? bits.end() : bits.find(canon(v));
            return found != bits.end() ? found->second : vreg(v);
        };
        Step step;
        step.inst = id;
        step.imm = in.imm;
        const auto use = [&](mir::Inst& inst, unsigned k) {
            inst.uses.push_back(reg(k == payload ? vreg(in.operands[k]) : value(in.operands[k])));
        };
        const auto def = [&](mir::Inst& inst) { inst.defs.push_back(reg(vreg(id))); };
        switch (in.op) {
        case Op::Lookup: {
            step.kind = Kind::Lookup;
            step.reason = heap_reason(in);
            auto& inst = emit(std::move(step));
            use(inst, 0);
            def(inst);
            add_state(inst, in.state);
            return;
        }
        case Op::CheckNotNil:
        case Op::CheckKind:
        case Op::CheckInit: {
            step.kind = in.op == Op::CheckNotNil ? Kind::CheckNotNil : in.op == Op::CheckKind ? Kind::CheckKind : Kind::CheckInit;
            step.reason = heap_reason(in);
            step.index = static_cast<std::uint32_t>(in.imm);
            if (in.op == Op::CheckKind) {
                if (in.imm >= f_.type_tests.size()) refuse("a type test out of range");
                const auto& source = f_.insts[canon(in.operands[0])];
                if (source.op == Op::Lookup && (source.imm & 1U) == 0 && source.operands[0] != t3::none) {
                    const auto& producer = f_.insts[canon(source.operands[0])];
                    if (producer.op == Op::AllocObject && producer.aux < f_.exits.size()) {
                        const auto& test = f_.type_tests[in.imm];
                        const auto layout = f_.exits[producer.aux]->immediate;
                        if (test.kind == static_cast<std::uint8_t>(nvm::EntryKind::Object) &&
                            (test.any_type || std::binary_search(test.types.begin(), test.types.end(), layout))) {
                            return;
                        }
                    }
                }
                // An entry from a lookup that does not let nil through is
                // never 0.
                step.checked = !(source.op == Op::Lookup && (source.imm & 1U) == 0);
            }
            auto& inst = emit(std::move(step));
            use(inst, 0);
            add_state(inst, in.state);
            return;
        }
        case Op::CheckIndex: {
            step.kind = Kind::CheckIndex;
            step.reason = heap_reason(in);
            step.a_width = width_of(in.operands[0]);
            step.b_width = width_of(in.operands[1]);
            const bool constant = known(in.operands[1]) && simm32(known_value(in.operands[1])) &&
                                  static_cast<std::int64_t>(known_value(in.operands[1])) >= 0;
            if (constant) {
                step.b_constant = true;
                step.b_value = known_value(in.operands[1]);
            }
            auto& inst = emit(std::move(step));
            use(inst, 0);
            if (!constant) inst.uses.push_back(any(value(in.operands[1])));
            add_state(inst, in.state);
            return;
        }
        case Op::CheckGlobalInit: {
            step.kind = Kind::CheckGlobalInit;
            step.reason = heap_reason(in);
            add_state(emit(std::move(step)), in.state);
            return;
        }
        case Op::TestKind: {
            if (in.imm >= f_.type_tests.size()) refuse("a type test out of range");
            step.kind = Kind::TestKind;
            step.index = static_cast<std::uint32_t>(in.imm);
            auto& inst = emit(std::move(step));
            use(inst, 0);
            def(inst);
            inst.temps_gpr = 1;
            return;
        }
        case Op::LoadTag:
        case Op::LoadField:
        case Op::LoadLength:
        case Op::LoadData:
        case Op::LoadStorage:
        case Op::LoadVersion: {
            if (fused_[id]) return;
            step.kind = in.op == Op::LoadTag      ? Kind::LoadTag
                        : in.op == Op::LoadField  ? Kind::LoadField
                        : in.op == Op::LoadLength ? Kind::LoadLength
                        : in.op == Op::LoadData   ? Kind::LoadData
                        : in.op == Op::LoadStorage ? Kind::LoadStorage
                                                   : Kind::LoadVersion;
            step.index = in.aux;
            auto& inst = emit(std::move(step));
            use(inst, 0);
            def(inst);
            return;
        }
        case Op::LoadElement:
        case Op::StoreElement: {
            if (in.imm != 1 && in.imm != 2 && in.imm != 4 && in.imm != 8) refuse("an element width out of range");
            step.kind = in.op == Op::LoadElement ? Kind::LoadElement : Kind::StoreElement;
            step.ref_write = (in.flags & t3::RefWrite) != 0;
            const bool fixed_storage =
                in.imm == 8 || (known(in.operands[2]) && known_value(in.operands[2]) == in.imm);
            step.b_constant = fixed_storage;
            if (in.op == Op::LoadElement && fused_[in.operands[0]]) {
                step.from_entry = true;
                auto& inst = emit(std::move(step));
                inst.uses.push_back(reg(value(f_.insts[in.operands[0]].operands[0])));
                use(inst, 1);
                def(inst);
                return;
            }
            auto& inst = emit(std::move(step));
            use(inst, 0);
            use(inst, 1);
            if (!fixed_storage) inst.uses.push_back(any(value(in.operands[2])));
            if (in.op == Op::StoreElement) {
                use(inst, 3);
                // Keep the owner live only for reference stores. A merged
                // pointer without a unique LoadData retains the coarse barrier.
                const auto& data = f_.insts[in.operands[0]];
                if ((in.flags & t3::RefWrite) && data.op == Op::LoadData)
                    inst.uses.push_back(reg(value(data.operands[0])));
            } else def(inst);
            return;
        }
        case Op::LoadGlobal: {
            step.kind = Kind::LoadGlobal;
            def(emit(std::move(step)));
            return;
        }
        case Op::ResultWord: {
            step.kind = Kind::ResultWord;
            step.imm = in.imm;
            def(emit(std::move(step)));
            return;
        }
        case Op::StoreGlobal: {
            step.kind = Kind::StoreGlobal;
            use(emit(std::move(step)), 0);
            return;
        }
        case Op::StoreField: {
            step.kind = Kind::StoreField;
            step.index = in.aux;
            step.ref_write = (in.flags & t3::RefWrite) != 0;
            auto& inst = emit(std::move(step));
            use(inst, 0);
            use(inst, 1);
            return;
        }
        case Op::Select: {
            step.kind = Kind::Select;
            step.imm = in.count;
            auto& inst = emit(std::move(step));
            use(inst, 0);
            for (std::uint32_t i = 0; i < in.count; ++i) inst.uses.push_back(any(value(f_.extras[in.extra + i])));
            def(inst);
            return;
        }
        case Op::Widen: {
            step.kind = Kind::Widen;
            auto& inst = emit(std::move(step));
            inst.uses.push_back(fixed(value(in.operands[0]), rsi));
            inst.uses.push_back(fixed(value(in.operands[1]), rdx));
            inst.uses.push_back(fixed(value(in.operands[2]), rcx));
            inst.clobbers_gpr = caller_saved_gpr;
            inst.clobbers_xmm = allocatable_xmm;
            inst.is_call = true;
            return;
        }
        case Op::TextEqual: {
            step.kind = Kind::TextEqual;
            auto& inst = emit(std::move(step));
            use(inst, 0);
            use(inst, 1);
            def(inst);
            inst.temps_gpr = 2;
            inst.temps_xmm = 1;
            return;
        }
        case Op::TextKernel: {
            step.kind = Kind::TextKernel;
            step.index = in.aux;
            step.reason = static_cast<std::uint8_t>(t3::Reason::Budget);
            auto& inst = emit(std::move(step));
            use(inst, 1);
            use(inst, 2);
            def(inst);
            inst.temps_gpr = 2;
            add_state(inst, in.state);
            return;
        }
        case Op::PureKernel: {
            // Uses: K with the charge, then the arguments where the calling
            // convention takes them, a text as its entry and its length.
            if (in.imm >= kernels::kKernelCount) refuse("a kernel out of range");
            const auto& info = kernels::kKernels[in.imm];
            if (!t3::detail::pure_kernel(info) || in.count != t3::detail::pure_kernel_operands(info)) {
                refuse("a kernel that is not called directly");
            }
            static constexpr std::uint8_t gprs[] = {rdi, rsi, rdx, rcx, r8, r9};
            std::vector<mir::Operand> uses;
            std::size_t gpr = 0;
            std::uint8_t xmm = 0;
            std::uint32_t next = in.extra;
            for (std::size_t p = 0; p < t3::detail::pure_kernel_arguments(info); ++p) {
                if (info.params[p] == kernels::Kind::F64) {
                    uses.push_back(fixed(use_as(f_.extras[next++], mir::RegClass::Xmm), xmm++));
                    continue;
                }
                const auto words = info.params[p] == kernels::Kind::Text ? 2 : 1;
                for (int w = 0; w < words; ++w) {
                    uses.push_back(fixed(use_as(f_.extras[next++], mir::RegClass::Gpr), gprs[gpr++]));
                }
            }
            step.kind = Kind::PureKernel;
            step.index = in.aux;
            step.imm = in.imm;
            step.reason = static_cast<std::uint8_t>(t3::Reason::Budget);
            const auto steps = use_as(in.operands[2], mir::RegClass::Gpr);
            auto& inst = emit(std::move(step));
            inst.uses.push_back(reg(steps));
            inst.uses.insert(inst.uses.end(), uses.begin(), uses.end());
            inst.defs.push_back(fixed(vreg(id), t3::detail::pure_kernel_result(info) == kernels::Kind::F64 ? 0 : rax));
            inst.clobbers_gpr = caller_saved_gpr;
            inst.clobbers_xmm = allocatable_xmm;
            inst.is_call = true;
            add_state(inst, in.state);
            return;
        }
        case Op::TextRun: {
            // Uses: the index, the end, the list, the text, and K.
            step.kind = Kind::TextRun;
            step.index = in.aux;
            step.imm = in.imm;
            auto& inst = emit(std::move(step));
            use(inst, 2);
            if (const auto literal = literal_of(in); literal != t3::none) {
                // Uses: the index, the list, and K.
                out_.steps[inst.opcode].literal = &f_.literals.at(literal);
                inst.uses.push_back(reg(value(f_.extras[in.extra])));
                if (in.operands[1] != t3::none) use(inst, 1);
                def(inst);
                inst.temps_gpr = 2;
                inst.clobbers_xmm = allocatable_xmm;
                return;
            }
            out_.steps[inst.opcode].to_length = runs_to_length(in);
            use(inst, 3);
            for (std::uint32_t i = 0; i < 2; ++i) inst.uses.push_back(reg(value(f_.extras[in.extra + i])));
            if (in.operands[1] != t3::none) use(inst, 1);
            def(inst);
            inst.temps_gpr = 3;
            // Growing the list is a call.
            inst.clobbers_xmm = allocatable_xmm;
            return;
        }
        case Op::RunCounter: return;
        case Op::RunByte: {
            step.kind = Kind::RunByte;
            step.imm = in.imm;
            auto& inst = emit(std::move(step));
            for (unsigned k = 0; k < 3; ++k) use(inst, k);
            inst.uses.push_back(any(value(in.operands[3])));
            def(inst);
            inst.temps_gpr = 1;
            return;
        }
        case Op::AllocObject:
        case Op::Append:
        case Op::FastOp: {
            if (in.aux >= f_.exits.size()) refuse("an exit out of range");
            step.kind = in.op == Op::AllocObject ? Kind::AllocObject
                        : in.op == Op::Append    ? Kind::Append
                                                 : Kind::FastOp;
            step.index = in.aux;
            step.state = in.state;
            step.ref_write = (in.flags & t3::RefWrite) != 0;
            if (in.op == Op::Append && in.operands[2] != t3::none) {
                // The value may not fit the storage unless its type fits the
                // declared width (imm bytes), which the storage never is below.
                const auto& type = f_.insts[in.operands[2]].type;
                const unsigned bits = type.type == t3::Type::Int ? type.width : 64U;
                step.checked = !(in.imm >= 8 || bits <= 8 * in.imm);
            }
            auto& inst = emit(std::move(step));
            auto& made = out_.steps[inst.opcode];
            if (in.op == Op::Append) {
                use(inst, 1);
                if (in.operands[2] != t3::none) use(inst, 2);
                else made.words = in.count - 1;
            }
            // Its value stands for nothing, so it has no register.
            const bool removal = in.op == Op::FastOp && t3::removes_last(in.imm);
            if (removal) use(inst, 1);
            for (std::uint32_t i = 0; i < in.count; ++i) inst.uses.push_back(any(vreg(f_.extras[in.extra + i])));
            made.arguments = in.count;
            out_.argument_words = std::max(out_.argument_words, in.count);
            const auto has_def = in.op == Op::AllocObject || (in.op == Op::FastOp && !removal);
            // An inline text slice (tier3_emit's text_slice) takes six.
            const bool slice = in.op == Op::FastOp && (in.imm & 0xFFU) == static_cast<std::uint64_t>(t3::FastOpKind::TextSlice) &&
                               in.count == 3;
            // So do the text of an integer (int_text) and a join of texts
            // (concat_text), as long as the code may grow by it; a join
            // without them is a call.
            const auto fast_kind = static_cast<t3::FastOpKind>(in.op == Op::FastOp ? in.imm & 0xFFU : 0U);
            const bool small_text = in.op == Op::FastOp &&
                                    ((fast_kind == t3::FastOpKind::IntText && ((in.imm >> 40) & 0xFFU) != 0) ||
                                     (fast_kind == t3::FastOpKind::ConcatText && inline_join(in.count)));
            // An inline empty list (tier3_emit's empty_list) takes four.
            const bool empty_list = in.op == Op::FastOp &&
                                    (in.imm & 0xFFU) == static_cast<std::uint64_t>(t3::FastOpKind::AllocCollection) &&
                                    in.count == 0 && ((in.imm >> 40) & 1U) != 0;
            const auto temps = in.op == Op::AllocObject ? 4U
                             : in.op == Op::Append      ? 3U
                             : removal                  ? 2U
                             : slice || small_text      ? 6U
                             : empty_list               ? 4U
                                                        : 1U;
            if (f_.states[in.state].caller != t3::none) {
                // Inside inlined code the slow path materializes every frame
                // of the state from its values, as a deoptimization stub does.
                made.inlined = true;
                if (has_def) def(inst);
                inst.temps_gpr = temps;
                inst.clobbers_xmm = allocatable_xmm;
                add_state(inst, in.state);
                return;
            }
            const auto& state = f_.states[in.state];
            if (state.slots.size() != f_.slot_count || state.flags.size() != f_.slot_count) {
                refuse("a frame state without one entry per slot");
            }
            const auto value = [&](std::uint32_t v) {
                if (known(v)) made.state_constants.emplace_back(v, known_value(v));
                else inst.uses.push_back(any(vreg(v)));
            };
            for (const auto& slot : state.slots) {
                if (slot.kind == t3::StateSlot::Kind::Value) value(static_cast<std::uint32_t>(slot.value));
            }
            for (const auto& flag : state.flags) {
                if (flag.kind == t3::StateFlag::Kind::Value) value(flag.value);
            }
            if (state.kernel_steps != t3::none) {
                made.b_constant = true;
                inst.uses.push_back(any(vreg(state.kernel_steps)));
            }
            if (has_def) def(inst);
            inst.temps_gpr = temps;
            inst.clobbers_xmm = allocatable_xmm;
            return;
        }
        default: break;
        }
        refuse("an operation the code generator does not handle");
    }

    // Whether a join of `count` texts is made inline. More than four count
    // against long_join_texts_.
    bool inline_join(std::uint32_t count) {
        if (count <= 4) return true;
        if (count > t3::max_fast_concat || count > long_join_texts_) return false;
        long_join_texts_ -= count;
        out_.long_join_texts += count;
        return true;
    }

    // The operands of a Lift (or a fused compare), in the register files its
    // shape names; copies into the other file are made before it.
    std::vector<mir::Operand> lift_uses(const t3::Inst& in, const LiftShape& shape) {
        using U = LiftShape::Use;
        std::vector<mir::Operand> uses;
        const auto operand = [&](U use, std::uint32_t v, bool xmm, bool memory) {
            switch (use) {
            case U::None:
            case U::Immediate: return;
            case U::Register: {
                const auto r = use_as(v, file(xmm));
                uses.push_back(memory ? any(r) : reg(r));
                return;
            }
            case U::Rax: uses.push_back(fixed(use_as(v, mir::RegClass::Gpr), rax)); return;
            case U::Rcx: uses.push_back(fixed(use_as(v, mir::RegClass::Gpr), rcx)); return;
            }
        };
        operand(shape.a, in.operands[0], shape.a_xmm, false);
        operand(shape.b, in.operands[1], shape.b_xmm, shape.b_memory);
        return uses;
    }

    void attach_lift(mir::Inst& inst, const t3::Inst& in, const LiftShape& shape, const std::vector<mir::Operand>& uses,
                     bool with_def) {
        using D = LiftShape::Def;
        inst.uses = uses;
        const auto self = static_cast<std::uint32_t>(&in - f_.insts.data());
        switch (with_def ? shape.def : D::None) {
        case D::None: break;
        case D::Register: inst.defs.push_back(reg(vreg(self))); break;
        case D::SameAsA: inst.defs.push_back(same(vreg(self))); break;
        case D::Rax: inst.defs.push_back(fixed(vreg(self), rax)); break;
        case D::Rdx: inst.defs.push_back(fixed(vreg(self), rdx)); break;
        }
        inst.temps_gpr = shape.temps;
        inst.temps_xmm = shape.xmm_temps;
        inst.clobbers_gpr = shape.clobbers;
    }

    // ---- spill homes ----------------------------------------------------------

    // A recovery-only entry value with its original frame slot as a home
    // need not stay live from the entry to every check. The home proof below
    // already excludes writes and overlapping call results while it is live.
    // Give each use block its own load when most use blocks are in loops.
    // The allocator leaves recovery-only values in loops in memory, and an
    // EntryLoad into its own frame slot emits nothing. Loads elsewhere can
    // require instructions, so keep the original load when those blocks
    // predominate. Keep the IR value named by the state unchanged.
    void defer_entry_state_loads() {
        auto& fn = out_.function;
        const auto nv = fn.vreg_count;
        std::vector<std::uint8_t> eligible(nv, 0), used(nv, 0);
        std::vector<mir::Inst> loads(nv);
        std::vector<std::uint8_t> in_loop(fn.blocks.size(), 0);
        std::vector<std::uint32_t> loop_uses(nv, 0), other_uses(nv, 0), last_use_block(nv, t3::none);
        for (const auto b : order_) in_loop[mir_of_[b]] = in_loop_[b];
        for (const auto& block : fn.blocks) {
            for (const auto& inst : block.insts) {
                const auto& step = out_.steps[inst.opcode];
                if (step.kind != Kind::EntryLoad || inst.defs.size() != 1) continue;
                const auto v = inst.defs[0].vreg;
                if (v.cls != mir::RegClass::Gpr || fn.spill_home[v.id] != static_cast<std::int32_t>(step.index)) continue;
                eligible[v.id] = 1;
                loads[v.id] = inst;
            }
        }
        for (std::uint32_t b = 0; b < fn.blocks.size(); ++b) {
            const auto& block = fn.blocks[b];
            const auto record_use = [&](std::uint32_t v) {
                if (last_use_block[v] == b) return;
                last_use_block[v] = b;
                ++(in_loop[b] ? loop_uses[v] : other_uses[v]);
            };
            for (const auto& phi : block.phis) {
                for (const auto v : phi.inputs) eligible[v.id] = 0;
            }
            for (const auto& inst : block.insts) {
                const bool write_back = out_.steps[inst.opcode].kind == Kind::WriteBack;
                for (const auto& u : inst.uses) {
                    if (write_back && !in_loop[b]) record_use(u.vreg.id);
                    else eligible[u.vreg.id] = 0;
                }
                for (const auto& u : inst.state_uses) record_use(u.vreg.id);
            }
        }
        for (std::uint32_t v = 0; v < nv; ++v) eligible[v] &= loop_uses[v] > other_uses[v];
        // A home proves that spilling this value is a valid frame write,
        // not that another value cannot temporarily use the same slot. A
        // deferred load additionally needs the original bits to remain there.
        std::vector<std::uint32_t> home_value(f_.slot_count, t3::none);
        std::vector<std::uint8_t> shared_home(f_.slot_count, 0);
        for (std::uint32_t v = 0; v < nv; ++v) {
            const auto home = fn.spill_home[v];
            if (home < 0) continue;
            auto& value = home_value[home];
            if (value != t3::none && value != value_of_[v]) shared_home[home] = 1;
            value = value_of_[v];
        }
        for (std::uint32_t v = 0; v < nv; ++v) {
            if (eligible[v] && shared_home[fn.spill_home[v]]) eligible[v] = 0;
        }
        if (std::none_of(eligible.begin(), eligible.end(), [](auto x) { return x != 0; })) return;
        std::vector<std::uint32_t> local(nv, t3::none);
        std::fill(last_use_block.begin(), last_use_block.end(), t3::none);
        for (std::uint32_t b = 0; b < fn.blocks.size(); ++b) {
            auto& block = fn.blocks[b];
            std::vector<mir::Inst> insts;
            for (auto& inst : block.insts) {
                if (out_.steps[inst.opcode].kind == Kind::EntryLoad && eligible[inst.defs[0].vreg.id]) continue;
                const auto materialize = [&](mir::Operand& u) {
                    const auto v = u.vreg.id;
                    if (v >= nv || !eligible[v]) return;
                    if (last_use_block[v] == b) {
                        u.vreg.id = local[v];
                        return;
                    }
                    auto load = loads[v];
                    if (used[v]) {
                        u.vreg.id = fresh(value_of_[v]);
                        fn.spill_home[u.vreg.id] = fn.spill_home[v];
                    }
                    used[v] = 1;
                    last_use_block[v] = b;
                    local[v] = u.vreg.id;
                    load.defs[0].vreg = u.vreg;
                    insts.push_back(std::move(load));
                };
                for (auto& u : inst.state_uses) materialize(u);
                if (out_.steps[inst.opcode].kind == Kind::WriteBack) {
                    for (auto& u : inst.uses) materialize(u);
                }
                insts.push_back(std::move(inst));
            }
            block.insts = std::move(insts);
        }
        fn.vreg_count = static_cast<std::uint32_t>(fn.classes.size());
        // Preserve the original homes and their long-lifetime proof: choosing
        // new homes after shortening the lifetimes could reuse a source slot.
        out_.canon_vreg.resize(fn.vreg_count, 0);
    }

    // A virtual register gets the frame slot r of the physical frame as its
    // stack location (its spill home, design 8.3) only when every spill of
    // it there is a valid write-back:
    //
    // 1. wherever it is live at an instruction that shows the frame to
    //    reference code (WriteBack, Helper, Call), that instruction's state
    //    says slot r holds this value, or that r is unchanged and the value
    //    is r's entry value;
    // 2. wherever it is live at a check, the check's state does not say r is
    //    unchanged unless the value is r's entry value (the stub would
    //    leave the spilled value in the frame);
    // 3. it is not live after a call whose result slot is r (the callee's
    //    return writes r);
    // 4. no state reachable from its definition says r is unchanged, unless
    //    it is r's entry value: a spill writes slot r, and the write stays
    //    after the value dies, where the builder's rule for unchanged entries
    //    (no WriteBack or call result may have written the slot) does not
    //    see it. This is a forward dataflow over the frame slots from every
    //    definition of a value with home r other than r's entry load, with
    //    nothing that ends it; a slot where it reaches a state that says the
    //    slot is unchanged (or a Leave) keeps no home but its entry values;
    // 5. no load of r's entry value can run after its definition, unless it
    //    is that value: the allocator may spill it between the two, and the
    //    load would read the spilled value. The entry blocks load one slot
    //    after another, so a value that moves to a slot loaded later (two
    //    variables that swap) is where this happens.
    //
    // Rule 1 is "r's current SSA value is this value wherever it is live",
    // read from the frame states; rules 2 to 4 keep every state's unchanged
    // entries true of the frame, and rule 5 the entry loads.
    void assign_homes() {
        auto& fn = out_.function;
        const auto nv = fn.vreg_count;
        if (nv == 0) return;
        const auto nb = fn.blocks.size();
        const std::size_t words = (nv + 63) / 64;
        using Bits = std::vector<std::uint64_t>;
        const auto set = [](Bits& b, std::uint32_t v) { b[v / 64] |= std::uint64_t{1} << (v % 64); };
        const auto clear = [](Bits& b, std::uint32_t v) { b[v / 64] &= ~(std::uint64_t{1} << (v % 64)); };
        const auto has = [](const Bits& b, std::uint32_t v) { return ((b[v / 64] >> (v % 64)) & 1U) != 0; };
        // Liveness: live out of each block (phi inputs live out of their
        // predecessor), to a fixed point.
        std::vector<Bits> live_in(nb, Bits(words, 0)), live_out(nb, Bits(words, 0));
        const auto transfer = [&](std::uint32_t b, Bits live) {
            const auto& block = fn.blocks[b];
            for (auto j = block.insts.size(); j > 0; --j) {
                const auto& inst = block.insts[j - 1];
                for (const auto& d : inst.defs) clear(live, d.vreg.id);
                for (const auto& u : inst.uses) set(live, u.vreg.id);
                for (const auto& u : inst.state_uses) set(live, u.vreg.id);
            }
            for (const auto& phi : block.phis) clear(live, phi.def.id);
            return live;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (auto b = nb; b > 0; --b) {
                const auto block_id = static_cast<std::uint32_t>(b - 1);
                const auto& block = fn.blocks[block_id];
                Bits out(words, 0);
                for (const auto s : block.succs) {
                    for (std::size_t w = 0; w < words; ++w) out[w] |= live_in[s][w];
                    const auto& preds = fn.blocks[s].preds;
                    const auto k = static_cast<std::size_t>(std::find(preds.begin(), preds.end(), block_id) - preds.begin());
                    for (const auto& phi : fn.blocks[s].phis) set(out, phi.inputs.at(k).id);
                }
                auto in = transfer(block_id, out);
                if (out != live_out[block_id] || in != live_in[block_id]) {
                    live_out[block_id] = std::move(out);
                    live_in[block_id] = std::move(in);
                    changed = true;
                }
            }
        }
        // Candidates: the slot whose entry load the value is, and the slots
        // states name it for.
        const auto entry_slot = [&](std::uint32_t v) -> std::uint32_t {
            const auto& in = f_.insts[value_of_[v]];
            return in.op == Op::EntryLoad ? static_cast<std::uint32_t>(in.imm) : t3::none;
        };
        std::vector<std::vector<std::uint32_t>> candidates(nv);
        for (std::uint32_t v = 0; v < nv; ++v) {
            if (entry_slot(v) != t3::none) candidates[v].push_back(entry_slot(v));
        }
        // Only the states of the physical frame name its slots; an inlined
        // level's slots are another frame's.
        for (const auto& state : f_.states) {
            if (state.caller != t3::none || state.function != f_.function) continue;
            for (std::uint32_t r = 0; r < state.slots.size(); ++r) {
                const auto& slot = state.slots[r];
                if (slot.kind != t3::StateSlot::Kind::Value) continue;
                const auto x = canon(static_cast<std::uint32_t>(slot.value));
                if (vreg_.empty() || x >= vreg_.size() || vreg_[x] == t3::none) continue;
                candidates[vreg_[x]].push_back(r);
            }
        }
        // States that do not need a slot's value say it is dead there, so a
        // value carried between two loops may be named by none while the
        // phis it is joined with are. It takes their slots as candidates (the
        // rules below hold for it as for them): with another stack location
        // every edge between them would copy it from memory to memory.
        for (bool changed = true; changed;) {
            changed = false;
            const auto join = [&](std::uint32_t to, std::uint32_t from) {
                if (!candidates[to].empty() || candidates[from].empty()) return;
                candidates[to] = candidates[from];
                changed = true;
            };
            for (const auto& block : fn.blocks) {
                for (const auto& phi : block.phis) {
                    for (const auto& input : phi.inputs) {
                        join(phi.def.id, input.id);
                        join(input.id, phi.def.id);
                    }
                }
            }
        }
        // A deferred float value (Function::frame_canon) may hold the
        // hardware's NaN, which no frame slot may hold where reference code
        // reads the frame (a spill can come after the write-back before a
        // call): a move into its home stores the canonical NaN in place of a
        // NaN (Lowered::canon_vreg), which keeps the value a NaN exactly
        // where the reference's is.
        //
        // The frame is read as it is only by reference code that runs after
        // a WriteBack, at a Helper or a Call (an allocation's or append's
        // slow path writes the frame back itself, in the cold code that
        // canonicalizes in place, as every WriteBack does for a value in its
        // home). A spill between the WriteBack and that instruction, which
        // may hold other instructions, stores into the frame after the
        // canonical write, and only a value live at the WriteBack or at the
        // instruction (before or after it) can be spilled there. The other
        // values' homes are canonicalized where the frame is written, so a
        // move into one stores the bits as they are.
        out_.canon_vreg.assign(nv, 0);
        std::vector<std::uint8_t> read_by_reference(nv, 0);
        {
            for (std::uint32_t b = 0; b < nb; ++b) {
                const auto& block = fn.blocks[b];
                auto here = live_out[b];
                for (auto j = block.insts.size(); j > 0; --j) {
                    const auto& inst = block.insts[j - 1];
                    const auto after = here;
                    for (const auto& d : inst.defs) clear(here, d.vreg.id);
                    for (const auto& u : inst.uses) set(here, u.vreg.id);
                    for (const auto& u : inst.state_uses) set(here, u.vreg.id);
                    const auto kind = out_.steps[inst.opcode].kind;
                    if (kind != Kind::WriteBack && kind != Kind::Helper && kind != Kind::Call) continue;
                    for (std::size_t w = 0; w < words; ++w) {
                        for (auto bits = here[w] | after[w]; bits != 0; bits &= bits - 1) {
                            read_by_reference[64 * w + static_cast<unsigned>(std::countr_zero(bits))] = 1;
                        }
                    }
                }
            }
        }
        for (std::uint32_t v = 0; v < nv; ++v) {
            const auto x = value_of_[v];
            if (fn.classes[v] == mir::RegClass::Xmm && x < f_.frame_canon.size() && read_by_reference[v]) {
                out_.canon_vreg[v] = f_.frame_canon[x];
            }
        }
        std::vector<std::vector<std::uint8_t>> allowed(nv);
        for (std::uint32_t v = 0; v < nv; ++v) {
            auto& c = candidates[v];
            std::sort(c.begin(), c.end());
            c.erase(std::unique(c.begin(), c.end()), c.end());
            allowed[v].assign(c.size(), 1);
        }
        const auto forbid = [&](std::uint32_t v, const std::function<bool(std::uint32_t)>& bad) {
            for (std::size_t k = 0; k < candidates[v].size(); ++k) {
                if (allowed[v][k] && bad(candidates[v][k])) allowed[v][k] = 0;
            }
        };
        for (std::uint32_t b = 0; b < nb; ++b) {
            const auto& block = fn.blocks[b];
            auto live = live_out[b];
            for (auto j = block.insts.size(); j > 0; --j) {
                const auto& inst = block.insts[j - 1];
                const auto after = live;
                for (const auto& d : inst.defs) clear(live, d.vreg.id);
                for (const auto& u : inst.uses) set(live, u.vreg.id);
                for (const auto& u : inst.state_uses) set(live, u.vreg.id);
                const auto& step = out_.steps[inst.opcode];
                const bool observer = step.kind == Kind::WriteBack || step.kind == Kind::Helper || step.kind == Kind::Call ||
                                      step.kind == Kind::AllocObject || step.kind == Kind::Append || step.kind == Kind::FastOp;
                const auto state_id = step.kind == Kind::Helper || step.kind == Kind::Call ? f_.insts[step.inst].state
                                                                                          : step.state;
                Bits around = live;
                for (std::size_t w = 0; w < words; ++w) around[w] |= after[w];
                const auto check = [&](std::uint32_t v) {
                    if (candidates[v].empty()) return;
                    if (state_id != t3::none) {
                        const auto& slots = f_.states[physical(state_id)].slots;
                        const auto x = value_of_[v];
                        forbid(v, [&](std::uint32_t r) {
                            const auto& entry = slots[r];
                            if (entry.kind == t3::StateSlot::Kind::Unchanged) return entry_slot(v) != r;
                            if (!observer) return false;
                            return !(entry.kind == t3::StateSlot::Kind::Value &&
                                     canon(static_cast<std::uint32_t>(entry.value)) == x);
                        });
                    }
                    if (step.kind == Kind::Call && has(after, v)) {
                        // The slots a multi-word result fills (NVR 1.7).
                        const auto result = f_.exits[step.index]->result_slot;
                        const auto found = f_.call_results.find(static_cast<std::uint32_t>(f_.insts[step.inst].imm));
                        const std::uint32_t words = found == f_.call_results.end() ? 1 : found->second;
                        forbid(v, [&](std::uint32_t r) { return r >= result && r - result < words; });
                    }
                };
                for (std::size_t w = 0; w < words; ++w) {
                    for (auto bits = around[w]; bits != 0; bits &= bits - 1) {
                        check(static_cast<std::uint32_t>(64 * w + static_cast<unsigned>(std::countr_zero(bits))));
                    }
                }
            }
        }
        for (std::uint32_t v = 0; v < nv; ++v) {
            for (std::size_t k = 0; k < candidates[v].size(); ++k) {
                if (allowed[v][k]) {
                    fn.spill_home[v] = static_cast<std::int32_t>(candidates[v][k]);
                    break;
                }
            }
        }
        // Rule 4: a slot that may hold a spilled value other than its entry
        // value where a state says it is unchanged (or at a Leave) loses
        // those homes, whether or not the value is live there.
        const auto slots = f_.slot_count;
        const std::size_t slot_words = (slots + 63) / 64;
        std::vector<Bits> dirty_in(nb, Bits(slot_words, 0));
        const auto dirt = [&](std::uint32_t v) -> std::uint32_t {
            const auto home = fn.spill_home[v];
            if (home < 0 || entry_slot(v) == static_cast<std::uint32_t>(home)) return t3::none;
            return static_cast<std::uint32_t>(home);
        };
        Bits violated(slot_words, 0);
        std::vector<std::uint8_t> precedes_load(nv, 0);  // rule 5, inside one block
        const auto run = [&](std::uint32_t b, Bits dirty, bool record) {
            const auto& block = fn.blocks[b];
            const auto before = dirty;
            for (const auto& phi : block.phis) {
                if (const auto r = dirt(phi.def.id); r != t3::none) set(dirty, r);
            }
            for (const auto& inst : block.insts) {
                const auto& step = out_.steps[inst.opcode];
                const auto state_id = step.kind == Kind::Helper || step.kind == Kind::Call ? f_.insts[step.inst].state
                                                                                          : step.state;
                if (record && state_id != t3::none) {
                    const auto& entries = f_.states[physical(state_id)].slots;
                    for (std::uint32_t r = 0; r < slots; ++r) {
                        if (has(dirty, r) && entries[r].kind == t3::StateSlot::Kind::Unchanged) set(violated, r);
                    }
                }
                if (record && step.kind == Kind::Leave) {
                    for (std::size_t w = 0; w < slot_words; ++w) violated[w] |= dirty[w];
                }
                if (record && step.kind == Kind::EntryLoad && has(dirty, step.index)) {
                    // Only the values defined before the load lose the home
                    // when no other block wrote the slot.
                    if (has(before, step.index)) set(violated, step.index);
                    const auto lose = [&](std::uint32_t v) {
                        if (dirt(v) == step.index) precedes_load[v] = 1;
                    };
                    for (const auto& phi : block.phis) lose(phi.def.id);
                    for (const auto* earlier = block.insts.data(); earlier != &inst; ++earlier) {
                        for (const auto& d : earlier->defs) lose(d.vreg.id);
                    }
                }
                for (const auto& d : inst.defs) {
                    if (const auto r = dirt(d.vreg.id); r != t3::none) set(dirty, r);
                }
            }
            return dirty;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t b = 0; b < nb; ++b) {
                const auto out = run(b, dirty_in[b], false);
                for (const auto s : fn.blocks[b].succs) {
                    for (std::size_t w = 0; w < slot_words; ++w) {
                        const auto merged = dirty_in[s][w] | out[w];
                        if (merged != dirty_in[s][w]) {
                            dirty_in[s][w] = merged;
                            changed = true;
                        }
                    }
                }
            }
        }
        for (std::uint32_t b = 0; b < nb; ++b) run(b, dirty_in[b], true);
        for (std::uint32_t v = 0; v < nv; ++v) {
            const auto r = dirt(v);
            if (r != t3::none && (has(violated, r) || precedes_load[v])) fn.spill_home[v] = -1;
        }
    }
};

} // namespace

unsigned lift_arity(const lift::Instruction& in) {
    switch (in.op) {
    case Opcode::Constant: return 0;
    case Opcode::Negate:
    case Opcode::Not:
    case Opcode::BitNot:
    case Opcode::Index:
    case Opcode::ConvertInteger:
    case Opcode::ValueHash:
    case Opcode::FloatNegate:
    case Opcode::FloatFromInteger:
    case Opcode::FloatToInteger:
    case Opcode::FloatConvert: return 1;
    default: return 2;
    }
}

bool constant_divisor(const lift::Instruction& in, std::uint64_t value) {
    if (value == 0) return true;
    if (!in.is_signed) return (value & (value - 1)) == 0;
    const auto y = lift::sign_extend(value, in.width);
    if (y == 1 || y == -1) return true;
    return y > 0 && (static_cast<std::uint64_t>(y) & (static_cast<std::uint64_t>(y) - 1)) == 0;
}

std::optional<ShortReciprocal> short_reciprocal(const lift::Instruction& in, const Step& step) {
    // A signed operand with bits above the width keeps them (lift::sign_extend).
    if (!step.b_constant || in.width > 32 || step.a_width > (in.is_signed ? in.width : 32U)) return std::nullopt;
    const auto y = in.is_signed ? lift::sign_extend(step.b_value, in.width) : static_cast<std::int64_t>(step.b_value);
    if (y < 3 || y > std::int64_t{0xFFFFFFFF}) return std::nullopt;
    const auto d = static_cast<std::uint64_t>(y);
    if ((d & (d - 1)) == 0) return std::nullopt;
    const auto s = static_cast<unsigned>(std::bit_width(d)) - 1;
    const auto power = std::uint64_t{1} << (32 + s);
    const auto excess = d - power % d;
    // |x| is at most 2^31, or below 2^32: the excess, which is below 2^(s+1),
    // has to stay below 2^shift / 2^31, or be at most 2^shift / 2^32.
    if (!in.is_signed && excess > (std::uint64_t{1} << s)) return std::nullopt;
    return ShortReciprocal{d, (power + excess) / d, 32 + s};
}

bool converts_in_place(const lift::Instruction& in, const Step& step) {
    if (in.is_signed) return in.width == 64 || (in.width == 32 && step.a_width <= 32);
    return step.a_width < 64;
}

LiftShape lift_shape(const lift::Instruction& in, const Step& step) {
    using U = LiftShape::Use;
    using D = LiftShape::Def;
    LiftShape shape;
    const unsigned n = lift_arity(in);
    shape.a = n >= 1 ? U::Register : U::None;
    shape.b = n >= 2 ? U::Register : U::None;
    const unsigned w = in.width;
    const bool fits = step.a_width <= w && (n < 2 || step.b_width <= w);
    const bool c = step.b_constant;
    const auto v = step.b_value;
    const auto evaluate = [&] {
        shape.evaluate = true;
        shape.def = D::Register;
        return shape;
    };
    if (is_float_op(in.op)) {
        // Binary32 and binary64 in XMM registers (design 7.1); the 16-bit
        // formats through lift::evaluate.
        switch (in.op) {
        case Opcode::FloatAdd:
        case Opcode::FloatSubtract:
        case Opcode::FloatMultiply:
        case Opcode::FloatDivide:
            if (!hardware_float(in.format)) return evaluate();
            shape.a_xmm = shape.b_xmm = shape.def_xmm = true;
            shape.def = features().avx ? D::Register : D::SameAsA;
            shape.b_memory = true;
            if (c) shape.b = U::Immediate;
            return shape;
        case Opcode::FloatEqual:
        case Opcode::FloatNotEqual:
        case Opcode::FloatGreater:
        case Opcode::FloatGreaterEqual:
            if (!hardware_float(in.format)) return evaluate();
            shape.a_xmm = shape.b_xmm = true;
            shape.b_memory = true;
            if (c) shape.b = U::Immediate;
            return shape;
        case Opcode::FloatLess:
        case Opcode::FloatLessEqual:
            // a < b is b > a: ucomis b, a, with b in a register (a temporary
            // for a constant).
            if (!hardware_float(in.format)) return evaluate();
            shape.a_xmm = shape.b_xmm = true;
            if (c) {
                shape.b = U::Immediate;
                shape.xmm_temps = 1;
            }
            return shape;
        case Opcode::FloatNegate:
            if (in.format == lift::FloatType::None) return evaluate();
            shape.def = D::SameAsA;
            if (hardware_float(in.format)) {
                shape.a_xmm = shape.def_xmm = true;
                if (features().avx) shape.def = D::Register;
            }
            return shape;
        case Opcode::FloatConvert:
            if (!hardware_float(in.format) || !hardware_float(in.to_format) || in.format == in.to_format) {
                return evaluate();
            }
            shape.a_xmm = shape.def_xmm = true;
            shape.xmm_temps = 1;
            return shape;
        case Opcode::FloatFromInteger:
            if (!hardware_float(in.to_format) || w == 0 || w > 64) return evaluate();
            shape.def_xmm = true;
            shape.temps = converts_in_place(in, step) ? 0 : 1;
            return shape;
        case Opcode::FloatToInteger:
            if (!hardware_float(in.format) || in.to_width == 0 || in.to_width > 64) return evaluate();
            shape.a_xmm = true;
            shape.temps = 1;
            return shape;
        default: return evaluate();
        }
    }
    if (in.op == Opcode::ValueHash && in.format != lift::FloatType::None) {
        if (!hardware_float(in.format)) return evaluate();
        shape.a_xmm = true;
        return shape;
    }
    if (w == 0 || w > 64) return evaluate();
    switch (in.op) {
    case Opcode::Constant: return shape;
    case Opcode::Add:
    case Opcode::Subtract: {
        const bool fast = w == 64 || (w == 32 && fits);
        if (fast) {
            shape.def = D::SameAsA;
            if (c && (w == 32 || simm32(v))) shape.b = U::Immediate;
            return shape;
        }
        if (!in.is_signed) {
            shape.def = D::SameAsA;
            if (c && simm32(v)) shape.b = U::Immediate;
            return shape;
        }
        if (fits) {
            shape.def = D::SameAsA;
            if (c) shape.b = U::Immediate;
            return shape;
        }
        shape.temps = 2;
        return shape;
    }
    case Opcode::AddWrapping:
    case Opcode::SubtractWrapping:
        shape.def = D::SameAsA;
        if (c && (w <= 32 || simm32(v))) shape.b = U::Immediate;
        return shape;
    case Opcode::Negate:
        shape.def = in.is_signed || !step.checked ? D::SameAsA : D::Register;
        return shape;
    case Opcode::Multiply:
        if (!step.checked) {
            // The wrapping 64-bit product, masked.
            shape.def = D::SameAsA;
            if (c && simm32(v)) shape.b = U::Immediate;
            return shape;
        }
        if (!in.is_signed && w == 64) {
            shape.a = U::Rax;
            shape.def = D::Rax;
            shape.clobbers = bit(rdx);
            return shape;
        }
        if (!in.is_signed && w <= 32 && fits && c && v != 0) {
            // The range check reads a before the three-operand imul.
            shape.def = D::Register;
            shape.b = U::Immediate;
            return shape;
        }
        if (!in.is_signed || w == 64 || (w == 32 && fits)) {
            shape.def = D::SameAsA;
            if (c && (w == 32 && in.is_signed ? true : simm32(v))) shape.b = U::Immediate;
            return shape;
        }
        if (fits) {
            shape.def = D::SameAsA;
            if (c) shape.b = U::Immediate;
            return shape;
        }
        shape.temps = 2;
        return shape;
    case Opcode::Divide:
    case Opcode::Remainder:
        if (c && constant_divisor(in, v)) {
            shape.b = U::Immediate;
            shape.def = D::SameAsA;
            return shape;
        }
        if (short_reciprocal(in, step)) {
            shape.b = U::Immediate;
            shape.def = D::SameAsA;
            if (in.is_signed && in.op == Opcode::Remainder) shape.temps = 1;
            return shape;
        }
        shape.a = U::Rax;
        shape.b = U::Rcx;
        shape.def = in.op == Opcode::Divide ? D::Rax : D::Rdx;
        shape.clobbers = (in.op == Opcode::Divide ? bit(rdx) : bit(rax)) | bit(rcx);
        return shape;
    case Opcode::Equal:
    case Opcode::NotEqual:
        if (c && simm32(v)) shape.b = U::Immediate;
        return shape;
    case Opcode::Less:
    case Opcode::LessEqual:
    case Opcode::Greater:
    case Opcode::GreaterEqual:
        if (!in.is_signed || w == 64) {
            if (c && simm32(v)) shape.b = U::Immediate;
            return shape;
        }
        if ((w == 32 || w == 16 || w == 8) && fits) {
            if (c) shape.b = U::Immediate;
            return shape;
        }
        if (fits) {
            if (c) shape.b = U::Immediate;
            shape.temps = 1;
            return shape;
        }
        shape.temps = 2;
        return shape;
    case Opcode::And:
    case Opcode::Or:
    case Opcode::Not:
    case Opcode::BitNot: shape.def = D::SameAsA; return shape;
    case Opcode::Index:
        // movsxd reads its operand from another register than it writes.
        shape.def = step.sign_index && w == 32 ? D::Register : D::SameAsA;
        return shape;
    case Opcode::BitAnd:
    case Opcode::BitOr:
    case Opcode::BitXor:
        shape.def = D::SameAsA;
        if (c && (simm32(v) || (in.op == Opcode::BitAnd && v <= 0xFFFFFFFFULL))) shape.b = U::Immediate;
        return shape;
    case Opcode::ShiftLeft:
    case Opcode::ShiftRight:
        if (c) {
            shape.b = U::Immediate;
            shape.def = D::SameAsA;
            return shape;
        }
        shape.b = U::Rcx;
        shape.temps = 1;
        return shape;
    case Opcode::ConvertInteger:
        if (in.to_width == 0 || in.to_width > 64) return evaluate();
        shape.def = D::SameAsA;
        return shape;
    case Opcode::ValueHash:
        shape.def = D::SameAsA;
        return shape;
    default: return evaluate();
    }
}

Lowered lower(const nvm::tier3::Function& function, const std::vector<std::uint32_t>& entries,
              std::uint32_t long_join_texts) {
    return Lowering(function, entries, long_join_texts).run();
}

std::vector<std::vector<std::uint32_t>> entry_units(const nvm::tier3::Function& function) {
    const auto count = static_cast<std::uint32_t>(function.entries.size());
    if (count == 0) refuse("a function without entries");
    for (std::uint32_t e = 0; e < count; ++e) {
        if (e >= function.blocks.size() || function.blocks[e].succs.size() != 1) {
            refuse("an entry block without one successor");
        }
    }
    // Entry 0 is a unit of its own, and so is every other entry: a function
    // starts at entry 0 with a frame that holds its parameters only, so the
    // initialized flag of every other slot is known there (simplify_phis),
    // which a join with an entry's frame, whose flags are the run's, would
    // lose for every value the code assigns (an entry at a loop head would
    // also add phis that are live through the loop, and an entry inside a
    // loop makes the code irreducible). The other entries' code is made when
    // a run first enters there.
    std::vector<std::vector<std::uint32_t>> units;
    for (std::uint32_t e = 0; e < count; ++e) units.push_back({e});
    return units;
}

} // namespace neura::jit::native
