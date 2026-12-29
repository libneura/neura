#include "tier3_passes.hpp"

#include "heap.hpp"
#include "tier3_bounds.hpp"
#include "lift/evaluate.hpp"

#include <algorithm>
#include <map>
#include <optional>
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
                if (!loop.in_body[p] && cfg.reachable(p)) {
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
    for (const auto id : header.insts) {
        const auto& in = f.insts[id];
        if (in.op == Op::Phi) continue;
        if (in.op != Op::Budget || in.state == none) return none;
        const auto& state = f.states[in.state];
        if (state.function != header.origin_function || state.block != header.origin_block) return none;
        return in.state;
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
    const auto clone_state = [&](auto&& self, std::uint32_t sid) -> std::uint32_t {
        FrameState state = f.states[sid];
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
    return clone_state(clone_state, source);
}

bool loop_preflight_disabled(const Function& f, const Loop& loop, std::span<const LoopSite> checked_loops, bool inputs,
                             bool starts) {
    if (checked_loops.empty()) return false;
    if (checked_loops.front() == every_loop) return true;
    const auto state = head_state(f, loop);
    if (state == none) return false;
    const auto& header = f.states[state];
    return std::ranges::find(checked_loops, LoopSite{header.function, header.block, inputs, starts}) != checked_loops.end();
}

bool hoistable_pure(const Inst& in) {
    if (in.guard != none) return false;
    switch (in.op) {
    case Op::Const: return in.type.type == Type::F32 || in.type.type == Type::F64;
    case Op::RunConst:
    case Op::HostReady:
    case Op::Mask:
    case Op::Gather: return true;
    case Op::Lift:
        return (in.flags & Checked) == 0 && in.lifted.op != lift::Opcode::Constant &&
               in.lifted.op != lift::Opcode::Divide && in.lifted.op != lift::Opcode::Remainder;
    default: return false;
    }
}

bool nearly_free(const Inst& in) {
    return in.op == Op::Const || in.op == Op::RunConst || in.op == Op::HostReady;
}

bool ends_at_a_bound(const Function& f, const Loop& loop, const Places& places) {
    using enum lift::Opcode;
    // Whether a value is the same on every turn: a header phi that carries its
    // own value round is.
    const auto fixed = [&](std::uint32_t v) {
        if (v == none) return false;
        const auto& in = f.insts[v];
        const auto b = places.block[v];
        if (in.op == Op::Const || (b != none && !loop.in_body[b])) return true;
        if (in.op != Op::Phi || b != loop.header) return false;
        const auto& preds = f.blocks[b].preds;
        for (std::uint32_t k = 0; k < preds.size(); ++k) {
            if (loop.in_body[preds[k]] && f.extras[in.extra + k] != v) return false;
        }
        return true;
    };
    const auto lifted = [&](std::uint32_t v, std::initializer_list<lift::Opcode> ops) {
        return v != none && f.insts[v].op == Op::Lift && std::ranges::find(ops, f.insts[v].lifted.op) != ops.end();
    };
    // The value that `v` is a fixed amount away from, or none.
    const auto base = [&](std::uint32_t v) {
        if (!lifted(v, {Add, AddWrapping, Subtract, SubtractWrapping})) return none;
        const auto& in = f.insts[v];
        if (fixed(in.operands[1])) return in.operands[0];
        const bool sum = in.lifted.op == Add || in.lifted.op == AddWrapping;
        return sum && fixed(in.operands[0]) ? in.operands[1] : none;
    };
    const auto& header = f.blocks[loop.header];
    const auto variable = [&](std::uint32_t v, bool steps) {
        if (lifted(v, {ConvertInteger})) v = f.insts[v].operands[0];
        if (const auto from = base(v); from != none) v = from;
        if (v == none || f.insts[v].op != Op::Phi || places.block[v] != loop.header) return false;
        for (std::uint32_t k = 0; steps && k < header.preds.size(); ++k) {
            if (loop.in_body[header.preds[k]] && base(f.extras[f.insts[v].extra + k]) != v) return false;
        }
        return true;
    };
    for (const auto b : loop.body) {
        const auto& block = f.blocks[b];
        const auto& branch = f.insts[block.insts.back()];
        if (branch.op != Op::Branch || std::ranges::all_of(block.succs, [&](std::uint32_t s) { return loop.in_body[s] != 0; })) continue;
        const auto test = branch.operands[0];
        const bool equality = lifted(test, {Equal, NotEqual});
        if (!equality && !lifted(test, {Less, LessEqual, Greater, GreaterEqual})) continue;
        const auto x = f.insts[test].operands[0], y = f.insts[test].operands[1];
        if ((variable(x, equality) && fixed(y)) || (variable(y, equality) && fixed(x))) return true;
    }
    return false;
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

std::uint32_t add_pre(Function& f, std::uint32_t preheader, Inst in) {
    auto& block = f.blocks[preheader];
    in.origin_block = block.origin_block;
    in.origin_function = block.origin_function;
    const auto id = static_cast<std::uint32_t>(f.insts.size());
    f.insts.push_back(std::move(in));
    block.insts.insert(block.insts.end() - 1, id);
    return id;
}

void guard_pre(Function& f, std::uint32_t preheader, std::uint32_t state, lift::Opcode op,
               std::uint8_t width, std::uint32_t left, std::uint32_t right) {
    Inst test;
    test.op = Op::Lift;
    test.type = {Type::Int, 1};
    test.lifted.op = op;
    test.lifted.width = width;
    test.operands[0] = left;
    test.operands[1] = right;
    Inst guard;
    guard.op = Op::Guard;
    guard.operands[0] = add_pre(f, preheader, std::move(test));
    guard.state = state;
    guard.flags = Checked;
    add_pre(f, preheader, std::move(guard));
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
    // A helper, call or state call: it may free an entry the frames name.
    // The inline allocation, append and fast ops are safepoints that cannot
    // (tier3_passes.cpp, Memory::identity).
    bool frees = false;
    bool widens = false;
    const bool has_soft_cells = image_uses_soft_cells(image);
    bool stable_for_preflight = !loop_preflight_disabled(f, loop, checked_loops);
    bool has_list_bounds = false;
    // Allow one invariant append destination. Its checked lookup and
    // the slow path's first argument must name the same handle.
    const auto invariant_handle = [&](std::uint32_t entry) {
        if (entry == none) return none;
        const auto& lookup = f.insts[entry];
        if (lookup.op != Op::Lookup || lookup.imm != 0) return none;
        const auto handle = lookup.operands[0];
        if (handle == none || f.insts[handle].type.type != Type::Ref) return none;
        const auto b = places.block[handle];
        return b != none && !loop.in_body[b] && cfg.dominates(b, loop.header) ? handle : none;
    };
    bool one_destination = has_state && stable_for_preflight;
    std::uint32_t destination = none;
    bool may_resize = false;
    bool has_append = false;
    std::vector<std::uint64_t> fields;
    std::vector<std::uint64_t> globals;
    bool only_inlined_appends = true;
    std::vector<std::uint32_t> safepoint_states;
    for (const auto b : loop.body) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (changes_lengths(in)) {
                may_resize = true;
                if (in.op == Op::Append) has_append = true;
                if (one_destination) {
                    const auto handle = in.op == Op::Append ? invariant_handle(in.operands[1]) : none;
                    if (handle == none || !in.count || f.extras[in.extra] != handle ||
                        (destination != none && destination != handle)) {
                        one_destination = false;
                    } else {
                        destination = handle;
                    }
                }
            }
            // An inlined frame's cells are no heap entry's.
            const bool frame_cells = in.op == Op::FrameEnter || in.op == Op::FrameLeave;
            if (is_effect(in) && in.op != Op::StoreElement && !frame_cells) stable_for_preflight = false;
            if (in.op == Op::CheckIndex && in.operands[1] != none && f.insts[in.operands[1]].op == Op::LoadLength) {
                has_list_bounds = true;
            }
            if (in.op == Op::Helper || in.op == Op::Call || in.op == Op::StateCall || in.op == Op::AllocObject ||
                in.op == Op::Append || in.op == Op::FastOp) {
                safepoint = true;
                safepoint_states.push_back(in.state);
                if (in.op != Op::Append || in.state >= f.states.size() || f.states[in.state].caller >= f.states.size())
                    only_inlined_appends = false;
                if (in.op == Op::Helper || in.op == Op::Call || in.op == Op::StateCall) frees = true;
            }
            // A run is no safepoint, but its turns append: the list has
            // another length, data and storage width after them.
            else if (in.op == Op::TextRun) safepoint = true;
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
    std::vector<std::optional<EntryKind>> checked_kind(f.insts.size());
    std::multimap<std::uint32_t, std::uint32_t> object_checks;
    const auto note_kind_check = [&](const Inst& in) {
        const auto entry = in.operands[0];
        const auto& lookup = f.insts[entry];
        const auto& test = f.type_tests[in.imm];
        checked_kind[entry] = static_cast<EntryKind>(test.kind);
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
    // An object keeps its initialized fields initialized while it lives. The
    // inline allocation, append and fast ops free no entry a frame names, so
    // once the preheader knows that every layout of the entry has the field,
    // its flag holds for the whole loop. A loop that writes the field may be
    // what initializes it.
    const auto lasting_init = [&](const Inst& in) {
        return in.op == Op::CheckInit && !frees && layout_contains(in) && !written(fields, in.imm);
    };
    // Whether a frame names `v` at every safepoint of the loop (rule V7): a
    // reference from the preheader is then a root wherever the loop collects.
    const auto held_in_loop = [&](std::uint32_t v) {
        return std::ranges::all_of(safepoint_states, [&](std::uint32_t state) {
            for (; state != none; state = f.states[state].caller) {
                for (const auto& slot : f.states[state].slots) {
                    if (slot.kind == StateSlot::Kind::Value && slot.value == v) return true;
                }
            }
            return false;
        });
    };
    // An inlined append continues this activation only on the fast
    // path, which cannot collect. The slow path restores the caller and
    // callee, runs the append and ends the activation. A temporary field
    // read can then be reloaded from its owner at the next entry.
    const auto field_of_root = [&](const Inst& read) {
        if (!only_inlined_appends || read.operands[0] == none) return false;
        const auto& lookup = f.insts[read.operands[0]];
        return lookup.op == Op::Lookup && lookup.imm == 0 && lookup.operands[0] != none &&
               f.insts[lookup.operands[0]].type.type == Type::Ref && held_in_loop(lookup.operands[0]);
    };
    for (std::uint32_t id = 0; id < f.insts.size(); ++id) {
        const auto& in = f.insts[id];
        const auto b = places.block[id];
        if (in.op == Op::CheckKind && b != none && !loop.in_body[b] && cfg.dominates(b, loop.header)) {
            note_kind_check(in);
        }
    }
    // Storage aliases exist only for objects. Two distinct list handles
    // cannot share an entry, so appending to one leaves the other's
    // length and version unchanged. Guard just one pair per loop. The
    // guard uses existing handles and runs before any hoisted read.
    std::uint32_t source = none;
    const auto stable_list = [&](std::uint32_t entry) {
        if (!one_destination || destination == none || widens || checked_kind[entry] != EntryKind::List) return false;
        const auto handle = invariant_handle(entry);
        if (handle == none || handle == destination || (source != none && source != handle)) return false;
        source = handle;
        return true;
    };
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
        // Even with a stable length, V10 keeps the bounds check on the
        // same side of every possible resize as the access it covers.
        if (in.op == Op::CheckIndex && may_resize) return "loop may resize a collection";
        // Fixed-width element stores keep field flags, handles, lengths and
        // backing storage stable, including through aliases. The speculative
        // checks can fail only by resuming at the original header, before
        // any of the loop's steps or effects. A zero-trip loop then skips
        // its original checks, as does any path that never reaches a use.
        // A conditional append can reuse the destination's identity checks
        // even when the list grows. Speculate on conditional paths only in
        // these loops. A failed check resumes before the first iteration,
        // which may skip the append entirely. The root and field checks
        // below still apply to each value we move.
        const bool preflight_identity =
            !frees && (on_every_path || has_append) && !loop_preflight_disabled(f, loop, checked_loops) &&
            (in.op == Op::CheckNotNil || in.op == Op::Lookup || in.op == Op::CheckKind || lasting_init(in));
        const bool preflight = (stable_for_preflight && has_list_bounds && !safepoint && !widens &&
                                (in.op == Op::CheckNotNil || in.op == Op::Lookup || in.op == Op::CheckKind ||
                                 in.op == Op::CheckInit || in.op == Op::CheckIndex)) ||
                               preflight_identity;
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
            // Before an op leaves the loop: the constants it reads.
            const auto take_constants = [&] {
                const auto take = [&](std::uint32_t v) {
                    if (v == none || f.insts[v].op != Op::Const || outside[v] || places.block[v] == none ||
                        !loop.in_body[places.block[v]]) {
                        return;
                    }
                    outside[v] = 1;
                    plan.push_back({v, false});
                };
                for (const auto operand : in.operands) take(operand);
                if (in.op == Op::Gather) {
                    for (std::uint32_t i = 0; i < in.count; i += 2) take(f.extras[in.extra + i]);
                }
            };
            if (!is_outside(in.operands[3])) continue;
            if (hoistable_pure(in)) {
                take_constants();
                outside[id] = 1;
                plan.push_back({id, false});
            } else if (is_heap_check(in.op)) {
                // A check of values (nil, bounds) holds wherever they are the
                // same; one of which entry a handle names or of that entry's
                // kind, or of a field's flag in an entry whose kind is known,
                // while nothing in the loop frees an entry a frame names;
                // one of a global's flag, or of a field of an unknown entry,
                // while the loop has no safepoint at all.
                const bool of_values = in.op == Op::CheckNotNil || in.op == Op::CheckIndex;
                const bool of_identity = in.op == Op::Lookup || in.op == Op::CheckKind || lasting_init(in);
                if (const auto reason = check_refusal(in, on_every_path, effect_seen)) {
                    refuse(reason);
                } else if (!of_values && (of_identity ? frees : safepoint)) {
                    refuse("loop may invalidate a heap check");
                } else {
                    take_constants();
                    if (in.op == Op::Lookup) outside[id] = 1;
                    if (in.op == Op::CheckKind) note_kind_check(in);
                    plan.push_back({id, true, !on_every_path || effect_seen});
                }
            } else if (is_heap_read(in.op) && in.op != Op::LoadElement) {
                if (frees) {
                    refuse("loop may invalidate a heap read");
                    continue;
                }
                bool moves = true;
                switch (in.op) {
                case Op::LoadField:
                    // A collection inside the loop changes only the fields of
                    // soft cells. A reference must stay a root across it.
                    moves = !written(fields, in.imm) && layout_contains(in);
                    if (moves && safepoint) {
                        moves = in.type.type == Type::Ref
                                    ? !has_soft_cells && (held_in_loop(id) || field_of_root(in))
                                    : !has_soft_cells || in.imm >= soft_cell_fields;
                    }
                    break;
                case Op::LoadVersion:
                    moves = !safepoint ? checked_kind[in.operands[0]].has_value() : stable_list(in.operands[0]);
                    break;
                case Op::LoadLength: moves = !safepoint || stable_list(in.operands[0]); break;
                case Op::LoadData:
                case Op::LoadStorage: moves = !safepoint && !widens; break;
                case Op::LoadGlobal: moves = (!safepoint || in.type.type != Type::Ref) && !written(globals, in.imm); break;
                case Op::LoadTag:
                case Op::TestKind: moves = true; break;
                default: moves = !safepoint; break;
                }
                if (moves) {
                    take_constants();
                    outside[id] = 1;
                    plan.push_back({id, false});
                    ++counts["licm.read"];
                } else {
                    refuse("heap read depends on mutable or unchecked storage");
                }
            } else if (in.op == Op::Lift && (in.flags & Checked) != 0 && (in.flags & Kept) == 0 &&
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
    if (source != none) {
        preflight_state = preheader_state(f, loop, preheader);
        f.states[preflight_state].loop_preflight = true;
        guard_pre(f, preheader, preflight_state, lift::Opcode::NotEqual, 64, source, destination);
        ++counts["licm.list_disjoint"];
    }
    auto& target = f.blocks[preheader].insts;
    for (const auto& m : plan) {
        if (m.check) {
            auto& resume = m.preflight ? preflight_state : state;
            if (resume == none) {
                resume = preheader_state(f, loop, preheader);
                f.states[resume].loop_preflight = m.preflight;
            }
            f.insts[m.id].state = resume;
            ++counts[is_heap_check(f.insts[m.id].op) ? std::string("licm.") + heap_kind_name(f.insts[m.id].op) : std::string("licm.check")];
        } else if (is_heap_read(f.insts[m.id].op)) {
        } else if (f.insts[m.id].op != Op::Const) {
            ++counts["licm.pure"];
        }
        target.insert(target.end() - 1, m.id);
    }
    return true;
}

bool guard_storage_one(Function& f, const Loop& loop, Counts& counts, std::span<const LoopSite> checked_loops) {
    if (head_state(f, loop) == none || loop_preflight_disabled(f, loop, checked_loops)) return false;
    const Places places(f);
    for (const auto b : loop.body) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if (in.op == Op::Helper || in.op == Op::Call || in.op == Op::StateCall || in.op == Op::AllocObject ||
                in.op == Op::Append || in.op == Op::FastOp || in.op == Op::TextRun || in.op == Op::Widen) {
                return false;
            }
        }
    }
    std::map<std::pair<std::uint32_t, std::uint64_t>, std::vector<std::uint32_t>> specs;
    for (const auto b : loop.body) {
        for (const auto id : f.blocks[b].insts) {
            const auto& in = f.insts[id];
            if ((in.op == Op::LoadElement || in.op == Op::StoreElement) && in.imm < 8) {
                const auto s = in.operands[2];
                if (s != none && f.insts[s].op == Op::LoadStorage) {
                    const auto sb = places.block[s];
                    if (sb != none && !loop.in_body[sb]) specs[{s, in.imm}].push_back(id);
                }
            }
        }
    }
    if (specs.empty()) return false;
    const auto preheader = make_preheader(f, loop);
    const auto state = preheader_state(f, loop, preheader);
    f.states[state].loop_preflight = true;
    for (const auto& [key, uses] : specs) {
        Inst c;
        c.op = Op::Const;
        c.type = {Type::Int, 8};
        c.imm = key.second;
        const auto c_id = add_pre(f, preheader, std::move(c));
        guard_pre(f, preheader, state, lift::Opcode::Equal, 8, key.first, c_id);
        for (const auto use_id : uses) f.insts[use_id].operands[2] = c_id;
        ++counts["licm.storage_guard"];
    }
    return true;
}

// How the turns of a loop change an integer (LoopIndex::of).
enum class Course : std::uint8_t { Unknown, Steady, Up };

// Whether the next turns of a loop load the elements above one that this turn
// loads: its index rises by one, each turn or on some of a turn's ways, and
// never changes otherwise. Then the element some way up is most likely loaded
// too, a few turns later.
class LoopIndex {
public:
    // `block_of` is the block of each value of the function.
    LoopIndex(const Function& f, const Cfg& cfg, const Loop& loop, const std::vector<std::uint32_t>& block_of)
        : f_(f), cfg_(cfg), loop_(loop), block_of_(block_of) {}

    bool rises(std::uint32_t index) const {
        const auto v = word(index);
        if (of(v) == Course::Up) return true;
        // A place in a part of the list: its start and the index in it.
        const auto& in = f_.insts[v];
        if (!sum(in)) return false;
        const auto a = of(in.operands[0]), b = of(in.operands[1]);
        return (a == Course::Up && b == Course::Steady) || (a == Course::Steady && b == Course::Up);
    }

private:
    static bool sum(const Inst& in) {
        return in.op == Op::Lift && (in.lifted.op == lift::Opcode::Add || in.lifted.op == lift::Opcode::AddWrapping);
    }
    std::uint32_t word(std::uint32_t v) const {
        while (f_.insts[v].op == Op::Lift && f_.insts[v].lifted.op == lift::Opcode::Index) v = f_.insts[v].operands[0];
        return v;
    }

    bool inside(std::uint32_t v) const { return block_of_[v] != none && loop_.in_body[block_of_[v]]; }

    Course of(std::uint32_t v) const {
        if (!inside(v) || f_.insts[v].op == Op::Const) return Course::Steady;
        // From the value to the phi of the loop's head, and from what the
        // turns give that phi back to it: only phis and steps of one.
        std::uint32_t top = none;
        bool raised = false;
        if (!follow({v}, top, raised) || top == none) return Course::Unknown;
        raised = false;
        if (!follow(inputs(top), top, raised)) return Course::Unknown;
        return raised ? Course::Up : Course::Steady;
    }

    // What the turns of the loop give a phi. A way in from the interpreter
    // or from before the loop starts a walk anew and says nothing of it.
    std::vector<std::uint32_t> inputs(std::uint32_t phi) const {
        const auto& in = f_.insts[phi];
        const auto& preds = f_.blocks[block_of_[phi]].preds;
        std::vector<std::uint32_t> out;
        for (std::uint32_t i = 0; i < in.count && i < preds.size(); ++i) {
            if (cfg_.reachable(preds[i]) && loop_.in_body[preds[i]]) out.push_back(f_.extras[in.extra + i]);
        }
        return out;
    }

    bool follow(std::vector<std::uint32_t> work, std::uint32_t& top, bool& raised) const {
        std::set<std::uint32_t> seen;
        while (!work.empty()) {
            const auto v = work.back();
            work.pop_back();
            if (!inside(v)) return false;
            if (!seen.insert(v).second) continue;
            const auto& in = f_.insts[v];
            if (in.op == Op::Phi && block_of_[v] == loop_.header) {
                if (top != none && top != v) return false;
                top = v;
            } else if (in.op == Op::Phi) {
                for (const auto from : inputs(v)) work.push_back(from);
            } else if (sum(in)) {
                std::uint64_t by = 0;
                if (constant_of(f_, in.operands[1], by) && by == 1) work.push_back(in.operands[0]);
                else if (constant_of(f_, in.operands[0], by) && by == 1) work.push_back(in.operands[1]);
                else return false;
                raised = true;
            } else {
                return false;
            }
        }
        return true;
    }

    const Function& f_;
    const Cfg& cfg_;
    const Loop& loop_;
    const std::vector<std::uint32_t>& block_of_;
};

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

bool guard_storage_widths(Function& f, Counts& counts, std::span<const LoopSite> checked_loops) {
    std::vector<std::uint32_t> headers;
    {
        const Cfg cfg(f);
        for (const auto& loop : find_loops(f, cfg)) headers.push_back(loop.header);
    }
    // The furthest loop that can hold a guard first: it then stands for the
    // loops in it, which would test the width again each time they are entered.
    std::reverse(headers.begin(), headers.end());
    bool any = false;
    for (const auto header : headers) {
        const Cfg cfg(f);
        const auto loops = find_loops(f, cfg);
        const auto found = std::find_if(loops.begin(), loops.end(), [&](const Loop& l) { return l.header == header; });
        if (found == loops.end()) continue;
        any |= guard_storage_one(f, *found, counts, checked_loops);
    }
    return any;
}

bool mark_walked_elements(Function& f, Counts& counts) {
    const auto walked = [&](std::uint32_t id) {
        const auto& in = f.insts[id];
        return in.op == Op::LoadElement && in.type.type == Type::Ref && in.imm == 8 && in.aux == none;
    };
    std::vector<std::uint32_t> block_of(f.insts.size(), none);
    bool any = false;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        for (const auto id : f.blocks[b].insts) {
            block_of[id] = b;
            any = any || walked(id);
        }
    }
    if (!any) return false;
    // As if the interpreter came in only at the first entry: where it comes
    // back into the middle of a loop, the loop still walks.
    const Cfg cfg(f, true);
    std::vector<std::uint8_t> done(f.insts.size());
    // The last loop that looks into each value, counted from one.
    std::vector<std::uint32_t> used(f.insts.size());
    std::uint32_t number = 0;
    std::uint64_t marked = 0;
    // The innermost loop of a load comes first and decides.
    for (const auto& loop : find_loops(f, cfg)) {
        const LoopIndex index(f, cfg, loop, block_of);
        ++number;
        // The elements the turns look into: here, or in a function that they
        // call. One that is only moved, as by a copy, needs no entry.
        for (const auto b : loop.body) {
            for (const auto id : f.blocks[b].insts) {
                const auto& in = f.insts[id];
                if (in.op == Op::Lookup) used[in.operands[0]] = number;
                if (in.op != Op::Call) continue;
                for (std::uint32_t i = 0; i < in.count; ++i) used[f.extras[in.extra + i]] = number;
            }
        }
        for (const auto b : loop.body) {
            for (const auto id : f.blocks[b].insts) {
                if (!walked(id) || done[id]) continue;
                done[id] = 1;
                auto& in = f.insts[id];
                if (used[id] != number || element_entry(f, in) == none || !index.rises(in.operands[1])) continue;
                in.flags |= Ahead;
                ++marked;
            }
        }
    }
    if (marked != 0) counts["elements.ahead"] += marked;
    return marked != 0;
}

} // namespace neura::nvm::tier3::detail
