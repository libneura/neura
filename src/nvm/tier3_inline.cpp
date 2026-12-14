// Inlining for tier 3 (docs: wo3 design 5.8). A call is replaced by the IR of
// the callee's function program, built in the caller's SSA:
//
// - The callee's parameters are the call's arguments; its other slots start as
//   zero and uninitialized, as FrameStack::push gives them. Its frame states
//   get a level of their own whose caller is the call's state (the caller's
//   frame after the call block's commit, at the call block), with the call's
//   result slot and resume block, so that a deoptimization inside the callee
//   materializes the frame push_frame would have built.
// - The callee's Return adds its block to C and jumps to a join block whose
//   phis take the place of the Call (the result) and of the counter reload
//   after it; the caller goes on at the call's resume block.
// - The Budget at the callee's entry block disappears unless a loop comes
//   back to it. The Budget at the caller's resume block disappears as well
//   unless a loop comes back to it or a call that is not inlined returns
//   there: an entry of the program at that block checks it on its own edge,
//   with the state the block's entry had on that edge. The Budgets before
//   them cover the inlined blocks once the lengths are recomputed, and C
//   counts every inlined block as the reference does.
//
// What is inlined (the limits of design 5.8, measured in program ops and
// image blocks): the callee has a published function program whose entry 0
// is at block 0 and reads only parameters, is not on the inline chain, sits at
// most 4 levels deep, has at most 64 blocks and 400 ops after its own
// inlining, and keeps the native program within 8 times the root's ops and
// 20000. After its own inlining it has no Helper, no Call, no Leave and no
// write-back: inlined code writes a frame only on the slow path of an
// allocation or append (AllocObject, Append), which materializes every frame
// of its state, runs the helper, and leaves at the helper's resume block. Its arguments and return
// values fit the types of the slots they go to. A callee whose function has a storage region
// operation (NVR 1.7), lifted or not, is never inlined: its regions belong to its own frame,
// which only a call pushes, and its Return releases them through the return helper. Host, scheduler and message
// exits are deoptimizations in function programs already.
//
// Dispatch and closure sites: the exits the recorded tags select (at most 6,
// not megamorphic) whose callees each pass those rules with at most 8 blocks
// have their calls inlined, and a chain of class tests, one per recorded tag
// in recording order, jumps to the exit's code before the generic Dispatch,
// which every other tag reaches as before: a miss never deoptimizes. A table
// with exactly one entry can use the direct-call limit. It still selects
// the inlined call through the original dispatch. Wider calls and callees
// with outlined helpers also pay separate caller and program growth limits.
#include "tier3.hpp"

#include "tier3_passes.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace neura::nvm::tier3 {

void DispatchRecord::record(std::uint64_t tag) {
    if (tag == ~std::uint64_t{0}) return;
    const auto held = tag + 1;
    for (auto& entry : tags) {
        auto current = entry.load(std::memory_order_relaxed);
        if (current == held) return;
        if (current == 0) {
            if (entry.compare_exchange_strong(current, held, std::memory_order_relaxed)) return;
            if (current == held) return;
        }
    }
    if (megamorphic.load(std::memory_order_relaxed) == 0) megamorphic.store(1, std::memory_order_relaxed);
}

bool DispatchRecord::read(std::vector<std::uint64_t>& out) const {
    out.clear();
    if (megamorphic.load(std::memory_order_relaxed) != 0) return false;
    for (const auto& entry : tags) {
        const auto held = entry.load(std::memory_order_relaxed);
        if (held == 0) break;
        out.push_back(held - 1);
    }
    return true;
}

void DispatchRecord::read_recorded(std::vector<std::uint64_t>& out) const {
    out.clear();
    for (const auto& entry : tags) {
        const auto held = entry.load(std::memory_order_relaxed);
        if (held == 0) break;
        out.push_back(held - 1);
    }
}

namespace {

constexpr std::uint32_t max_depth = 4;
constexpr std::uint64_t max_callee_blocks = 128;
constexpr std::uint64_t max_callee_ops = 600;
constexpr std::uint64_t max_dispatch_blocks = 8;
constexpr std::uint64_t max_megamorphic_leaf_blocks = 4;
constexpr std::uint64_t max_megamorphic_leaf_ops = 24;
constexpr std::size_t max_class_exits = 6;
constexpr std::size_t max_megamorphic_class_exits = 4;
constexpr std::uint64_t max_total_ops = 20000;
constexpr std::uint64_t max_growth = 8;
constexpr std::uint64_t max_extended_caller_cost = 6000;
constexpr std::uint64_t max_extended_program_cost = 12000;

// A function program's size in the units of the limits.
struct Size {
    std::uint64_t blocks = 0;
    std::uint64_t ops = 0;
    std::uint64_t extended = 0;
};

Size size_of(const tier2::Region& program) { return {program.blocks.size(), program.code.size()}; }

ValueType integer(unsigned width) { return {Type::Int, static_cast<std::uint8_t>(std::clamp(width, 1U, 64U))}; }

unsigned bits_of(std::uint64_t value) {
    unsigned bits = 0;
    while (bits < 64 && (value >> bits) != 0) ++bits;
    return bits;
}

// A value of type `value` can stand for a slot of type `slot`: the same kind
// and no wider, so that it fits the slot as the reference requires.
bool fits(ValueType value, ValueType slot) { return value.type == slot.type && value.width <= slot.width; }

// The first instruction of a block that is not a phi, or none.
std::uint32_t first_non_phi(const Function& f, std::uint32_t block) {
    for (const auto id : f.blocks[block].insts) {
        if (f.insts[id].op != Op::Phi) return id;
    }
    return none;
}

bool starts_with_budget(const Function& f, std::uint32_t block) {
    const auto id = first_non_phi(f, block);
    return id != none && f.insts[id].op == Op::Budget;
}

// Whether a path from `block` comes back to it without reaching a block
// that starts with a Budget (`block` itself not counted as one).
bool on_open_cycle(const Function& f, std::uint32_t block) {
    std::vector<std::uint8_t> seen(f.blocks.size(), 0);
    std::vector<std::uint32_t> work(f.blocks[block].succs.begin(), f.blocks[block].succs.end());
    while (!work.empty()) {
        const auto b = work.back();
        work.pop_back();
        if (b == block) return true;
        if (seen[b] || starts_with_budget(f, b)) continue;
        seen[b] = 1;
        for (const auto s : f.blocks[b].succs) work.push_back(s);
    }
    return false;
}

void replace_pred(Block& block, std::uint32_t from, std::uint32_t to) {
    const auto found = std::find(block.preds.begin(), block.preds.end(), from);
    if (found == block.preds.end()) throw std::logic_error("tier 3: an inlined edge is missing");
    *found = to;
}

// A callee's IR after its own inlining, ready to be copied into callers.
struct Callee {
    std::shared_ptr<const Function> ir;
    Size size;
    bool outlines_helper = false;
};

struct PreparedCallee {
    std::optional<Callee> callee;
    const char* refusal = nullptr;
};

// Where a Call sits in its block: the write-back before it, the counter
// reload after it (and the kernel step reload, in a function with inline
// kernels), and the jump to the resume block.
struct CallSite {
    std::uint32_t block = none;
    std::uint32_t write_back = none;
    std::uint32_t call = none;
    std::uint32_t reload = none;
    std::uint32_t jump = none;
    std::uint32_t kernel_reload = none;
    // The words after the first of a multi-word callee (NVR 1.7), by word - 1.
    std::vector<std::uint32_t> words;
};

struct Growth {
    std::uint64_t caller = 0;
    std::uint64_t program = 0;
};

std::uint64_t frame_cost(const Function& f, std::uint32_t state) {
    std::uint64_t words = 0;
    while (state != none) {
        const auto& frame = f.states[state];
        words += 2 + frame.slots.size() + frame.flags.size();
        state = frame.caller;
    }
    return words;
}

// Estimate extra native work before cloning. A single frame state can have
// several machine stubs with different locations, so count it at each use.
std::uint64_t clone_cost(const Function& caller, const CallSite& site, const Function& ir) {
    const auto caller_frame = frame_cost(caller, caller.insts[site.call].state);
    std::uint64_t cost = 8 + 2 * ir.blocks.size() + ir.insts.size() + ir.extras.size();
    for (const auto& inst : ir.insts) {
        if (inst.state != none) cost += caller_frame + frame_cost(ir, inst.state);
    }
    return cost;
}

std::optional<CallSite> call_site(const Function& f, std::uint32_t block, bool* has_call = nullptr) {
    const auto& insts = f.blocks[block].insts;
    for (std::size_t k = 0; k < insts.size(); ++k) {
        if (f.insts[insts[k]].op != Op::Call) continue;
        if (has_call) *has_call = true;
        // The builder's shape: write-back, call, constants (the result's
        // flag), counter reload, kernel step reload (with inline kernels),
        // jump.
        if (k == 0 || insts.size() < k + 3) return std::nullopt;
        auto r = k + 1;
        std::vector<std::uint32_t> words;
        while (r < insts.size() && (f.insts[insts[r]].op == Op::Const || f.insts[insts[r]].op == Op::ResultWord)) {
            if (f.insts[insts[r]].op == Op::ResultWord) {
                if (f.insts[insts[r]].operands[0] != insts[k] || f.insts[insts[r]].imm != words.size() + 1) {
                    return std::nullopt;
                }
                words.push_back(insts[r]);
            }
            ++r;
        }
        const bool kernel = f.inline_kernels && r + 3 == insts.size() && f.insts[insts[r + 1]].op == Op::EntryCounter &&
                            f.insts[insts[r + 1]].imm == 1;
        if (r + (kernel ? 3 : 2) != insts.size()) return std::nullopt;
        const auto& back = f.insts[insts[k - 1]];
        const auto& reload = f.insts[insts[r]];
        const auto& jump = f.insts[insts.back()];
        if (back.op != Op::WriteBack || back.state != f.insts[insts[k]].state || reload.op != Op::EntryCounter ||
            reload.imm != 0 || jump.op != Op::Jump || f.blocks[block].succs.size() != 1) {
            return std::nullopt;
        }
        return CallSite{block, insts[k - 1], insts[k], insts[r], insts.back(), kernel ? insts[r + 1] : none,
                        std::move(words)};
    }
    return std::nullopt;
}

class Inliner {
public:
    Inliner(const nvr::Image& image, const InlineSource& source) : image_(image), source_(source) {}

    void run(Function& root) {
        const auto own = size_of(*root.region);
        limit_ = std::min<std::uint64_t>(std::max<std::uint64_t>(max_growth * own.ops, 2 * max_callee_ops),
                                         max_total_ops);
        total_ = own.ops;
        std::vector<std::uint32_t> chain{root.function};
        inline_into(root, chain, 0, own);
        detail::remove_unreachable(root);
        detail::compact(root);
        detail::compute_budgets(root);
    }

private:
    void refuse(const char* reason) { ++source_.refusals[reason]; }

    // Keep original call-block indices while choosing sites. A caller with no
    // local kernel needs its K built in SSA only if an accepted callee uses it.
    struct Plan {
        std::vector<std::pair<std::uint32_t, std::shared_ptr<const Function>>> calls;
        using ClassTests = std::vector<std::pair<std::uint64_t, std::uint32_t>>;
        std::vector<std::pair<std::uint32_t, ClassTests>> dispatches;
    };

    // Inlines what the rules allow into `f`, at `level` below the root, with
    // the functions of `chain` (f's included) above it. Returns f's size
    // after its own inlining, starting from `own`.
    Size inline_into(Function& f, std::vector<std::uint32_t>& chain, std::uint32_t level, Size own) {
        // The blocks that are exits of a Dispatch, and the Dispatch blocks.
        std::vector<std::uint8_t> dispatch_exit(f.blocks.size(), 0);
        std::vector<std::uint32_t> dispatches;
        std::vector<std::uint32_t> calls;
        for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
            if (f.blocks[b].insts.empty()) continue;
            if (f.insts[f.blocks[b].insts.back()].op == Op::Dispatch) {
                dispatches.push_back(b);
                for (const auto s : f.blocks[b].succs) dispatch_exit[s] = 1;
            }
        }
        for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
            if (dispatch_exit[b]) continue;
            bool has_call = false;
            if (call_site(f, b, &has_call)) calls.push_back(b);
            else if (has_call) refuse("unsupported call sequence");
        }
        if (level >= max_depth) {
            const auto sites = calls.size() + dispatches.size();
            if (sites != 0) source_.refusals["inline depth limit"] += sites;
            return own;
        }
        // Keep existing limits and bound the expansion enabled by the wider
        // dispatch rule or outline. Cloning a prepared callee charges again,
        // including its nested expansion, in each native program using it.
        Plan plan;
        const auto initial = own;
        const auto initial_total = total_;
        std::uint64_t caller_growth = 0;
        const auto room = [&](const Size& add, const Growth& growth) {
            const bool fits_legacy = level == 0 ? total_ + add.ops <= limit_
                                               : own.ops + add.ops <= max_callee_ops &&
                                                     own.blocks + add.blocks <= max_callee_blocks;
            if (!fits_legacy) {
                refuse("caller growth limit");
                return false;
            }
            if (caller_growth + growth.caller > max_extended_caller_cost) {
                refuse("extended caller growth limit");
                return false;
            }
            if (own.extended + growth.program > max_extended_program_cost) {
                refuse("extended program growth limit");
                return false;
            }
            return true;
        };
        const auto grow = [&](const Size& add, const Growth& growth) {
            own.ops += add.ops;
            own.blocks += add.blocks;
            own.extended += growth.program;
            caller_growth += growth.caller;
            if (level == 0) total_ += add.ops;
        };
        for (const auto b : calls) {
            const auto site = *call_site(f, b);
            const auto& call = f.insts[site.call];
            const auto callee = prepare(static_cast<std::uint32_t>(call.imm), chain, level + 1, max_callee_blocks);
            if (!callee) continue;
            const auto cost = callee->outlines_helper || callee->size.extended != 0
                                  ? clone_cost(f, site, *callee->ir) : 0;
            const Growth growth{callee->outlines_helper ? cost : 0, cost};
            if (!room(callee->size, growth)) continue;
            if (!compatible(f, site, *callee->ir)) {
                refuse("arguments or results do not fit");
                continue;
            }
            plan.calls.emplace_back(b, callee->ir);
            grow(callee->size, growth);
        }
        for (const auto d : dispatches) plan_dispatch(f, d, chain, level, room, grow, plan);
        if (!f.inline_kernels && std::ranges::any_of(plan.calls, [](const auto& call) {
                return call.second->inline_kernels;
            })) {
            // Use the same SSA builder as a caller with a local square root.
            // It threads K from every entry through phis, budgets, frame
            // states, calls and their reloads. The underlying CFG is identical.
            auto rebuilt = level == 0 ? build(image_, *f.region, false, f.variant, true)
                                      : build_inline_callee(image_, *f.region, true);
            if (!rebuilt.program) {
                refuse("caller kernel counter could not be lowered");
                total_ = initial_total;
                return initial;
            }
            rebuilt.program->ir.variant = f.variant;
            if (level != 0) restrict_to_function_entry(rebuilt.program->ir);
            f = std::move(rebuilt.program->ir);
            ++f.pass_counts["inline.kernel_counter"];
        }
        for (const auto& [block, callee] : plan.calls) splice(f, call_site(f, block).value(), *callee);
        for (const auto& [dispatch, tests] : plan.dispatches) {
            class_tests(f, dispatch, tests);
            ++f.class_tested_dispatches;
        }
        return own;
    }

    template <typename Room, typename Grow>
    void plan_dispatch(const Function& f, std::uint32_t d, std::vector<std::uint32_t>& chain, std::uint32_t level,
                         const Room& room, const Grow& grow, Plan& plan) {
        const auto dispatch = f.blocks[d].insts.back();
        const auto table_index = static_cast<std::uint32_t>(f.insts[dispatch].imm);
        if (table_index >= f.dispatch_tables.size() || table_index >= f.dispatch_origins.size()) {
            return refuse("missing dispatch table");
        }
        const auto table = f.dispatch_tables[table_index];
        // The exits to inline, and the class tests (tag, exit) to make.
        std::vector<std::uint32_t> exits;
        std::vector<std::pair<std::uint64_t, std::uint32_t>> tests;
        const bool monomorphic = table.exits.size() == 1;
        bool megamorphic = false;
        if (monomorphic) {
            exits.push_back(table.exits.front().second);
        } else {
            const auto [program, index] = f.dispatch_origins[table_index];
            const auto* record = source_.record ? source_.record(*f.programs[program], index) : nullptr;
            std::vector<std::uint64_t> tags;
            if (record == nullptr) return refuse("no dispatch profile");
            if (!record->read(tags)) {
                megamorphic = true;
                record->read_recorded(tags);
            }
            for (const auto tag : tags) {
                const auto found = std::lower_bound(table.exits.begin(), table.exits.end(), tag,
                                                    [](const auto& entry, std::uint64_t key) { return entry.first < key; });
                if (found == table.exits.end() || found->first != tag) continue;
                tests.emplace_back(tag, found->second);
                if (std::find(exits.begin(), exits.end(), found->second) == exits.end()) exits.push_back(found->second);
            }
            if (!megamorphic && exits.size() > max_class_exits) return refuse("too many dispatch exits");
        }
        if (exits.empty()) return refuse(megamorphic ? "too many receiver classes" : "no profiled dispatch target");
        // Every accepted arm keeps the original generic dispatch as the
        // fallback for unprofiled or ineligible calls. For megamorphic sites,
        // only tiny pure leaf arms (e.g. constant/field getters) are class-tested.
        std::vector<std::pair<CallSite, Callee>> chosen;
        Size added;
        bool extends_caller = false;
        bool extends_program = false;
        std::vector<std::uint32_t> accepted;
        const auto block_limit = monomorphic ? max_callee_blocks
                                             : megamorphic ? max_megamorphic_leaf_blocks : max_dispatch_blocks;
        for (const auto exit : exits) {
            if (megamorphic && chosen.size() >= max_megamorphic_class_exits) break;
            if (exit == table.fallback || exit >= f.blocks[d].succs.size()) {
                if (!megamorphic) refuse("unsupported dispatch exit");
                continue;
            }
            const auto block = f.blocks[d].succs[exit];
            const auto site = call_site(f, block);
            if (!site || f.blocks[block].preds.size() != 1 || f.insts[f.blocks[block].insts.front()].op == Op::Phi) {
                if (!megamorphic) refuse("unsupported dispatch exit");
                continue;
            }
            const auto callee =
                prepare(static_cast<std::uint32_t>(f.insts[site->call].imm), chain, level + 1, block_limit);
            if (!callee) continue;
            if (megamorphic && (callee->outlines_helper || callee->size.ops > max_megamorphic_leaf_ops)) continue;
            if (!compatible(f, *site, *callee->ir)) {
                if (!megamorphic) refuse("arguments or results do not fit");
                continue;
            }
            accepted.push_back(exit);
            added.ops += callee->size.ops;
            added.blocks += callee->size.blocks;
            extends_caller |= callee->outlines_helper || (!monomorphic && callee->size.blocks > max_dispatch_blocks);
            extends_program |= callee->size.extended != 0;
            chosen.emplace_back(*site, *callee);
        }
        if (chosen.empty()) {
            if (megamorphic) refuse("too many receiver classes");
            return;
        }
        std::erase_if(tests, [&](const auto& test) {
            return std::find(accepted.begin(), accepted.end(), test.second) == accepted.end();
        });
        // The accepted subset is budgeted together. If an extension enables one
        // arm, charge the whole group and its additional class tests.
        Growth growth;
        if (extends_caller || extends_program) {
            growth.program = 4 + 4 * tests.size();
            for (const auto& [site, callee] : chosen) growth.program += clone_cost(f, site, *callee.ir);
            if (extends_caller) growth.caller = growth.program;
        }
        if (!room(added, growth)) return;
        for (const auto& [site, callee] : chosen) plan.calls.emplace_back(site.block, callee.ir);
        grow(added, growth);
        if (!tests.empty()) plan.dispatches.emplace_back(d, std::move(tests));
    }

    static void restrict_to_function_entry(Function& ir) {
        // An inlined call always starts at entry 0. Discard the
        // other entries before counting or admitting new clones.
        ir.entries.resize(1);
        detail::remove_unreachable(ir);
        detail::compact(ir);
        ir.outlined_helper_exits = static_cast<std::uint64_t>(
            std::ranges::count_if(ir.insts, [](const Inst& inst) {
                return inst.op == Op::Deopt && (inst.flags & Checked) != 0;
            }));
        if (ir.outlined_helper_exits != 0) {
            // After entry pruning, loop phis can be aliases of
            // arguments already held in the reconstructed frame.
            detail::copy_phis(ir, ir.pass_counts);
            detail::compact(ir);
        }
    }

    // The callee `function`'s IR after its own inlining at `level`, when it
    // passes the rules; `max_blocks` is the most blocks it may have.
    std::optional<Callee> prepare(std::uint32_t function, std::vector<std::uint32_t>& chain, std::uint32_t level,
                                  std::uint64_t max_blocks) {
        const auto reject = [&](const char* reason) -> std::optional<Callee> {
            refuse(reason);
            return std::nullopt;
        };
        // No recursion on the current chain.
        if (std::find(chain.begin(), chain.end(), function) != chain.end()) return reject("recursive call");
        const auto found_program = source_.program ? source_.program(function) : InlineSource::CalleeProgram{};
        if (!found_program.settled) return reject("callee program not settled");
        const auto* program = found_program.region;
        if (program == nullptr) return reject("callee has no function program");
        if (!program->program || program->entries.empty() || program->entries.front().block != 0) {
            return reject("callee has no function entry");
        }
        for (const auto slot : program->entries.front().reads) {
            if (slot >= program->parameter_count) return reject("callee entry reads non-parameters");
        }
        const bool has_regions = uses_storage_regions(image_.functions.at(function));
        const auto base = size_of(*program);
        if (base.blocks > max_blocks) return reject("callee block limit");
        if (base.ops > max_callee_ops) return reject("callee operation limit");
        auto key = chain;
        key.push_back(function);
        key.push_back(level);
        const auto [found, inserted] = prepared_.try_emplace(std::move(key));
        auto& prepared = found->second;
        if (inserted && !has_regions) {
            auto built = build_inline_callee(image_, *program);
            if (!built.program) {
                prepared.refusal = "callee could not be lowered";
            } else {
                auto& ir = built.program->ir;
                restrict_to_function_entry(ir);
                const bool outlines_helper = ir.outlined_helper_exits != 0;
                chain.push_back(function);
                const auto own = inline_into(ir, chain, level, base);
                chain.pop_back();
                prepared.refusal = inlining_refusal(ir, own);
                if (!prepared.refusal) {
                    detail::remove_unreachable(ir);
                    detail::compact(ir);
                    prepared.callee = Callee{std::make_shared<const Function>(std::move(ir)), own, outlines_helper};
                }
            }
        }
        if (inserted && !prepared.callee && base.blocks <= 24 && base.ops <= 160) {
            // Try the bounded partial clone only after ordinary inlining failed.
            // No nested expansion on this retry. A real return must remain
            // reachable from entry; V11 still forbids executing any region
            // operation inside a virtual frame.
            auto built = build_inline_callee(image_, *program, false, true);
            if (built.program) {
                auto& ir = built.program->ir;
                restrict_to_function_entry(ir);
                const bool returns = std::ranges::any_of(ir.insts, [](const Inst& in) { return in.op == Op::Return; });
                if (returns && ir.outlined_helper_exits > 0 && ir.outlined_helper_exits <= 4 && inlinable(ir)) {
                    prepared.refusal = nullptr;
                    prepared.callee = Callee{std::make_shared<const Function>(std::move(ir)), base, true};
                }
            }
        }
        if (inserted && has_regions && !prepared.callee) prepared.refusal = "callee uses storage regions";
        if (prepared.refusal) return reject(prepared.refusal);
        if (prepared.callee->size.blocks > max_blocks) return reject("callee block limit after nested inlining");
        return prepared.callee;
    }

    static const char* inlining_refusal(const Function& f, const Size& size) {
        if (size.blocks > max_callee_blocks) return "callee block limit after nested inlining";
        if (size.ops > max_callee_ops) return "callee operation limit after nested inlining";
        if (!inlinable(f)) return "callee requires a frame or helper";
        return nullptr;
    }

    // Whether a function has a storage region operation (NVR 1.7) in any
    // block, lifted or not.
    static bool uses_storage_regions(const nvr::Function& function) {
        return std::any_of(function.blocks.begin(), function.blocks.end(), [](const nvr::Block& block) {
            return std::any_of(block.exits.begin(), block.exits.end(), [](const nvr::Exit& exit) {
                return exit.kind == nvr::ExitKind::State && nvr::is_region_operation(exit.operation);
            });
        });
    }

    // The callee's code from entry 0 never writes a frame, never calls, and
    // reads only the counters at entry.
    static bool inlinable(const Function& g) {
        std::vector<std::uint8_t> seen(g.blocks.size(), 0);
        std::vector<std::uint32_t> work{g.entries.front().ir_block};
        seen[work.front()] = 1;
        while (!work.empty()) {
            const auto b = work.back();
            work.pop_back();
            for (const auto id : g.blocks[b].insts) {
                const auto& in = g.insts[id];
                switch (in.op) {
                case Op::Call:
                case Op::Helper:
                case Op::Leave:
                case Op::WriteBack: return false;
                case Op::EntryCounter:
                    if (b != g.entries.front().ir_block || in.imm > 1) return false;
                    break;
                default: break;
                }
            }
            for (const auto s : g.blocks[b].succs) {
                if (!seen[s]) {
                    seen[s] = 1;
                    work.push_back(s);
                }
            }
        }
        return true;
    }

    // The call's arguments fit the callee's parameters and its returned
    // values fit the call's result.
    static bool compatible(const Function& f, const CallSite& site, const Function& g) {
        const auto& call = f.insts[site.call];
        if (call.count != g.parameter_count || g.parameter_count > g.slot_types.size()) return false;
        for (std::uint32_t i = 0; i < call.count; ++i) {
            const auto& argument = f.insts[f.extras[call.extra + i]];
            if (!fits(argument.type, g.slot_types[i]) && !constant_fits(argument, g.slot_types[i])) return false;
        }
        const bool has_result = f.exits[call.aux]->result_slot != none;
        for (const auto& block : g.blocks) {
            if (block.insts.empty()) continue;
            const auto& last = g.insts[block.insts.back()];
            if (last.op != Op::Return) continue;
            if (!has_result) continue;
            if (last.operands[1] == none) return false;
            const auto& first = g.insts[last.operands[1]];
            if (!fits(first.type, call.type) && !result_constant_fits(first, call.type)) {
                return false;
            }
            // Each word after the first fits the slot it lands in.
            if (last.count != site.words.size()) return false;
            for (std::uint32_t w = 0; w < last.count; ++w) {
                const auto& word = g.insts[g.extras[last.extra + w]];
                const auto slot = f.insts[site.words[w]].type;
                if (!fits(word.type, slot) && !result_constant_fits(word, slot)) return false;
            }
        }
        return true;
    }

    // A constant, typed by its bits, as the argument of a float parameter
    // whose width holds them: it becomes a constant of the parameter's type.
    static bool constant_fits(const Inst& argument, ValueType slot) {
        return argument.op == Op::Const && argument.type.type == Type::Int &&
               (slot.type == Type::F32 || slot.type == Type::F64) && argument.type.width <= slot.width;
    }

    // A zero word in a reference result slot is the nil handle. The splice
    // retypes the constant before merging it with the other return values.
    static bool result_constant_fits(const Inst& word, ValueType slot) {
        return constant_fits(word, slot) ||
               (slot.type == Type::Ref && word.op == Op::Const && word.type.type == Type::Int && word.imm == 0);
    }

    std::uint32_t add_inst(Function& f, Inst in) {
        f.insts.push_back(std::move(in));
        return static_cast<std::uint32_t>(f.insts.size() - 1);
    }

    std::uint32_t add_block(Function& f, const Block& like) {
        Block block;
        block.origin_block = like.origin_block;
        block.origin_function = like.origin_function;
        block.loop_depth = like.loop_depth;
        block.cold = like.cold;
        f.blocks.push_back(std::move(block));
        return static_cast<std::uint32_t>(f.blocks.size() - 1);
    }

    // Copies `g` into `f` in place of the call at `site`.
    void splice(Function& f, const CallSite& site, const Function& g) {
        f.outlined_helper_exits += g.outlined_helper_exits;
        const auto x = site.block;
        const auto resume = f.blocks[x].succs.front();
        const auto call_state = f.insts[site.call].state;
        const auto& exit = *f.exits[f.insts[site.call].aux];
        std::vector<std::uint32_t> arguments(f.extras.begin() + f.insts[site.call].extra,
                                             f.extras.begin() + f.insts[site.call].extra + f.insts[site.call].count);
        const auto charged = f.insts[site.call].operands[0];
        // K at the call (none without inline kernels): the callee's K at its
        // entry, and throughout a callee without inline kernels.
        const auto kernel = f.insts[site.call].operands[1];
        const auto x_origin = f.insts[site.call];

        const auto oi = static_cast<std::uint32_t>(f.insts.size());
        const auto ob = static_cast<std::uint32_t>(f.blocks.size());
        const auto os = static_cast<std::uint32_t>(f.states.size());
        const auto oe = static_cast<std::uint32_t>(f.exits.size());
        const auto od = static_cast<std::uint32_t>(f.dispatch_tables.size());
        const auto op = static_cast<std::uint32_t>(f.programs.size());
        std::vector<std::uint32_t> type_test_map;
        type_test_map.reserve(g.type_tests.size());
        for (const auto& test : g.type_tests) {
            const auto found = std::find(f.type_tests.begin(), f.type_tests.end(), test);
            if (found != f.type_tests.end()) {
                type_test_map.push_back(static_cast<std::uint32_t>(found - f.type_tests.begin()));
            } else {
                type_test_map.push_back(static_cast<std::uint32_t>(f.type_tests.size()));
                f.type_tests.push_back(test);
            }
        }
        const auto entry = g.entries.front().ir_block;

        // What the callee's entry values are here: the arguments for its
        // parameters, zero and uninitialized for its other slots, the
        // caller's count after the call block's step.
        std::map<std::uint32_t, std::uint32_t> at_entry;
        std::vector<std::uint32_t> made;
        for (const auto id : g.blocks[entry].insts) {
            const auto& in = g.insts[id];
            Inst value;
            value.op = Op::Const;
            value.origin_block = x_origin.origin_block;
            value.origin_function = x_origin.origin_function;
            value.origin_seq = x_origin.origin_seq;
            const auto slot = static_cast<std::uint32_t>(in.imm);
            switch (in.op) {
            case Op::EntryLoad:
                if (slot < g.parameter_count && !constant_fits(f.insts[arguments[slot]], g.slot_types[slot])) {
                    at_entry[id] = arguments[slot];
                    continue;
                }
                if (slot < g.parameter_count) {
                    value.type = g.slot_types[slot];
                    value.imm = f.insts[arguments[slot]].imm;
                    break;
                }
                value.type = in.type;
                value.imm = 0;
                break;
            case Op::EntryFlag:
                value.type = integer(1);
                value.imm = slot < g.parameter_count ? 1 : 0;
                break;
            case Op::EntryCounter: at_entry[id] = in.imm == 0 ? charged : kernel; continue;
            default: continue;
            }
            const auto made_id = add_inst(f, std::move(value));
            made.push_back(made_id);
            at_entry[id] = made_id;
        }
        const auto shift = static_cast<std::uint32_t>(f.insts.size()) - oi;
        const auto map = [&](std::uint32_t v) -> std::uint32_t {
            if (v == none) return none;
            if (const auto found = at_entry.find(v); found != at_entry.end()) return found->second;
            return v + oi + shift;
        };

        // Instructions, operands, exits, dispatch tables and programs.
        for (const auto& source : g.insts) {
            auto in = source;
            for (auto& operand : in.operands) operand = map(operand);
            if (in.count != 0) {
                const auto first = static_cast<std::uint32_t>(f.extras.size());
                for (std::uint32_t i = 0; i < in.count; ++i) {
                    const auto v = g.extras[in.extra + i];
                    f.extras.push_back(in.op == Op::Gather && (i % 2) != 0 ? v : map(v));
                }
                in.extra = first;
            }
            if (in.state != none) in.state += os;
            in.guard = map(in.guard);
            if ((in.op == Op::StateCall && (in.flags & CheckReference) == 0) || in.op == Op::Helper || in.op == Op::Call ||
                in.op == Op::AllocObject || in.op == Op::Append) {
                in.aux += oe;
            }
            if (in.op == Op::Dispatch) in.imm += od;
            // The counter checks and the returns of a callee without inline
            // kernels see the caller's K, which does not change in it.
            if (in.op == Op::Budget && in.operands[1] == none) in.operands[1] = kernel;
            if (in.op == Op::Return && in.operands[2] == none) in.operands[2] = kernel;
            // Reuse matching caller type tests so GVN merges CheckKind across inlined calls.
            if (in.op == Op::CheckKind || in.op == Op::TestKind) in.imm = type_test_map.at(in.imm);
            f.insts.push_back(std::move(in));
        }
        f.exits.insert(f.exits.end(), g.exits.begin(), g.exits.end());
        f.dispatch_tables.insert(f.dispatch_tables.end(), g.dispatch_tables.begin(), g.dispatch_tables.end());
        for (const auto& [program, table] : g.dispatch_origins) f.dispatch_origins.emplace_back(program + op, table);
        f.programs.insert(f.programs.end(), g.programs.begin(), g.programs.end());
        f.call_frames.insert(g.call_frames.begin(), g.call_frames.end());
        f.call_results.insert(g.call_results.begin(), g.call_results.end());
        f.call_widths.insert(g.call_widths.begin(), g.call_widths.end());

        // Frame states: the callee's own level becomes an inlined frame
        // below the call's state.
        for (const auto& source : g.states) {
            auto state = source;
            for (std::uint32_t r = 0; r < state.slots.size(); ++r) {
                auto& slot = state.slots[r];
                auto& flag = state.flags[r];
                if (slot.kind == StateSlot::Kind::Value) slot.value = map(static_cast<std::uint32_t>(slot.value));
                if (flag.kind == StateFlag::Kind::Value) flag.value = map(flag.value);
                if (source.caller != none || r >= g.parameter_count) continue;
                // The frame push_frame makes holds the argument, initialized.
                if (slot.kind == StateSlot::Kind::Unchanged) slot = {StateSlot::Kind::Value, arguments[r]};
                if (flag.kind == StateFlag::Kind::Unchanged) flag = {StateFlag::Kind::One, 0};
            }
            state.blocks = map(state.blocks);
            state.kernel_steps = source.kernel_steps == none ? kernel : map(state.kernel_steps);
            state.program += op;
            if (source.caller != none) {
                state.caller += os;
            } else {
                state.caller = call_state;
                state.return_slot = exit.result_slot;
                state.return_block = exit.resume;
            }
            f.states.push_back(std::move(state));
        }

        // Blocks. The callee's entry blocks are left empty and unreached.
        const auto base = oi + shift;
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            auto block = g.blocks[b];
            block.entry = none;
            for (auto& p : block.preds) p += ob;
            for (auto& s : block.succs) s += ob;
            for (auto& id : block.insts) id += base;
            if (g.blocks[b].entry != none) {
                block.insts.clear();
                block.succs.clear();
            }
            f.blocks.push_back(std::move(block));
        }
        const auto first = g.blocks[entry].succs.front() + ob;
        replace_pred(f.blocks[first], entry + ob, x);

        // The call block jumps into the callee.
        {
            auto& insts = f.blocks[x].insts;
            std::erase_if(insts, [&](std::uint32_t id) {
                return id == site.write_back || id == site.call || id == site.reload || id == site.jump ||
                       id == site.kernel_reload || std::find(site.words.begin(), site.words.end(), id) != site.words.end();
            });
            insts.insert(insts.end(), made.begin(), made.end());
            insts.push_back(site.jump);
            f.blocks[x].succs = {first};
        }

        // The returns jump to the join, whose phis are the call's result and
        // the counter after the return block's step.
        const auto join = add_block(f, f.blocks[x]);
        std::vector<std::uint32_t> results;
        std::vector<std::uint32_t> counts;
        std::vector<std::uint32_t> kernel_counts;
        std::vector<std::vector<std::uint32_t>> extra_results;
        for (std::uint32_t b = ob; b < ob + g.blocks.size(); ++b) {
            auto& block = f.blocks[b];
            if (block.insts.empty() || f.insts[block.insts.back()].op != Op::Return) continue;
            const auto ret = block.insts.back();
            Inst jump;
            jump.op = Op::Jump;
            jump.origin_block = f.insts[ret].origin_block;
            jump.origin_function = f.insts[ret].origin_function;
            jump.origin_seq = f.insts[ret].origin_seq;
            // Retype float bit patterns and nil reference words to their result slots.
            std::vector<std::uint32_t> made_here;
            const auto typed = [&](std::uint32_t v, ValueType slot) {
                if (v == none || f.insts[v].op != Op::Const || fits(f.insts[v].type, slot)) return v;
                Inst constant;
                constant.op = Op::Const;
                constant.type = slot;
                constant.imm = f.insts[v].imm;
                constant.origin_block = f.insts[ret].origin_block;
                constant.origin_function = f.insts[ret].origin_function;
                constant.origin_seq = f.insts[ret].origin_seq;
                if (slot.type == Type::Ref) ++f.pass_counts["inline.result_nil"];
                made_here.push_back(add_inst(f, std::move(constant)));
                return made_here.back();
            };
            const auto value = typed(f.insts[ret].operands[1], f.insts[site.call].type);
            kernel_counts.push_back(f.insts[ret].operands[2]);
            if (extra_results.empty()) extra_results.resize(site.words.size());
            for (std::uint32_t w = 0; w < site.words.size() && w < f.insts[ret].count; ++w) {
                extra_results[w].push_back(typed(f.extras[f.insts[ret].extra + w], f.insts[site.words[w]].type));
            }
            auto& add = f.insts[ret];
            add.op = Op::CounterAdd;
            add.type = integer(64);
            add.operands[1] = none;
            add.operands[2] = none;
            add.count = 0;
            add.imm = 1;
            add.flags = 0;
            add.state = none;
            results.push_back(value);
            counts.push_back(ret);
            const auto jump_id = add_inst(f, std::move(jump));
            for (const auto id : made_here) f.blocks[b].insts.push_back(id);
            f.blocks[b].insts.push_back(jump_id);
            f.blocks[b].succs = {join};
            f.blocks[join].preds.push_back(b);
        }
        extra_results.resize(site.words.size());
        const auto phi = [&](std::uint32_t id, const std::vector<std::uint32_t>& operands) {
            auto& in = f.insts[id];
            in.op = Op::Phi;
            in.operands[0] = in.operands[1] = in.operands[2] = none;
            in.flags = 0;
            in.state = none;
            in.aux = none;
            in.imm = 0;
            in.extra = static_cast<std::uint32_t>(f.extras.size());
            in.count = static_cast<std::uint32_t>(operands.size());
            f.extras.insert(f.extras.end(), operands.begin(), operands.end());
        };
        auto& join_insts = f.blocks[join].insts;
        if (exit.result_slot != none) {
            phi(site.call, results);
            join_insts.push_back(site.call);
            // The call's words after the first: the callee's returns' words.
            for (std::uint32_t w = 0; w < site.words.size(); ++w) {
                phi(site.words[w], extra_results[w]);
                join_insts.push_back(site.words[w]);
            }
        }
        phi(site.reload, counts);
        join_insts.push_back(site.reload);
        if (site.kernel_reload != none) {
            phi(site.kernel_reload, kernel_counts);
            join_insts.push_back(site.kernel_reload);
        }
        if (exit.result_slot == none) {
            // Nothing reads the result of a call without a result slot.
            auto& in = f.insts[site.call];
            in.op = Op::Const;
            in.operands[0] = none;
            in.flags = 0;
            in.state = none;
            in.aux = none;
            in.imm = 0;
            in.count = 0;
            join_insts.push_back(site.call);
        }
        Inst to_resume;
        to_resume.op = Op::Jump;
        to_resume.origin_block = x_origin.origin_block;
        to_resume.origin_function = x_origin.origin_function;
        to_resume.origin_seq = x_origin.origin_seq;
        join_insts.push_back(add_inst(f, std::move(to_resume)));
        f.blocks[join].succs = {resume};
        replace_pred(f.blocks[resume], x, join);

        // The callee's entry checkpoint, and the caller's resume checkpoint.
        if (starts_with_budget(f, first) && !on_open_cycle(f, first)) remove_budget(f, first);
        // A resume block that a call not inlined returns to keeps its check:
        // the callee's blocks run before the caller's next ones.
        const bool after_call = std::any_of(f.blocks[resume].preds.begin(), f.blocks[resume].preds.end(),
                                            [&](std::uint32_t p) { return call_site(f, p).has_value(); });
        if (!after_call && starts_with_budget(f, resume) && !on_open_cycle(f, resume)) {
            const auto budget = first_non_phi(f, resume);
            for (std::uint32_t k = 0; k < f.blocks[resume].preds.size(); ++k) {
                const auto p = f.blocks[resume].preds[k];
                if (f.blocks[p].entry != none) check_on_edge(f, resume, k, budget);
            }
            remove_budget(f, resume);
        }

        f.max_inline_depth = std::max(f.max_inline_depth, g.max_inline_depth + 1);
        f.uses_float = f.uses_float || g.uses_float;
        f.inlined_calls += 1 + g.inlined_calls;
        if (const auto inherited = g.pass_counts.find("inline.result_nil"); inherited != g.pass_counts.end()) {
            f.pass_counts["inline.result_nil"] += inherited->second;
        }
        f.class_tested_dispatches += g.class_tested_dispatches;
    }

    static void remove_budget(Function& f, std::uint32_t block) {
        auto& insts = f.blocks[block].insts;
        const auto budget = first_non_phi(f, block);
        insts.erase(std::find(insts.begin(), insts.end(), budget));
    }

    // Puts a copy of the Budget `budget` of `block` at the end of its entry
    // predecessor number `k`, with the block's phis read on that edge.
    static void check_on_edge(Function& f, std::uint32_t block, std::uint32_t k, std::uint32_t budget) {
        const auto pred = f.blocks[block].preds[k];
        std::map<std::uint32_t, std::uint32_t> on_edge;
        for (const auto id : f.blocks[block].insts) {
            const auto& in = f.insts[id];
            if (in.op != Op::Phi) break;
            on_edge[id] = f.extras[in.extra + k];
        }
        const auto edge = [&](std::uint32_t v) {
            const auto found = on_edge.find(v);
            return found == on_edge.end() ? v : found->second;
        };
        auto state = f.states[f.insts[budget].state];
        for (auto& slot : state.slots) {
            if (slot.kind == StateSlot::Kind::Value) slot.value = edge(static_cast<std::uint32_t>(slot.value));
        }
        for (auto& flag : state.flags) {
            if (flag.kind == StateFlag::Kind::Value) flag.value = edge(flag.value);
        }
        state.blocks = state.blocks == none ? none : edge(state.blocks);
        state.kernel_steps = state.kernel_steps == none ? none : edge(state.kernel_steps);
        auto check = f.insts[budget];
        check.operands[0] = edge(check.operands[0]);
        if (check.operands[1] != none) check.operands[1] = edge(check.operands[1]);
        check.state = static_cast<std::uint32_t>(f.states.size());
        f.states.push_back(std::move(state));
        f.insts.push_back(std::move(check));
        auto& insts = f.blocks[pred].insts;
        insts.insert(insts.end() - 1, static_cast<std::uint32_t>(f.insts.size() - 1));
    }

    // A chain of class tests at the end of dispatch block `d`: for each
    // (tag, exit) in order, a jump to the exit's code when the tag is the
    // one tested, and after the last the block's Dispatch, unchanged.
    void class_tests(Function& f, std::uint32_t d, const std::vector<std::pair<std::uint64_t, std::uint32_t>>& tests) {
        const auto dispatch = f.blocks[d].insts.back();
        const auto tag = f.insts[dispatch].operands[0];
        const auto exits = f.blocks[d].succs;
        const auto generic = add_block(f, f.blocks[d]);
        f.blocks[d].insts.pop_back();
        f.blocks[generic].insts.push_back(dispatch);
        f.blocks[generic].succs = exits;
        for (const auto s : exits) replace_pred(f.blocks[s], d, generic);
        f.blocks[d].succs.clear();
        const auto origin = f.insts[dispatch];
        const auto make = [&](Inst in) {
            in.origin_block = origin.origin_block;
            in.origin_function = origin.origin_function;
            in.origin_seq = origin.origin_seq;
            return add_inst(f, std::move(in));
        };
        auto current = d;
        for (std::size_t i = 0; i < tests.size(); ++i) {
            const auto [value, exit] = tests[i];
            Inst constant;
            constant.op = Op::Const;
            constant.type = integer(bits_of(value));
            constant.imm = value;
            const auto c = make(std::move(constant));
            Inst equal;
            equal.op = Op::Lift;
            equal.type = integer(1);
            equal.lifted.op = lift::Opcode::Equal;
            equal.lifted.width = 64;
            equal.operands[0] = tag;
            equal.operands[1] = c;
            const auto e = make(std::move(equal));
            Inst branch;
            branch.op = Op::Branch;
            branch.operands[0] = e;
            const auto br = make(std::move(branch));
            const auto next = i + 1 == tests.size() ? generic : add_block(f, f.blocks[d]);
            auto& block = f.blocks[current];
            block.insts.insert(block.insts.end(), {c, e, br});
            const auto target = exits[exit];
            block.succs = {target, next};
            f.blocks[target].preds.push_back(current);
            f.blocks[next].preds.push_back(current);
            current = next;
        }
    }

    const nvr::Image& image_;
    const InlineSource& source_;
    std::uint64_t limit_ = 0;
    std::uint64_t total_ = 0;
    // Callees prepared so far, by inline chain, function and level.
    std::map<std::vector<std::uint32_t>, PreparedCallee> prepared_;
};

} // namespace

std::string inline_calls(const nvr::Image& image, Function& function, const InlineSource& source, bool verify) {
    if (function.region == nullptr) return {};
    Inliner(image, source).run(function);
    if (!verify && function.inlined_calls == 0) return {};
    const auto violations = tier3::verify(image, function);
    if (violations.empty()) return {};
    if (!verify) return violations.front();
    std::fprintf(stderr, "neura: NEURA_TIER3_VERIFY: the IR of function %u is not well formed after inlining:\n",
                 function.function);
    for (const auto& violation : violations) std::fprintf(stderr, "  %s\n", violation.c_str());
    std::fprintf(stderr, "%s", describe(function).c_str());
    std::abort();
}

} // namespace neura::nvm::tier3
