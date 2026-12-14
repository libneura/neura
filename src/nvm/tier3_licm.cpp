#include "tier3_passes.hpp"
#include "tier3_frame_liveness.hpp"

#include "heap.hpp"
#include "lift/evaluate.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

// Loops, preheaders, and loop-invariant code motion with guarded loop
// entries (docs/runtime/NVM.md, "Execution tiers"). A loop is a natural loop
// whose header dominates its whole body; a loop the interpreter can enter
// anywhere but its header (a resume block inside it is an entry too) is left
// alone. Every entry into a loop's header, the entries from the interpreter
// included, passes through the loop's preheader, so what the preheader runs
// runs on every entry.
namespace neura::nvm::tier3::detail {

std::vector<Loop> find_loops(const Function& f, const Cfg& cfg) {
    const auto n = f.blocks.size();
    std::map<std::uint32_t, std::vector<std::uint32_t>> latches;
    for (const auto b : cfg.rpo) {
        for (const auto s : f.blocks[b].succs) {
            if (cfg.dominates(s, b)) latches[s].push_back(b);
        }
    }
    std::vector<Loop> loops;
    for (const auto& [header, ends] : latches) {
        Loop loop;
        loop.header = header;
        loop.latches = ends;
        loop.in_body.assign(n, 0);
        loop.in_body[header] = 1;
        std::vector<std::uint32_t> work;
        for (const auto latch : ends) {
            if (!loop.in_body[latch]) {
                loop.in_body[latch] = 1;
                work.push_back(latch);
            }
        }
        while (!work.empty()) {
            const auto x = work.back();
            work.pop_back();
            for (const auto p : f.blocks[x].preds) {
                if (!loop.in_body[p]) {
                    loop.in_body[p] = 1;
                    work.push_back(p);
                }
            }
        }
        bool single_entry = true;
        for (std::uint32_t b = 0; b < n; ++b) {
            if (!loop.in_body[b]) continue;
            loop.body.push_back(b);
            if (!cfg.dominates(header, b)) single_entry = false;
        }
        if (single_entry) loops.push_back(std::move(loop));
    }
    for (auto& loop : loops) {
        for (const auto& other : loops) {
            if (other.in_body[loop.header]) ++loop.depth;
        }
    }
    std::stable_sort(loops.begin(), loops.end(), [](const Loop& a, const Loop& b) { return a.depth > b.depth; });
    return loops;
}

std::uint32_t head_state(const Function& f, const Loop& loop) {
    const auto& header = f.blocks[loop.header];
    if (!header.image_start || header.entry != none) return none;
    // Fast path: header starts with Op::Budget.
    for (const auto id : header.insts) {
        const auto& in = f.insts[id];
        if (in.op == Op::Phi) continue;
        if (in.op == Op::Budget && in.state != none) {
            const auto& state = f.states[in.state];
            if (state.function == header.origin_function && state.block == header.origin_block) return in.state;
            return none;
        }
        break;
    }
    // Fallback: some loops place Op::Budget on a latch block rather than the
    // header. Any pre-commit deopt op before the first effect or CounterAdd
    // carries the exact entry state of header.origin_block, provided every SSA
    // value in its state chain is invariant or a header phi (so preheader_state
    // can remap it without violating SSA dominance).
    const Places places(f);
    const auto valid_value = [&](std::uint32_t v) {
        if (v == none) return true;
        if (v >= places.block.size()) return false;
        const auto b = places.block[v];
        if (b == none) return false;
        if (!loop.in_body[b]) return true;
        return b == loop.header && f.insts[v].op == Op::Phi;
    };
    const auto valid_chain = [&](std::uint32_t s) {
        for (std::uint32_t depth = 0; s != none; s = f.states[s].caller) {
            if (s >= f.states.size() || ++depth > 64) return false;
            const auto& st = f.states[s];
            if (!valid_value(st.blocks) || !valid_value(st.kernel_steps)) return false;
            for (const auto& slot : st.slots) {
                if (slot.kind == StateSlot::Kind::Value && !valid_value(static_cast<std::uint32_t>(slot.value))) {
                    return false;
                }
            }
            for (const auto& flag : st.flags) {
                if (flag.kind == StateFlag::Kind::Value && !valid_value(flag.value)) return false;
            }
        }
        return true;
    };
    for (const auto id : header.insts) {
        const auto& in = f.insts[id];
        if (in.op == Op::Phi) continue;
        if (in.op == Op::CounterAdd || is_effect(in)) break;
        if (precommit_deopt(in) && in.state != none && in.state < f.states.size()) {
            const auto& state = f.states[in.state];
            if (state.function == header.origin_function && state.block == header.origin_block &&
                valid_chain(in.state)) {
                return in.state;
            }
        }
    }
    return none;
}

std::uint32_t make_preheader(Function& f, const Loop& loop) {
    const auto h = loop.header;
    std::vector<std::uint32_t> entering;
    std::vector<std::uint32_t> back;
    for (std::uint32_t k = 0; k < f.blocks[h].preds.size(); ++k) {
        (loop.in_body[f.blocks[h].preds[k]] ? back : entering).push_back(k);
    }
    if (entering.empty()) throw std::logic_error("tier 3: a loop has no entry");
    if (entering.size() == 1) {
        const auto p = f.blocks[h].preds[entering[0]];
        if (f.blocks[p].preheader && f.blocks[p].succs.size() == 1) return p;
    }
    const auto old_preds = f.blocks[h].preds;
    const auto p = static_cast<std::uint32_t>(f.blocks.size());
    {
        Block block;
        block.origin_block = f.blocks[h].origin_block;
        block.origin_function = f.blocks[h].origin_function;
        block.loop_depth = f.blocks[h].loop_depth;
        block.preheader = true;
        f.blocks.push_back(std::move(block));
    }
    for (const auto k : entering) f.blocks[p].preds.push_back(old_preds[k]);
    std::vector<std::uint32_t> seen;
    for (const auto k : entering) {
        const auto x = old_preds[k];
        if (std::find(seen.begin(), seen.end(), x) != seen.end()) continue;
        seen.push_back(x);
        std::replace(f.blocks[x].succs.begin(), f.blocks[x].succs.end(), h, p);
    }
    // The header's phis take the entry operands from one phi of the
    // preheader (or the one value the entries share).
    std::vector<std::uint32_t> made;
    const auto header_insts = f.blocks[h].insts;
    for (const auto id : header_insts) {
        if (f.insts[id].op != Op::Phi) break;
        const auto old_extra = f.insts[id].extra;
        std::vector<std::uint32_t> operands;
        for (std::uint32_t k = 0; k < old_preds.size(); ++k) operands.push_back(f.extras[old_extra + k]);
        bool same = true;
        for (const auto k : entering) same = same && operands[k] == operands[entering[0]];
        std::uint32_t entry_value = operands[entering[0]];
        if (!same) {
            Inst phi;
            phi.op = Op::Phi;
            phi.type = f.insts[id].type;
            phi.origin_block = f.blocks[p].origin_block;
            phi.origin_function = f.blocks[p].origin_function;
            phi.extra = static_cast<std::uint32_t>(f.extras.size());
            phi.count = static_cast<std::uint32_t>(entering.size());
            for (const auto k : entering) f.extras.push_back(operands[k]);
            entry_value = static_cast<std::uint32_t>(f.insts.size());
            f.insts.push_back(phi);
            made.push_back(entry_value);
        }
        std::vector<std::uint32_t> now;
        for (std::uint32_t k = 0; k < old_preds.size(); ++k) {
            if (k == entering[0]) now.push_back(entry_value);
            else if (std::find(entering.begin(), entering.end(), k) == entering.end()) now.push_back(operands[k]);
        }
        auto& phi = f.insts[id];
        phi.count = static_cast<std::uint32_t>(now.size());
        for (std::size_t i = 0; i < now.size(); ++i) f.extras[old_extra + i] = now[i];
    }
    std::vector<std::uint32_t> preds;
    for (std::uint32_t k = 0; k < old_preds.size(); ++k) {
        if (k == entering[0]) preds.push_back(p);
        else if (std::find(entering.begin(), entering.end(), k) == entering.end()) preds.push_back(old_preds[k]);
    }
    f.blocks[h].preds = std::move(preds);
    Inst jump;
    jump.op = Op::Jump;
    jump.origin_block = f.blocks[p].origin_block;
    jump.origin_function = f.blocks[p].origin_function;
    const auto jump_id = static_cast<std::uint32_t>(f.insts.size());
    f.insts.push_back(jump);
    f.blocks[p].insts = made;
    f.blocks[p].insts.push_back(jump_id);
    f.blocks[p].succs.assign(1, h);
    return p;
}

std::uint32_t entry_operand(const Function& f, const Loop& loop, std::uint32_t phi) {
    const auto& header = f.blocks[loop.header];
    for (std::uint32_t k = 0; k < header.preds.size(); ++k) {
        const auto p = header.preds[k];
        if (f.blocks[p].preheader && !(p < loop.in_body.size() && loop.in_body[p])) {
            return f.extras[f.insts[phi].extra + k];
        }
    }
    // No preheader: the loop's one entering predecessor.
    for (std::uint32_t k = 0; k < header.preds.size(); ++k) {
        const auto p = header.preds[k];
        if (!(p < loop.in_body.size() && loop.in_body[p])) return f.extras[f.insts[phi].extra + k];
    }
    throw std::logic_error("tier 3: a loop has no entry");
}

std::uint32_t preheader_state(Function& f, const Loop& loop, std::uint32_t) {
    const auto source = head_state(f, loop);
    if (source == none) throw std::logic_error("tier 3: a loop has no entry state");
    std::map<std::uint32_t, std::uint32_t> phis;
    for (const auto id : f.blocks[loop.header].insts) {
        if (f.insts[id].op != Op::Phi) break;
        phis[id] = entry_operand(f, loop, id);
    }
    const auto map = [&](std::uint32_t v) {
        const auto found = phis.find(v);
        return found == phis.end() ? v : found->second;
    };
    const auto clone_chain = [&](auto&& self, std::uint32_t s) -> std::uint32_t {
        FrameState state = f.states[s];
        if (state.caller != none) state.caller = self(self, state.caller);
        if (state.blocks != none) state.blocks = map(state.blocks);
        if (state.kernel_steps != none) state.kernel_steps = map(state.kernel_steps);
        for (auto& slot : state.slots) {
            if (slot.kind == StateSlot::Kind::Value) slot.value = map(static_cast<std::uint32_t>(slot.value));
        }
        for (auto& flag : state.flags) {
            if (flag.kind == StateFlag::Kind::Value) flag.value = map(flag.value);
        }
        const auto id = static_cast<std::uint32_t>(f.states.size());
        f.states.push_back(std::move(state));
        return id;
    };
    return clone_chain(clone_chain, source);
}

bool loop_preflight_disabled(const Function& f, const Loop& loop, std::span<const LoopSite> checked_loops) {
    if (checked_loops.empty()) return false;
    const auto state = head_state(f, loop);
    if (state == none) return false;
    const auto& header = f.states[state];
    return std::ranges::find(checked_loops, LoopSite{header.function, header.block}) != checked_loops.end();
}

namespace {

const char* heap_kind_name(Op op) {
    switch (op) {
    case Op::CheckNotNil: return "nil";
    case Op::Lookup: return "lookup";
    case Op::CheckKind: return "kind";
    case Op::CheckInit: return "init";
    case Op::CheckIndex: return "bounds";
    default: return "global";
    }
}

// A pure op that is safe to run where it did not run before. An op a guard
// covers stays where the guard dominates it; a division whose check went
// stays where the check's proof held (a hardware division by zero traps).
bool hoistable_pure(const Inst& in) {
    if (in.guard != none) return false;
    switch (in.op) {
    case Op::RunConst:
    case Op::Mask:
    case Op::Gather: return true;
    case Op::Lift:
        return (in.flags & Checked) == 0 && in.lifted.op != lift::Opcode::Constant &&
               in.lifted.op != lift::Opcode::Divide && in.lifted.op != lift::Opcode::Remainder;
    default: return false;
    }
}

bool hoist_one(const nvr::Image& image, Function& f, const Cfg& cfg, const Loop& loop, Counts& counts,
               std::span<const LoopSite> checked_loops) {
    const Places places(f);
    const auto n = f.blocks.size();
    const bool has_state = head_state(f, loop) != none;
    // A header phi that only ever carries its own value holds what the
    // preheader gives it.
    std::vector<std::uint32_t> invariant_phis;
    {
        const auto& header = f.blocks[loop.header];
        for (const auto id : header.insts) {
            const auto& phi = f.insts[id];
            if (phi.op != Op::Phi) break;
            bool self = true;
            for (std::uint32_t k = 0; k < header.preds.size(); ++k) {
                if (loop.in_body[header.preds[k]] && f.extras[phi.extra + k] != id) self = false;
            }
            if (self) invariant_phis.push_back(id);
        }
    }
    std::vector<std::uint8_t> outside(f.insts.size(), 0);
    for (const auto id : invariant_phis) outside[id] = 1;
    // A constant in the body moves with the op that needs it.
    const auto is_outside = [&](std::uint32_t v) {
        if (v == none) return true;
        if (outside[v]) return true;
        const auto b = places.block[v];
        return b != none && (!loop.in_body[b] || f.insts[v].op == Op::Const);
    };
    // Whether an effect can run between the header and the start of a block,
    // along some path of the body (back edges to the header cut).
    std::vector<std::uint8_t> tainted(n, 0);
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto b : cfg.rpo) {
            if (!loop.in_body[b] || b == loop.header) continue;
            std::uint8_t in = 0;
            for (const auto p : f.blocks[b].preds) {
                if (!loop.in_body[p]) continue;
                std::uint8_t out = tainted[p];
                for (const auto id : f.blocks[p].insts) {
                    if (is_effect(f.insts[id])) out = 1;
                }
                in |= out;
            }
            if (in != tainted[b]) {
                tainted[b] = in;
                changed = true;
            }
        }
    }
    // What the loop writes of the heap: the heap reads and checks that may
    // leave it are those nothing in it changes (6.4, 6.6 of the design: a
    // helper, call or state call may free, collect, grow or write anything).
    bool safepoint = false;
    bool may_write_globals = false;
    bool widens = false;
    bool stable_for_preflight = !loop_preflight_disabled(f, loop, checked_loops);
    bool has_list_bounds = false;
    std::vector<std::uint64_t> fields;
    std::vector<std::uint64_t> globals;
    for (const auto b : loop.body) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (is_effect(in) && in.op != Op::StoreElement) stable_for_preflight = false;
            if (in.op == Op::CheckIndex && in.operands[1] != none && f.insts[in.operands[1]].op == Op::LoadLength) {
                has_list_bounds = true;
            }
            if (in.op == Op::Helper || in.op == Op::Call || in.op == Op::StateCall) {
                safepoint = true;
                may_write_globals = true;
            } else if (in.op == Op::AllocObject || in.op == Op::Append) {
                safepoint = true;
            }
            else if (in.op == Op::Widen) widens = true;
            else if (in.op == Op::StoreField) fields.push_back(in.imm);
            else if (in.op == Op::StoreGlobal) globals.push_back(in.imm);
        }
    }
    const auto written = [](const std::vector<std::uint64_t>& list, std::uint64_t index) {
        return std::find(list.begin(), list.end(), index) != list.end();
    };
    // A check that reaches the preheader proves the entry's kind. For field
    // reads, every layout it accepts must also contain the field at the
    // offset the generated load will use.
    std::vector<std::uint8_t> kind_checked(f.insts.size(), 0);
    std::multimap<std::uint32_t, std::uint32_t> object_checks;
    const auto note_kind_check = [&](const Inst& in) {
        const auto entry = in.operands[0];
        kind_checked[entry] = 1;
        const auto& lookup = f.insts[entry];
        const auto& test = f.type_tests[in.imm];
        if (lookup.op == Op::Lookup && lookup.imm == 0 && test.kind == static_cast<std::uint8_t>(EntryKind::Object) &&
            !test.any_type && !test.types.empty()) {
            object_checks.emplace(entry, in.imm);
        }
    };
    const auto layout_contains = [&](const Inst& read) {
        const auto [first, last] = object_checks.equal_range(read.operands[0]);
        return std::any_of(first, last, [&](const auto& check) {
            const auto& test = f.type_tests[check.second];
            return (read.aux == none || read.aux == test.words) &&
                   std::ranges::all_of(test.types, [&](std::uint32_t layout) {
                       return read.imm < image.layouts[layout].fields.size();
                   });
        });
    };
    for (std::uint32_t id = 0; id < f.insts.size(); ++id) {
        const auto& in = f.insts[id];
        const auto b = places.block[id];
        if (in.op == Op::CheckKind && b != none && !loop.in_body[b] && cfg.dominates(b, loop.header)) {
            note_kind_check(in);
        }
    }
    struct Move {
        std::uint32_t id;
        bool check;
        bool preflight = false;
    };
    std::vector<Move> plan;
    const char* first_refusal = nullptr;
    const auto refuse = [&](const char* reason) {
        if (!first_refusal) first_refusal = reason;
    };
    const auto check_refusal = [&](const Inst& in, bool on_every_path, bool effect_seen) -> const char* {
        if (!has_state) return "header has no reconstructible frame state";
        // Fixed-width element stores keep field flags, handles, lengths and
        // backing storage stable, including through aliases. The speculative
        // checks can fail only by resuming at the original header, before
        // any of the loop's steps or effects. A zero-trip loop then skips
        // its original checks, as does any path that never reaches a use.
        const bool preflight = stable_for_preflight && has_list_bounds && !safepoint && !widens &&
                               (in.op == Op::CheckNotNil || in.op == Op::Lookup || in.op == Op::CheckKind ||
                                in.op == Op::CheckInit || in.op == Op::CheckIndex);
        if (!preflight && !on_every_path) return "check does not execute on every back edge";
        if (!preflight && effect_seen) return "check follows a possible effect";
        if (in.guard != none) return "check depends on a guard";
        return nullptr;
    };
    for (const auto b : cfg.rpo) {
        if (!loop.in_body[b]) continue;
        bool effect_seen = tainted[b] != 0;
        bool on_every_path = true;
        for (const auto latch : loop.latches) on_every_path = on_every_path && cfg.dominates(b, latch);
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (is_effect(in)) {
                effect_seen = true;
                continue;
            }
            if (!is_outside(in.operands[0]) || !is_outside(in.operands[1]) || !is_outside(in.operands[2])) continue;
            if (in.op == Op::Gather || in.op == Op::Phi) {
                bool all = in.op == Op::Gather;
                for (std::uint32_t i = 0; i < in.count && all; i += 2) all = is_outside(f.extras[in.extra + i]);
                if (!all) continue;
            }
            const auto take_constants = [&] {
                for (const auto operand : in.operands) {
                    if (operand != none && f.insts[operand].op == Op::Const && !outside[operand] && places.block[operand] != none &&
                        loop.in_body[places.block[operand]]) {
                        outside[operand] = 1;
                        plan.push_back({operand, false});
                    }
                }
            };
            if (!is_outside(in.operands[3])) continue;
            if (hoistable_pure(in)) {
                take_constants();
                outside[id] = 1;
                plan.push_back({id, false});
            } else if (is_heap_check(in.op)) {
                // A check of values (nil, bounds) holds wherever they are the
                // same; one of an entry's liveness, kind or flags, or of a
                // global's flag, while nothing in the loop frees or
                // collects.
                const bool of_values = in.op == Op::CheckNotNil || in.op == Op::CheckIndex;
                const bool global_check = in.op == Op::CheckGlobalInit;
                if (const auto reason = check_refusal(in, on_every_path, effect_seen)) {
                    refuse(reason);
                } else if (global_check ? may_write_globals : (!of_values && safepoint)) {
                    refuse("loop may invalidate a heap check");
                } else {
                    take_constants();
                    if (in.op == Op::Lookup) outside[id] = 1;
                    if (in.op == Op::CheckKind) note_kind_check(in);
                    plan.push_back({id, true, !on_every_path || effect_seen});
                }
            } else if (is_heap_read(in.op) && in.op != Op::LoadElement) {
                if (in.op == Op::LoadGlobal ? may_write_globals : safepoint) {
                    refuse("loop may invalidate a heap read");
                    continue;
                }
                bool moves = true;
                switch (in.op) {
                case Op::LoadField: moves = !written(fields, in.imm) && layout_contains(in); break;
                case Op::LoadVersion: moves = kind_checked[in.operands[0]] != 0; break;
                case Op::LoadData:
                case Op::LoadStorage: moves = !widens; break;
                case Op::LoadGlobal: moves = !written(globals, in.imm); break;
                default: break;
                }
                if (moves) {
                    take_constants();
                    outside[id] = 1;
                    plan.push_back({id, false});
                    ++counts["licm.read"];
                } else {
                    refuse("heap read depends on mutable or unchecked storage");
                }
            } else if (in.op == Op::Lift && (in.flags & Checked) != 0 &&
                       !lift::float_opcode(in.lifted.op)) {
                if (const auto reason = check_refusal(in, on_every_path, effect_seen)) {
                    refuse(reason);
                } else {
                    take_constants();
                    outside[id] = 1;
                    plan.push_back({id, true});
                }
            }
        }
    }
    // A preheader only when something moves; the phis alone are not worth one.
    if (plan.empty()) {
        if (!first_refusal) first_refusal = invariant_phis.empty() ? "no movable invariant operation" : "only invariant phis";
        ++counts[std::string("licm.skip.") + first_refusal];
        return false;
    }
    const auto preheader = make_preheader(f, loop);
    Replacements repl(f.insts.size());
    for (const auto id : invariant_phis) repl.set(id, entry_operand(f, loop, id));
    repl.apply(f);
    {
        // The invariant phis are gone.
        auto& header = f.blocks[loop.header];
        std::vector<std::uint32_t> kept;
        for (const auto id : header.insts) {
            if (std::find(invariant_phis.begin(), invariant_phis.end(), id) == invariant_phis.end()) kept.push_back(id);
        }
        header.insts = std::move(kept);
    }
    std::uint32_t state = none;
    std::uint32_t preflight_state = none;
    for (const auto& m : plan) {
        if (!m.check) continue;
        auto& resume = m.preflight ? preflight_state : state;
        if (resume == none) {
            resume = preheader_state(f, loop, preheader);
            f.states[resume].loop_preflight = m.preflight;
        }
    }
    std::vector<std::uint8_t> moving(f.insts.size(), 0);
    for (const auto& m : plan) moving[m.id] = 1;
    for (auto& block : f.blocks) {
        bool any = false;
        for (const auto id : block.insts) any = any || moving[id];
        if (!any) continue;
        std::vector<std::uint32_t> kept;
        for (const auto id : block.insts) {
            if (!moving[id]) kept.push_back(id);
        }
        block.insts = std::move(kept);
    }
    auto& target = f.blocks[preheader].insts;
    for (const auto& m : plan) {
        if (m.check) {
            f.insts[m.id].state = m.preflight ? preflight_state : state;
            ++counts[is_heap_check(f.insts[m.id].op) ? std::string("licm.") + heap_kind_name(f.insts[m.id].op) : std::string("licm.check")];
        } else if (is_heap_read(f.insts[m.id].op)) {
        } else if (f.insts[m.id].op != Op::Const) {
            ++counts["licm.pure"];
        }
        target.insert(target.end() - 1, m.id);
    }
    return true;
}

} // namespace

bool hoist_invariants(const nvr::Image& image, Function& f, Counts& counts, std::span<const LoopSite> checked_loops) {
    std::vector<std::uint32_t> headers;
    {
        const Cfg cfg(f);
        for (const auto& loop : find_loops(f, cfg)) headers.push_back(loop.header);
    }
    bool any = false;
    for (const auto header : headers) {
        const Cfg cfg(f);
        const auto loops = find_loops(f, cfg);
        const auto found = std::find_if(loops.begin(), loops.end(), [&](const Loop& l) { return l.header == header; });
        if (found == loops.end()) continue;
        any |= hoist_one(image, f, cfg, *found, counts, checked_loops);
    }
    return any;
}

namespace {

std::uint32_t append_inst(Function& f, std::uint32_t block, Inst in, bool before_terminator = false) {
    const auto id = static_cast<std::uint32_t>(f.insts.size());
    f.insts.push_back(std::move(in));
    auto& insts = f.blocks[block].insts;
    if (before_terminator && !insts.empty()) insts.insert(insts.end() - 1, id);
    else insts.push_back(id);
    return id;
}

std::uint32_t make_const(Function& f, std::uint32_t block, std::uint64_t value, unsigned width,
                         std::uint32_t origin_block, std::uint32_t origin_function, bool before_terminator = false) {
    Inst in;
    in.op = Op::Const;
    in.type = {Type::Int, static_cast<std::uint8_t>(width)};
    in.imm = value;
    in.origin_block = origin_block;
    in.origin_function = origin_function;
    return append_inst(f, block, std::move(in), before_terminator);
}

std::uint32_t make_lift_bin(Function& f, std::uint32_t block, lift::Opcode op, unsigned width, bool is_signed,
                            ValueType type, std::uint32_t a, std::uint32_t b, std::uint32_t origin_block,
                            std::uint32_t origin_function, bool before_terminator = false) {
    Inst in;
    in.op = Op::Lift;
    in.type = type;
    in.operands[0] = a;
    in.operands[1] = b;
    in.lifted.op = op;
    in.lifted.width = static_cast<std::uint8_t>(width);
    in.lifted.is_signed = is_signed;
    in.origin_block = origin_block;
    in.origin_function = origin_function;
    return append_inst(f, block, std::move(in), before_terminator);
}

std::uint32_t make_widen64(Function& f, std::uint32_t block, std::uint32_t v, unsigned width, bool is_signed,
                           std::uint32_t origin_block, std::uint32_t origin_function, bool before_terminator = false) {
    if (width == 64 && f.insts[v].type.type == Type::Int && f.insts[v].type.width == 64) return v;
    Inst in;
    in.op = Op::Lift;
    in.type = {Type::Int, 64};
    in.operands[0] = v;
    in.lifted.op = lift::Opcode::ConvertInteger;
    in.lifted.width = static_cast<std::uint8_t>(width);
    in.lifted.is_signed = is_signed;
    in.lifted.to_width = 64;
    in.lifted.to_signed = is_signed;
    in.origin_block = origin_block;
    in.origin_function = origin_function;
    return append_inst(f, block, std::move(in), before_terminator);
}

std::uint32_t make_guard(Function& f, std::uint32_t block, std::uint32_t cond, std::uint32_t state,
                         std::uint32_t origin_block, std::uint32_t origin_function, bool before_terminator = false) {
    Inst in;
    in.op = Op::Guard;
    in.operands[0] = cond;
    in.state = state;
    in.flags = Checked;
    in.origin_block = origin_block;
    in.origin_function = origin_function;
    return append_inst(f, block, std::move(in), before_terminator);
}

std::uint32_t strip_index_cast(const Function& f, std::uint32_t v, unsigned width, bool is_signed) {
    for (unsigned depth = 0; depth < 4 && v != none; ++depth) {
        const auto& in = f.insts[v];
        if (in.op != Op::Lift || in.operands[0] == none) break;
        if (in.lifted.op == lift::Opcode::Index && in.lifted.width == width && in.lifted.is_signed == is_signed) {
            v = in.operands[0];
            continue;
        }
        if (in.lifted.op == lift::Opcode::ConvertInteger && in.lifted.width == width &&
            in.lifted.is_signed == is_signed && in.lifted.to_width >= width &&
            in.lifted.to_signed == is_signed) {
            v = in.operands[0];
            continue;
        }
        break;
    }
    return v;
}

bool safe_body_op(const Inst& in) {
    if ((in.flags & Checked) != 0 && in.op != Op::Budget) return false;
    switch (in.op) {
    case Op::Phi:
    case Op::Const:
    case Op::RunConst:
    case Op::Mask:
    case Op::Gather:
    case Op::Select:
    case Op::CounterAdd:
    case Op::Budget:
    case Op::Sqrt:
    case Op::Canon:
    case Op::LoadElement:
    case Op::StoreElement:
    case Op::LoadField:
    case Op::LoadLength:
    case Op::LoadData:
    case Op::LoadStorage:
    case Op::LoadGlobal:
    case Op::LoadTag:
    case Op::LoadVersion:
    case Op::Lift:
    case Op::Jump:
    case Op::Branch:
    case Op::Switch: return true;
    default: return false;
    }
}

bool rotate_and_promote_loop(Function& f, const Cfg& cfg, const Loop& loop, Counts& counts,
                             std::span<const LoopSite> checked_loops) {
    if (sampled_frame_replay_active()) return false;
    if (loop.latches.size() != 1) return false;
    const auto h = loop.header;
    const auto latch = loop.latches.front();
    if (f.blocks[h].budget_reserved) return false;
    const auto hstate_id = head_state(f, loop);
    if (hstate_id == none || loop_preflight_disabled(f, loop, checked_loops)) return false;

    const Places places(f);
    const auto is_invariant = [&](std::uint32_t v) {
        if (v == none) return true;
        const auto b = places.block[v];
        return b != none && !loop.in_body[b];
    };

    // Walk header chain h -> ... -> cond_block ending in Branch(cmp) exiting the loop.
    std::vector<std::uint32_t> header_chain;
    std::vector<std::uint8_t> in_header(f.blocks.size(), 0);
    std::uint32_t cond_block = h;
    std::uint32_t body_start = none;
    std::uint32_t old_exit = none;
    for (std::size_t hops = 0; hops < 8; ++hops) {
        if (!loop.in_body[cond_block] || in_header[cond_block]) return false;
        in_header[cond_block] = 1;
        header_chain.push_back(cond_block);
        const auto& succs = f.blocks[cond_block].succs;
        if (succs.size() == 2) {
            const bool s0_in = loop.in_body[succs[0]];
            const bool s1_in = loop.in_body[succs[1]];
            if (s0_in == s1_in) return false;
            body_start = s0_in ? succs[0] : succs[1];
            old_exit = s0_in ? succs[1] : succs[0];
            break;
        }
        if (succs.size() != 1 || succs[0] == h) return false;
        if (f.blocks[succs[0]].preds.size() != 1) return false;
        cond_block = succs[0];
    }
    if (body_start == none || old_exit == none || in_header[body_start]) return false;

    // Identify C and K counter chains from the header's entry state.
    const auto& hstate = f.states[hstate_id];
    const std::uint32_t c_phi = hstate.blocks;
    if (c_phi == none || places.block[c_phi] != h || f.insts[c_phi].op != Op::Phi) return false;
    const std::uint32_t k_head = hstate.kernel_steps;
    const bool has_k_phi = k_head != none && places.block[k_head] == h && f.insts[k_head].op == Op::Phi;

    // Verify header_chain contains only Phis (in h), Budget, CounterAdd (on C), Const, and cond_block's cmp + Branch.
    const auto& cond_insts = f.blocks[cond_block].insts;
    if (cond_insts.empty() || f.insts[cond_insts.back()].op != Op::Branch) return false;
    const std::uint32_t br_id = cond_insts.back();
    const std::uint32_t cmp_id = f.insts[br_id].operands[0];
    if (cmp_id == none || f.insts[cmp_id].op != Op::Lift || (f.insts[cmp_id].flags & Checked) != 0) return false;
    const auto& cmp_inst = f.insts[cmp_id];

    std::uint64_t header_steps = 0;
    std::uint32_t c_cur = c_phi;
    std::vector<std::uint32_t> header_c_adds;
    bool saw_budget = false;
    for (const auto b : header_chain) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.op == Op::Phi) {
                if (b != h) return false;
                continue;
            }
            if (in.op == Op::Budget) {
                saw_budget = true;
                continue;
            }
            if (in.op == Op::Jump || in.op == Op::Const) continue;
            if (in.op == Op::CounterAdd) {
                if (in.operands[0] != c_cur) return false;
                header_steps += in.imm;
                c_cur = id;
                header_c_adds.push_back(id);
                continue;
            }
            if (b == cond_block && (id == cmp_id || id == br_id)) continue;
            return false;
        }
    }
    if (!saw_budget) return false;
    const std::uint32_t c_after_header = c_cur;

    // Normalize loop continuation condition: enter body when (iv < limit) or (iv <= limit).
    const bool enter_on_true = f.blocks[cond_block].succs[0] == body_start;
    lift::Opcode cmp_op = cmp_inst.lifted.op;
    if (!enter_on_true) {
        switch (cmp_op) {
        case lift::Opcode::Less: cmp_op = lift::Opcode::GreaterEqual; break;
        case lift::Opcode::LessEqual: cmp_op = lift::Opcode::Greater; break;
        case lift::Opcode::Greater: cmp_op = lift::Opcode::LessEqual; break;
        case lift::Opcode::GreaterEqual: cmp_op = lift::Opcode::Less; break;
        default: return false;
        }
    }
    std::uint32_t lhs = cmp_inst.operands[0];
    std::uint32_t rhs = cmp_inst.operands[1];
    const unsigned iv_width = cmp_inst.lifted.width;
    const bool iv_signed = cmp_inst.lifted.is_signed;
    if (iv_width == 0 || iv_width > 64) return false;

    std::uint32_t iv = none;
    std::uint32_t limit = none;
    if (lhs != none && places.block[lhs] == h && f.insts[lhs].op == Op::Phi && is_invariant(rhs)) {
        iv = lhs;
        limit = rhs;
    } else if (rhs != none && places.block[rhs] == h && f.insts[rhs].op == Op::Phi && is_invariant(lhs)) {
        iv = rhs;
        limit = lhs;
        switch (cmp_op) {
        case lift::Opcode::Less: cmp_op = lift::Opcode::Greater; break;
        case lift::Opcode::LessEqual: cmp_op = lift::Opcode::GreaterEqual; break;
        case lift::Opcode::Greater: cmp_op = lift::Opcode::Less; break;
        case lift::Opcode::GreaterEqual: cmp_op = lift::Opcode::LessEqual; break;
        default: return false;
        }
    } else {
        return false;
    }
    if (cmp_op != lift::Opcode::Less && cmp_op != lift::Opcode::LessEqual) return false;
    if (iv == c_phi || (has_k_phi && iv == k_head)) return false;

    // Check latch pred index in h and match iv_next = iv + 1.
    std::uint32_t latch_pred_idx = none;
    for (std::uint32_t k = 0; k < f.blocks[h].preds.size(); ++k) {
        if (f.blocks[h].preds[k] == latch) {
            latch_pred_idx = k;
            break;
        }
    }
    if (latch_pred_idx == none) return false;
    const std::uint32_t iv_next = f.extras[f.insts[iv].extra + latch_pred_idx];
    if (iv_next == none || places.block[iv_next] == none || !loop.in_body[places.block[iv_next]]) return false;
    const auto& next_inst = f.insts[iv_next];
    if (next_inst.op != Op::Lift || (next_inst.flags & Checked) != 0) return false;
    if (next_inst.lifted.op != lift::Opcode::Add && next_inst.lifted.op != lift::Opcode::AddWrapping) return false;
    if (next_inst.lifted.width != iv_width) return false;
    std::uint32_t step_v = none;
    if (next_inst.operands[0] == iv) step_v = next_inst.operands[1];
    else if (next_inst.operands[1] == iv) step_v = next_inst.operands[0];
    else return false;
    if (step_v == none || f.insts[step_v].op != Op::Const || f.insts[step_v].imm != 1) return false;

    // Collect body blocks (everything in loop.body except header_chain).
    std::vector<std::uint32_t> body_blocks;
    std::vector<std::uint8_t> in_body_only(f.blocks.size(), 0);
    for (const auto b : cfg.rpo) {
        if (loop.in_body[b] && !in_header[b]) {
            body_blocks.push_back(b);
            in_body_only[b] = 1;
        }
    }
    if (body_blocks.empty() || body_blocks.front() != body_start || !in_body_only[latch]) return false;
    if (f.blocks[body_start].preds.size() != 1 || f.blocks[body_start].preds[0] != cond_block) return false;
    if (f.blocks[latch].succs.size() != 1 || f.blocks[latch].succs[0] != h) return false;
    if (f.blocks[latch].insts.empty() || f.insts[f.blocks[latch].insts.back()].op != Op::Jump) return false;

    // Verify body is acyclic, has no exits except latch -> h, and has only safe ops.
    bool straight_line = true;
    std::vector<std::uint8_t> is_c_val(f.insts.size(), 0);
    std::vector<std::uint8_t> is_k_val(f.insts.size(), 0);
    is_c_val[c_phi] = 1;
    for (const auto id : header_c_adds) is_c_val[id] = 1;
    if (k_head != none) is_k_val[k_head] = 1;

    std::map<std::uint32_t, std::uint64_t> block_c_steps;
    std::map<std::uint32_t, std::uint64_t> block_k_steps;
    bool has_interior_budget = false;
    std::set<std::uint32_t> written_datas;
    std::set<std::uint32_t> read_datas;
    bool all_write_datas_inv = true;

    for (const auto b : body_blocks) {
        const auto& block = f.blocks[b];
        if (b != latch) {
            if (block.succs.empty()) return false;
            if (block.succs.size() != 1) straight_line = false;
            for (const auto s : block.succs) {
                if (!in_body_only[s]) return false;
                if (cfg.dominates(s, b)) return false; // nested loop inside body
            }
        }
        std::uint64_t bc = 0, bk = 0;
        for (const auto id : block.insts) {
            const auto& in = f.insts[id];
            if (!safe_body_op(in)) return false;
            if (in.op == Op::Budget) has_interior_budget = true;
            if (in.op == Op::CounterAdd) {
                if (is_c_val[in.operands[0]]) {
                    is_c_val[id] = 1;
                    bc += in.imm;
                } else if (is_k_val[in.operands[0]]) {
                    is_k_val[id] = 1;
                    bk += in.imm;
                } else {
                    return false;
                }
            } else if (in.op == Op::Phi) {
                bool any_c = false, any_k = false;
                for (std::uint32_t j = 0; j < in.count; ++j) {
                    const auto opv = f.extras[in.extra + j];
                    if (is_c_val[opv]) any_c = true;
                    if (is_k_val[opv]) any_k = true;
                }
                if (any_c) is_c_val[id] = 1;
                if (any_k) is_k_val[id] = 1;
            } else if (in.op == Op::LoadElement) {
                if (in.aux == none && in.operands[0] != none && is_invariant(in.operands[0])) {
                    read_datas.insert(in.operands[0]);
                }
            } else if (in.op == Op::StoreElement) {
                if (in.aux != none || in.operands[0] == none || !is_invariant(in.operands[0])) {
                    all_write_datas_inv = false;
                } else {
                    written_datas.insert(in.operands[0]);
                }
            }
        }
        block_c_steps[b] = bc;
        block_k_steps[b] = bk;
    }

    // Check that latch C/K end values match c_phi / k_head latch operands.
    const std::uint32_t c_latch = f.extras[f.insts[c_phi].extra + latch_pred_idx];
    if (!is_c_val[c_latch]) return false;
    const std::uint32_t k_latch = has_k_phi ? f.extras[f.insts[k_head].extra + latch_pred_idx] : k_head;
    if (has_k_phi && !is_k_val[k_latch]) return false;

    // Compute maximum per-iteration C + K steps across the acyclic body.
    std::map<std::uint32_t, std::uint64_t> max_from;
    for (auto it = body_blocks.rbegin(); it != body_blocks.rend(); ++it) {
        const auto b = *it;
        std::uint64_t best = 0;
        if (b != latch) {
            for (const auto s : f.blocks[b].succs) best = std::max(best, max_from[s]);
        }
        max_from[b] = block_c_steps[b] + block_k_steps[b] + best;
    }
    const std::uint64_t per_iter_steps = header_steps + max_from[body_start];
    if (per_iter_steps == 0 || per_iter_steps > (1ULL << 20)) return false;

    // Verify no value defined in header_chain (except header phis and header C chain) is used outside header_chain.
    for (const auto b : cfg.rpo) {
        if (in_header[b]) continue;
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            const auto check_use = [&](std::uint32_t v) {
                if (v == none || places.block[v] == none || !in_header[places.block[v]]) return true;
                if (f.insts[v].op == Op::Phi && places.block[v] == h) return true;
                if (v == c_after_header) return true;
                return false;
            };
            for (const auto opv : in.operands) {
                if (!check_use(opv)) return false;
            }
            if (in.op == Op::Phi || in.op == Op::StateCall || in.op == Op::Helper || in.op == Op::Call ||
                in.op == Op::AllocObject || in.op == Op::Append || in.op == Op::Select || in.op == Op::Return) {
                for (std::uint32_t j = 0; j < in.count; ++j) {
                    if (!check_use(f.extras[in.extra + j])) return false;
                }
            } else if (in.op == Op::Gather) {
                for (std::uint32_t j = 0; j < in.count; j += 2) {
                    if (!check_use(f.extras[in.extra + j])) return false;
                }
            }
        }
    }
    // Also check FrameStates outside the loop don't reference header_chain temps (except header phis and c_after_header).
    for (std::uint32_t s = 0; s < f.states.size(); ++s) {
        // Only care about states used outside header_chain & body (interior Budgets will be deleted).
        bool used_outside = false;
        for (const auto b : cfg.rpo) {
            if (loop.in_body[b]) continue;
            for (const auto id : f.blocks[b].insts) {
                if (f.insts[id].state == s) used_outside = true;
            }
        }
        if (!used_outside) continue;
        const auto& st = f.states[s];
        const auto check_sv = [&](std::uint32_t v) {
            if (v == none || places.block[v] == none || !in_header[places.block[v]]) return true;
            if (f.insts[v].op == Op::Phi && places.block[v] == h) return true;
            if (v == c_after_header) return true;
            return false;
        };
        if (!check_sv(st.blocks) || !check_sv(st.kernel_steps)) return false;
        for (const auto& sl : st.slots) {
            if (sl.kind == StateSlot::Kind::Value && !check_sv(static_cast<std::uint32_t>(sl.value))) return false;
        }
        for (const auto& fl : st.flags) {
            if (fl.kind == StateFlag::Kind::Value && !check_sv(fl.value)) return false;
        }
    }

    // Check profitability: either removes dead-in-loop phis, removes interior budgets,
    // hoists invariant LoadElements, adds alias guards, or promotes carried elements.
    // Find which header phis are actually used inside body_blocks (ignoring interior Budgets).
    std::set<std::uint32_t> body_used_phis;
    body_used_phis.insert(iv);
    body_used_phis.insert(c_phi);
    if (has_k_phi) body_used_phis.insert(k_head);
    for (const auto b : body_blocks) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.op == Op::Budget) continue;
            const auto mark = [&](std::uint32_t v) {
                if (v != none && places.block[v] == h && f.insts[v].op == Op::Phi) body_used_phis.insert(v);
            };
            for (const auto opv : in.operands) mark(opv);
            if (in.op == Op::Phi || in.op == Op::Select) {
                for (std::uint32_t j = 0; j < in.count; ++j) mark(f.extras[in.extra + j]);
            } else if (in.op == Op::Gather) {
                for (std::uint32_t j = 0; j < in.count; j += 2) mark(f.extras[in.extra + j]);
            }
        }
    }
    // Transitive closure over kept header phis whose latch operand is another header phi.
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto p_id : std::vector<std::uint32_t>(body_used_phis.begin(), body_used_phis.end())) {
            const auto back = f.extras[f.insts[p_id].extra + latch_pred_idx];
            if (back != none && places.block[back] == h && f.insts[back].op == Op::Phi) {
                if (body_used_phis.insert(back).second) changed = true;
            }
        }
    }

    // Collect header phis to sink to exit_join (unused in body, back operand not another header phi).
    std::vector<std::uint32_t> sink_phis;
    for (const auto id : f.blocks[h].insts) {
        if (f.insts[id].op != Op::Phi) break;
        if (body_used_phis.contains(id)) continue;
        const auto back = f.extras[f.insts[id].extra + latch_pred_idx];
        if (back != none && places.block[back] == h && f.insts[back].op == Op::Phi) {
            body_used_phis.insert(id);
            continue;
        }
        sink_phis.push_back(id);
    }

    // Collect alias pairs, hoistable invariant LoadElements, and promotable carried elements.
    std::set<std::pair<std::uint32_t, std::uint32_t>> alias_pairs;
    const auto add_alias = [&](std::uint32_t a, std::uint32_t b) {
        if (a != b) alias_pairs.insert({std::min(a, b), std::max(a, b)});
    };

    std::vector<std::uint32_t> hoist_loads;
    if (all_write_datas_inv) {
        for (const auto rd : read_datas) {
            if (written_datas.contains(rd)) continue;
            for (const auto wd : written_datas) add_alias(rd, wd);
        }
        for (const auto b : body_blocks) {
            for (const auto id : f.blocks[b].insts) {
                const auto& in = f.insts[id];
                if (in.op != Op::LoadElement || in.aux != none) continue;
                if (!is_invariant(in.operands[0]) || !is_invariant(in.operands[1]) || !is_invariant(in.operands[2])) continue;
                if (written_datas.contains(in.operands[0])) continue;
                const bool guard_ok = (in.flags & BoundsProven) != 0 ||
                                      (in.guard != none && places.block[in.guard] != none && !loop.in_body[places.block[in.guard]] &&
                                       cfg.dominates(places.block[in.guard], h));
                if (!guard_ok) continue;
                hoist_loads.push_back(id);
            }
        }
    }

    struct Promoted {
        std::uint32_t data = none;
        std::uint32_t idx = none;
        std::uint32_t storage = none;
        ValueType type;
        std::uint32_t guard = none;
        std::uint16_t flags = 0;
        std::uint32_t origin_block = none;
        std::uint32_t origin_function = none;
        std::uint32_t disjoint_inv_base = none; // if != none, guard (init > disjoint_inv_base)
    };
    std::vector<Promoted> promoted;
    if (straight_line && all_write_datas_inv) {
        std::set<std::pair<std::uint32_t, std::uint32_t>> seen_keys;
        for (const auto b : body_blocks) {
            for (const auto id : f.blocks[b].insts) {
                const auto& in = f.insts[id];
                if (in.op != Op::StoreElement || in.aux != none || in.imm != 8) continue;
                const auto data = in.operands[0], idx = in.operands[1], storage = in.operands[2];
                if (!is_invariant(data) || !is_invariant(idx) || !is_invariant(storage)) continue;
                if (!seen_keys.insert({data, idx}).second) continue;
                const bool guard_ok = (in.flags & BoundsProven) != 0 ||
                                      (in.guard != none && places.block[in.guard] != none && !loop.in_body[places.block[in.guard]] &&
                                       cfg.dominates(places.block[in.guard], h));
                if (!guard_ok) continue;
                const auto val_type = f.insts[in.operands[3]].type;
                if (val_type.type != Type::F64 && !(val_type.type == Type::Int && val_type.width == 64)) continue;

                bool ok = true;
                bool needs_iv_disjoint = false;
                const auto inv_base = strip_index_cast(f, idx, iv_width, iv_signed);
                std::vector<std::pair<std::uint32_t, std::uint32_t>> needed_aliases;
                for (const auto b2 : body_blocks) {
                    for (const auto id2 : f.blocks[b2].insts) {
                        const auto& op2 = f.insts[id2];
                        if (op2.op != Op::LoadElement && op2.op != Op::StoreElement) continue;
                        if (op2.aux != none || op2.operands[0] == none) { ok = false; break; }
                        if (op2.operands[0] == data) {
                            if (op2.operands[1] == idx) {
                                if (op2.imm != 8 || op2.operands[2] != storage) { ok = false; break; }
                                const auto t2 = op2.op == Op::LoadElement ? op2.type : f.insts[op2.operands[3]].type;
                                if (t2 != val_type) { ok = false; break; }
                            } else {
                                // Must prove op2.idx != idx for every iteration.
                                const auto other_base = strip_index_cast(f, op2.operands[1], iv_width, iv_signed);
                                if (other_base == iv && is_invariant(inv_base) && f.insts[inv_base].type == f.insts[iv].type) {
                                    needs_iv_disjoint = true;
                                } else {
                                    ok = false;
                                    break;
                                }
                            }
                        } else {
                            if (!is_invariant(op2.operands[0])) { ok = false; break; }
                            needed_aliases.emplace_back(data, op2.operands[0]);
                        }
                    }
                    if (!ok) break;
                }
                if (!ok) continue;
                for (const auto& [a, b2] : needed_aliases) add_alias(a, b2);
                promoted.push_back({data, idx, storage, val_type, in.guard, static_cast<std::uint16_t>(in.flags & BoundsProven),
                                    in.origin_block, in.origin_function, needs_iv_disjoint ? inv_base : none});
            }
        }
    }

    // Cap alias pairs to keep code size tight.
    if (alias_pairs.size() > 32) {
        alias_pairs.clear();
        hoist_loads.clear();
        promoted.clear();
    }

    if (sink_phis.empty() && hoist_loads.empty() && promoted.empty() && !has_interior_budget && alias_pairs.empty()) {
        return false;
    }

    // Commit to transforming this loop!
    const auto pre = make_preheader(f, loop);
    // Re-locate pre_k and latch_k after make_preheader.
    std::uint32_t pre_k = none, latch_k = none;
    for (std::uint32_t k = 0; k < f.blocks[h].preds.size(); ++k) {
        if (f.blocks[h].preds[k] == pre) pre_k = k;
        else if (f.blocks[h].preds[k] == latch) latch_k = k;
    }
    if (pre_k == none || latch_k == none || f.blocks[h].preds.size() != 2) return false;

    const auto pf_state = preheader_state(f, loop, pre);
    f.states[pf_state].loop_preflight = true;
    const auto c_in = f.states[pf_state].blocks;
    const auto k_in = f.states[pf_state].kernel_steps;
    const auto init_val = f.extras[f.insts[iv].extra + pre_k];
    const auto orig_block = f.blocks[h].origin_block;
    const auto orig_func = f.blocks[h].origin_function;
    const auto loop_depth = f.blocks[h].loop_depth;

    const auto new_block = [&](std::uint32_t depth, bool img_start = false) {
        Block blk;
        blk.origin_block = orig_block;
        blk.origin_function = orig_func;
        blk.loop_depth = depth;
        blk.image_start = img_start;
        const auto bid = static_cast<std::uint32_t>(f.blocks.size());
        f.blocks.push_back(std::move(blk));
        return bid;
    };

    const auto loop_setup = new_block(loop_depth > 0 ? loop_depth - 1 : 0, true);
    const auto loop_reserve = new_block(loop_depth > 0 ? loop_depth - 1 : 0, true);
    const auto exit_zero = new_block(loop_depth > 0 ? loop_depth - 1 : 0, false);
    const auto exit_done = new_block(loop_depth > 0 ? loop_depth - 1 : 0, true);
    const auto exit_join = new_block(loop_depth > 0 ? loop_depth - 1 : 0, false);

    // 1. Update pre: replace Jump h with Branch(init < limit) -> (loop_setup, exit_zero).
    f.blocks[pre].insts.pop_back(); // remove Jump
    const auto pre_cmp = make_lift_bin(f, pre, cmp_op, iv_width, iv_signed, {Type::Int, 1}, init_val, limit,
                                       orig_block, orig_func);
    {
        Inst br;
        br.op = Op::Branch;
        br.operands[0] = pre_cmp;
        br.origin_block = orig_block;
        br.origin_function = orig_func;
        append_inst(f, pre, std::move(br));
        f.blocks[pre].succs = {loop_setup, exit_zero};
    }

    // 2. Populate loop_setup: compute exact trip count & reserve_steps, guard against overflow.
    f.blocks[loop_setup].preds = {pre};
    f.blocks[loop_setup].succs = {loop_reserve};
    if (cmp_op == lift::Opcode::LessEqual) {
        // Ensure limit < max_val so iv + 1 cannot wrap when iv == limit.
        const std::uint64_t max_val = iv_signed
                                          ? (iv_width == 64 ? 0x7FFFFFFFFFFFFFFFULL : ((std::uint64_t{1} << (iv_width - 1)) - 1))
                                          : (iv_width == 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << iv_width) - 1));
        const auto cmax = make_const(f, loop_setup, max_val, iv_width, orig_block, orig_func);
        const auto ok_max = make_lift_bin(f, loop_setup, lift::Opcode::Less, iv_width, iv_signed, {Type::Int, 1},
                                          limit, cmax, orig_block, orig_func);
        make_guard(f, loop_setup, ok_max, pf_state, orig_block, orig_func);
    }
    const auto init64 = make_widen64(f, loop_setup, init_val, iv_width, iv_signed, orig_block, orig_func);
    const auto limit64 = make_widen64(f, loop_setup, limit, iv_width, iv_signed, orig_block, orig_func);
    std::uint32_t trips = make_lift_bin(f, loop_setup, lift::Opcode::SubtractWrapping, 64, false, {Type::Int, 64},
                                        limit64, init64, orig_block, orig_func);
    if (cmp_op == lift::Opcode::LessEqual) {
        const auto one64 = make_const(f, loop_setup, 1, 64, orig_block, orig_func);
        trips = make_lift_bin(f, loop_setup, lift::Opcode::AddWrapping, 64, false, {Type::Int, 64},
                              trips, one64, orig_block, orig_func);
    }
    constexpr std::uint64_t max_trips = std::uint64_t{1} << 40;
    const auto c_max_trips = make_const(f, loop_setup, max_trips, 64, orig_block, orig_func);
    const auto ok_trips = make_lift_bin(f, loop_setup, lift::Opcode::LessEqual, 64, false, {Type::Int, 1},
                                        trips, c_max_trips, orig_block, orig_func);
    make_guard(f, loop_setup, ok_trips, pf_state, orig_block, orig_func);
    const auto c_per_iter = make_const(f, loop_setup, per_iter_steps, 64, orig_block, orig_func);
    const auto total_body = make_lift_bin(f, loop_setup, lift::Opcode::Multiply, 64, false, {Type::Int, 64},
                                          trips, c_per_iter, orig_block, orig_func);
    std::uint32_t reserve_val = total_body;
    if (header_steps > 0) {
        const auto c_hdr = make_const(f, loop_setup, header_steps, 64, orig_block, orig_func);
        reserve_val = make_lift_bin(f, loop_setup, lift::Opcode::AddWrapping, 64, false, {Type::Int, 64},
                                    total_body, c_hdr, orig_block, orig_func);
    }
    {
        Inst jmp;
        jmp.op = Op::Jump;
        jmp.origin_block = orig_block;
        jmp.origin_function = orig_func;
        append_inst(f, loop_setup, std::move(jmp));
    }

    // 3. Populate loop_reserve: starts with Op::Budget(LoopReserve), then alias/disjoint guards,
    //    hoisted invariant LoadElements, and initial loads of promoted elements.
    f.blocks[loop_reserve].preds = {loop_setup};
    f.blocks[loop_reserve].succs = {h};
    {
        Inst bud;
        bud.op = Op::Budget;
        bud.operands[0] = c_in;
        bud.operands[1] = k_in;
        bud.operands[2] = reserve_val;
        bud.state = pf_state;
        bud.flags = Checked | LoopReserve;
        bud.origin_block = orig_block;
        bud.origin_function = orig_func;
        append_inst(f, loop_reserve, std::move(bud));
    }
    for (const auto& [a, b2] : alias_pairs) {
        const auto ne = make_lift_bin(f, loop_reserve, lift::Opcode::NotEqual, 64, false, {Type::Int, 1},
                                      a, b2, orig_block, orig_func);
        make_guard(f, loop_reserve, ne, pf_state, orig_block, orig_func);
        ++counts["licm.alias_guard"];
    }
    std::set<std::uint32_t> emitted_iv_guards;
    for (const auto& p : promoted) {
        if (p.disjoint_inv_base != none && emitted_iv_guards.insert(p.disjoint_inv_base).second) {
            const auto gt = make_lift_bin(f, loop_reserve, lift::Opcode::Greater, iv_width, iv_signed, {Type::Int, 1},
                                          init_val, p.disjoint_inv_base, orig_block, orig_func);
            make_guard(f, loop_reserve, gt, pf_state, orig_block, orig_func);
            ++counts["licm.index_disjoint_guard"];
        }
    }
    // Move hoisted invariant LoadElements from body_blocks into loop_reserve.
    if (!hoist_loads.empty()) {
        std::vector<std::uint8_t> hoisted_flag(f.insts.size(), 0);
        for (const auto id : hoist_loads) {
            hoisted_flag[id] = 1;
            f.insts[id].origin_block = orig_block;
            f.insts[id].origin_function = orig_func;
            f.blocks[loop_reserve].insts.push_back(id);
            ++counts["licm.load_element"];
        }
        for (const auto b : body_blocks) {
            auto& insts = f.blocks[b].insts;
            std::erase_if(insts, [&](std::uint32_t id) { return id < hoisted_flag.size() && hoisted_flag[id] != 0; });
        }
    }
    // Emit initial LoadElements for promoted elements in loop_reserve.
    std::vector<std::uint32_t> prom_init(promoted.size(), none);
    for (std::size_t k = 0; k < promoted.size(); ++k) {
        const auto& p = promoted[k];
        Inst ld;
        ld.op = Op::LoadElement;
        ld.type = p.type;
        ld.operands[0] = p.data;
        ld.operands[1] = p.idx;
        ld.operands[2] = p.storage;
        ld.imm = 8;
        ld.guard = p.guard;
        ld.flags = p.flags;
        ld.origin_block = orig_block;
        ld.origin_function = orig_func;
        prom_init[k] = append_inst(f, loop_reserve, std::move(ld));
    }
    {
        Inst jmp;
        jmp.op = Op::Jump;
        jmp.origin_block = orig_block;
        jmp.origin_function = orig_func;
        append_inst(f, loop_reserve, std::move(jmp));
    }

    // 4. Remove interior Budgets from body_blocks.
    for (const auto b : body_blocks) {
        auto& insts = f.blocks[b].insts;
        std::erase_if(insts, [&](std::uint32_t id) { return f.insts[id].op == Op::Budget; });
    }

    // 5. Rebuild rotated loop header h (preds: {loop_reserve, latch}, succs: {body_start}).
    //    Keep only body_used_phis in h (reordered to match preds {loop_reserve, latch}),
    //    plus new Phis for promoted elements, plus CounterAdd(c_phi, header_steps), plus Jump body_start.
    struct PhiRecord {
        std::uint32_t id;
        std::uint32_t init_v;
        std::uint32_t back_v;
        ValueType type;
    };
    std::vector<PhiRecord> all_header_phis;
    for (const auto id : f.blocks[h].insts) {
        if (f.insts[id].op != Op::Phi) break;
        const auto& phi = f.insts[id];
        all_header_phis.push_back({id, f.extras[phi.extra + pre_k], f.extras[phi.extra + latch_k], phi.type});
    }

    f.blocks[h].preds = {loop_reserve, latch};
    f.blocks[h].succs = {body_start};
    f.blocks[h].budget_reserved = true;
    f.blocks[h].image_start = true;
    f.blocks[h].insts.clear();
    for (const auto& rec : all_header_phis) {
        if (!body_used_phis.contains(rec.id)) continue;
        auto& phi = f.insts[rec.id];
        phi.count = 2;
        f.extras[phi.extra + 0] = rec.init_v;
        f.extras[phi.extra + 1] = rec.back_v;
        f.blocks[h].insts.push_back(rec.id);
    }

    // Add carried Phis for promoted elements in h, and rewrite body LoadElement/StoreElement.
    std::vector<std::uint32_t> prom_phi(promoted.size(), none);
    std::vector<std::uint32_t> prom_final(promoted.size(), none);
    for (std::size_t k = 0; k < promoted.size(); ++k) {
        Inst phi;
        phi.op = Op::Phi;
        phi.type = promoted[k].type;
        phi.extra = static_cast<std::uint32_t>(f.extras.size());
        phi.count = 2;
        phi.origin_block = orig_block;
        phi.origin_function = orig_func;
        f.extras.push_back(prom_init[k]);
        f.extras.push_back(prom_init[k]); // patched below after scanning straight-line body
        prom_phi[k] = append_inst(f, h, std::move(phi));
        prom_final[k] = prom_phi[k];
    }

    if (!promoted.empty()) {
        Replacements prom_repl(f.insts.size());
        for (const auto b : body_blocks) {
            std::vector<std::uint32_t> kept;
            kept.reserve(f.blocks[b].insts.size());
            for (const auto id : f.blocks[b].insts) {
                const auto& in = f.insts[id];
                bool handled = false;
                if (in.op == Op::LoadElement || in.op == Op::StoreElement) {
                    for (std::size_t k = 0; k < promoted.size(); ++k) {
                        if (in.operands[0] == promoted[k].data && in.operands[1] == promoted[k].idx) {
                            if (in.op == Op::LoadElement) {
                                prom_repl.set(id, prom_final[k]);
                            } else {
                                prom_final[k] = prom_repl.find(in.operands[3]);
                            }
                            handled = true;
                            break;
                        }
                    }
                }
                if (!handled) kept.push_back(id);
            }
            f.blocks[b].insts = std::move(kept);
        }
        for (std::size_t k = 0; k < promoted.size(); ++k) {
            prom_final[k] = prom_repl.find(prom_final[k]);
            f.extras[f.insts[prom_phi[k]].extra + 1] = prom_final[k];
            ++counts["licm.promoted_element"];
        }
        for (auto& rec : all_header_phis) {
            rec.init_v = prom_repl.find(rec.init_v);
            rec.back_v = prom_repl.find(rec.back_v);
        }
        prom_repl.apply(f);
    }

    // Emit header CounterAdd inside h (producing the value body_start expects from c_after_header).
    std::uint32_t c_body_after_hdr = c_phi;
    if (header_steps > 0) {
        Inst ca;
        ca.op = Op::CounterAdd;
        ca.type = {Type::Int, 64};
        ca.operands[0] = c_phi;
        ca.imm = header_steps;
        ca.origin_block = orig_block;
        ca.origin_function = orig_func;
        c_body_after_hdr = append_inst(f, h, std::move(ca));
    }
    {
        Inst jmp;
        jmp.op = Op::Jump;
        jmp.origin_block = orig_block;
        jmp.origin_function = orig_func;
        append_inst(f, h, std::move(jmp));
    }
    f.blocks[body_start].preds = {h};

    // 6. Rewrite latch terminator: Branch(iv_next < limit) -> (h, exit_done).
    f.blocks[latch].insts.pop_back(); // remove Jump h
    const auto latch_cmp = make_lift_bin(f, latch, cmp_op, iv_width, iv_signed, {Type::Int, 1}, iv_next, limit,
                                         orig_block, orig_func);
    {
        Inst br;
        br.op = Op::Branch;
        br.operands[0] = latch_cmp;
        br.origin_block = orig_block;
        br.origin_function = orig_func;
        append_inst(f, latch, std::move(br));
        f.blocks[latch].succs = {h, exit_done};
    }

    // 7. Populate exit_zero: if pre is reachable from a function/OSR entry without
    //    passing a Budget, preserve the loop header's Budget on the 0-trip path too.
    //    Then CounterAdd(c_in, header_steps), Jump exit_join.
    bool pre_unbudgeted = false;
    {
        const auto block_has_budget = [&](std::uint32_t bid) {
            for (const auto id : f.blocks[bid].insts) {
                if (f.insts[id].op == Op::Budget) return true;
            }
            return false;
        };
        std::vector<std::uint8_t> seen(f.blocks.size(), 0);
        std::vector<std::uint32_t> work{pre};
        seen[pre] = 1;
        while (!work.empty()) {
            const auto cur = work.back();
            work.pop_back();
            if (block_has_budget(cur)) continue;
            if (f.blocks[cur].preds.empty()) {
                pre_unbudgeted = true;
                break;
            }
            for (const auto p : f.blocks[cur].preds) {
                if (!seen[p]) {
                    seen[p] = 1;
                    work.push_back(p);
                }
            }
        }
    }
    f.blocks[exit_zero].preds = {pre};
    f.blocks[exit_zero].succs = {exit_join};
    if (pre_unbudgeted) {
        FrameState zst = f.states[pf_state];
        zst.loop_preflight = false;
        const auto zero_state = static_cast<std::uint32_t>(f.states.size());
        f.states.push_back(std::move(zst));
        Inst bud;
        bud.op = Op::Budget;
        bud.operands[0] = c_in;
        bud.operands[1] = k_in;
        bud.state = zero_state;
        bud.flags = Checked;
        bud.origin_block = orig_block;
        bud.origin_function = orig_func;
        append_inst(f, exit_zero, std::move(bud));
    }
    std::uint32_t c_zero = c_in;
    if (header_steps > 0) {
        Inst ca;
        ca.op = Op::CounterAdd;
        ca.type = {Type::Int, 64};
        ca.operands[0] = c_in;
        ca.imm = header_steps;
        ca.origin_block = orig_block;
        ca.origin_function = orig_func;
        c_zero = append_inst(f, exit_zero, std::move(ca));
    }
    {
        Inst jmp;
        jmp.op = Op::Jump;
        jmp.origin_block = orig_block;
        jmp.origin_function = orig_func;
        append_inst(f, exit_zero, std::move(jmp));
    }

    // 8. Populate exit_done: sunk StoreElements for promoted elements, CounterAdd(c_latch, header_steps), Jump exit_join.
    f.blocks[exit_done].preds = {latch};
    f.blocks[exit_done].succs = {exit_join};
    for (std::size_t k = 0; k < promoted.size(); ++k) {
        const auto& p = promoted[k];
        Inst st;
        st.op = Op::StoreElement;
        st.operands[0] = p.data;
        st.operands[1] = p.idx;
        st.operands[2] = p.storage;
        st.operands[3] = prom_final[k];
        st.imm = 8;
        st.guard = p.guard;
        st.flags = static_cast<std::uint16_t>(Effect | p.flags);
        st.origin_block = orig_block;
        st.origin_function = orig_func;
        st.origin_seq = static_cast<std::uint32_t>(k + 1);
        append_inst(f, exit_done, std::move(st));
    }
    std::uint32_t c_done = c_latch;
    if (header_steps > 0) {
        Inst ca;
        ca.op = Op::CounterAdd;
        ca.type = {Type::Int, 64};
        ca.operands[0] = c_latch;
        ca.imm = header_steps;
        ca.origin_block = orig_block;
        ca.origin_function = orig_func;
        c_done = append_inst(f, exit_done, std::move(ca));
    }
    {
        Inst jmp;
        jmp.op = Op::Jump;
        jmp.origin_block = orig_block;
        jmp.origin_function = orig_func;
        append_inst(f, exit_done, std::move(jmp));
    }

    // 9. Populate exit_join: Phis for C_exit, K_exit (if has_k_phi), and all header phis.
    f.blocks[exit_join].preds = {exit_zero, exit_done};
    f.blocks[exit_join].succs = {old_exit};
    const auto make_exit_phi = [&](ValueType type, std::uint32_t v0, std::uint32_t v1) {
        if (v0 == v1) return v0;
        Inst phi;
        phi.op = Op::Phi;
        phi.type = type;
        phi.extra = static_cast<std::uint32_t>(f.extras.size());
        phi.count = 2;
        phi.origin_block = orig_block;
        phi.origin_function = orig_func;
        f.extras.push_back(v0);
        f.extras.push_back(v1);
        return append_inst(f, exit_join, std::move(phi));
    };
    const std::uint32_t c_exit = make_exit_phi({Type::Int, 64}, c_zero, c_done);
    std::map<std::uint32_t, std::uint32_t> outside_map;
    if (c_after_header != c_phi) outside_map[c_after_header] = c_exit;
    for (const auto& rec : all_header_phis) {
        if (rec.id == c_phi) {
            outside_map[rec.id] = make_exit_phi({Type::Int, 64}, c_in, c_latch);
        } else {
            outside_map[rec.id] = make_exit_phi(rec.type, rec.init_v, rec.back_v);
        }
    }
    {
        Inst jmp;
        jmp.op = Op::Jump;
        jmp.origin_block = orig_block;
        jmp.origin_function = orig_func;
        append_inst(f, exit_join, std::move(jmp));
    }

    // Update old_exit's predecessor from cond_block to exit_join.
    std::replace(f.blocks[old_exit].preds.begin(), f.blocks[old_exit].preds.end(), cond_block, exit_join);

    // 10. Remap uses: inside body_blocks, c_after_header -> c_body_after_hdr;
    //     outside the loop (not h, not body_blocks, not in_header, not new setup/exit blocks),
    //     header phis & c_after_header -> outside_map!
    const auto remap_block = [&](std::uint32_t b, const std::map<std::uint32_t, std::uint32_t>& m) {
        const auto sub = [&](std::uint32_t& v) {
            if (const auto it = m.find(v); it != m.end()) v = it->second;
        };
        for (const auto id : f.blocks[b].insts) {
            auto& in = f.insts[id];
            for (auto& opv : in.operands) sub(opv);
            if (in.op == Op::Phi || in.op == Op::StateCall || in.op == Op::Helper || in.op == Op::Call ||
                in.op == Op::AllocObject || in.op == Op::Append || in.op == Op::Select || in.op == Op::Return) {
                for (std::uint32_t j = 0; j < in.count; ++j) sub(f.extras[in.extra + j]);
            } else if (in.op == Op::Gather) {
                for (std::uint32_t j = 0; j < in.count; j += 2) sub(f.extras[in.extra + j]);
            }
        }
    };
    if (c_after_header != c_phi) {
        std::map<std::uint32_t, std::uint32_t> body_c_map{{c_after_header, c_body_after_hdr}};
        for (const auto b : body_blocks) remap_block(b, body_c_map);
    }
    std::vector<std::uint8_t> is_loop_or_new(f.blocks.size(), 0);
    is_loop_or_new[h] = 1;
    for (const auto b : body_blocks) is_loop_or_new[b] = 1;
    for (const auto b : header_chain) is_loop_or_new[b] = 1;
    is_loop_or_new[pre] = 1;
    is_loop_or_new[loop_setup] = 1;
    is_loop_or_new[loop_reserve] = 1;
    is_loop_or_new[exit_zero] = 1;
    is_loop_or_new[exit_done] = 1;
    is_loop_or_new[exit_join] = 1;

    std::vector<std::uint8_t> outside_state(f.states.size(), 0);
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        if (is_loop_or_new[b]) continue;
        remap_block(b, outside_map);
        for (const auto id : f.blocks[b].insts) {
            if (f.insts[id].state != none) outside_state[f.insts[id].state] = 1;
        }
    }
    for (std::uint32_t s = 0; s < f.states.size(); ++s) {
        if (!outside_state[s]) continue;
        for (auto cur = f.states[s].caller; cur != none && cur < f.states.size() && !outside_state[cur];
             cur = f.states[cur].caller) {
            outside_state[cur] = 1;
        }
    }
    for (std::uint32_t s = 0; s < f.states.size(); ++s) {
        if (!outside_state[s]) continue;
        auto& st = f.states[s];
        const auto sub = [&](std::uint32_t& v) {
            if (const auto it = outside_map.find(v); it != outside_map.end()) v = it->second;
        };
        sub(st.blocks);
        sub(st.kernel_steps);
        for (auto& sl : st.slots) {
            if (sl.kind == StateSlot::Kind::Value) {
                auto v = static_cast<std::uint32_t>(sl.value);
                sub(v);
                sl.value = v;
            }
        }
        for (auto& fl : st.flags) {
            if (fl.kind == StateFlag::Kind::Value) sub(fl.value);
        }
    }

    // Disconnect dead intermediate header_chain blocks (other than h).
    for (const auto b : header_chain) {
        if (b == h) continue;
        f.blocks[b].preds.clear();
        f.blocks[b].succs.clear();
        f.blocks[b].insts.clear();
    }

    ++counts["licm.rotated_counted_loop"];
    return true;
}

} // namespace

bool optimize_loop_elements(const nvr::Image&, Function& f, Counts& counts, std::span<const LoopSite> checked_loops) {
    bool any = false;
    for (unsigned round = 0; round < 32; ++round) {
        const Cfg cfg(f);
        const auto loops = find_loops(f, cfg);
        bool changed = false;
        for (const auto& loop : loops) {
            if (rotate_and_promote_loop(f, cfg, loop, counts, checked_loops)) {
                remove_unreachable(f);
                changed = true;
                any = true;
                break;
            }
        }
        if (!changed) break;
    }
    if (any) compute_budgets(f);
    return any;
}

} // namespace neura::nvm::tier3::detail
