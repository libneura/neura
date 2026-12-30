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
// most 4 levels deep, has at most 128 blocks and 800 ops after its own
// inlining, and keeps the native program within 16 times the root's ops and
// 60000. After its own inlining it has no Helper, no Call, no Leave and no
// write-back: inlined code writes a frame only on the slow path of an
// allocation or append (AllocObject, Append), which materializes every frame
// of its state, runs the helper, and leaves at the helper's resume block. Its arguments and return
// values fit the types of the slots they go to. A callee whose function has a storage region
// operation (NVR 1.7), lifted or not, is never inlined: its regions belong to its own frame,
// which only a call pushes, and its Return releases them through the return helper. Host, scheduler and message
// exits are deoptimizations in function programs already.
//
// Leaf paths: a function that calls itself from two places or more, whose code
// runs straight to a branch on a test of its integer arguments and returns
// without a frame on exactly one side (its base case). Each of those calls
// tests the arguments first and has that side inlined; the call stays for the
// other.
//
// Dispatch and closure sites: the exits the recorded tags select (at most 6,
// not megamorphic) whose callees each pass those rules with at most 16 blocks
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
#include <functional>
#include <iterator>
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

namespace {

constexpr std::uint32_t max_depth = 4;
constexpr std::uint64_t max_callee_blocks = 128;
constexpr std::uint64_t max_callee_ops = 800;
constexpr std::uint64_t max_dispatch_blocks = 16;
constexpr std::size_t max_class_exits = 6;
constexpr std::uint64_t max_total_ops = 60000;
constexpr std::uint64_t max_growth = 16;
// Callees that never ran far enough for a program of their own (open
// callees) come after the others and have a room of their own: this part of
// the program's, and this many image blocks to form programs of.
constexpr std::uint64_t open_share = 4;
constexpr std::uint64_t max_formed_blocks = 64;
// The proofs of their blocks take longer than anything else here, about in
// proportion to the graphs' nodes: this many for one native program, enough
// for a few cheap operations and too few for a 64-bit multiplication, which
// a call that is never made may not pay back.
constexpr std::uint64_t max_proved_nodes = 512;
// What inlining a function saves is the call. For a large one that is little
// beside its copies: one that only open callees keep out is made inlinable
// up to this size, theirs included.
constexpr std::uint64_t max_opened_blocks = 32;
constexpr std::uint64_t max_opened_ops = 128;
// A function further up that has open callees somewhere below it, up to this
// size: with their copies in it too, a larger one costs more to compile than
// its calls do.
constexpr std::uint64_t max_ops_above_open = 256;
// And one that the root calls itself, in a loop, up to this size.
constexpr std::uint64_t max_root_open_blocks = 16;
constexpr std::uint64_t max_root_open_ops = 16;
// A function with more blocks than this hardly ever stays within those
// operations: it is not formed only to be refused.
constexpr std::size_t max_root_open_image_blocks = 4;
constexpr std::uint64_t max_extended_caller_cost = 200000;
constexpr std::uint64_t max_extended_program_cost = 300000;

// A function program's size in the units of the limits.
struct Size {
    std::uint64_t blocks = 0;
    std::uint64_t ops = 0;
    std::uint64_t extended = 0;
    // The ops among `ops` that come from open callees.
    std::uint64_t open = 0;
    // Those of `open` that no settled callee has around them.
    std::uint64_t bare = 0;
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

// Whether a path from `block` comes back to it, without reaching a block
// that starts with a Budget (`block` itself not counted as one) when `open`.
bool on_cycle(const Function& f, std::uint32_t block, bool open) {
    std::vector<std::uint8_t> seen(f.blocks.size(), 0);
    std::vector<std::uint32_t> work(f.blocks[block].succs.begin(), f.blocks[block].succs.end());
    while (!work.empty()) {
        const auto b = work.back();
        work.pop_back();
        if (b == block) return true;
        if (seen[b] || (open && starts_with_budget(f, b))) continue;
        seen[b] = 1;
        for (const auto s : f.blocks[b].succs) work.push_back(s);
    }
    return false;
}

bool on_open_cycle(const Function& f, std::uint32_t block) { return on_cycle(f, block, true); }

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

// The part of a callee that returns without a call or a helper, behind one
// test of its arguments: `ir` is the callee with only that side of the
// branch on `test`, an instruction of it, which is taken when the test is
// `side`.
struct LeafPath {
    std::shared_ptr<const Function> ir;
    std::uint32_t test = none;
    bool side = false;
    Size size;
    // A second choice that also covers a parent whose children all
    // take the leaf path. Its caller tests the wider bound in place of 0.
    std::shared_ptr<const LeafPath> parent;
    std::uint32_t bound = 0;
};

// Why a callee is refused that still has a call or a helper.
constexpr const char* needs_a_frame = "callee requires a frame or helper";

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
    Inliner(const nvr::Image& image, const InlineSource& source, Variant variant)
        : image_(image), source_(source), variant_(variant) {}

    void run(Function& root) {
        const auto own = size_of(*root.region);
        limit_ = std::min<std::uint64_t>(max_growth * own.ops, max_total_ops);
        total_ = own.ops;
        std::vector<std::uint32_t> chain{root.function};
        inline_into(root, chain, 0, own);
        if (opened_ != 0) root.pass_counts["inline.open"] += opened_;
        detail::drop_call_cells(root);
        detail::remove_unreachable(root);
        detail::compact(root);
        detail::compute_budgets(root);
    }

private:
    void refuse(const char* reason) { ++source_.refusals[reason]; }
    const KeptTags* kept(const tier2::Region& program) const { return source_.kept ? source_.kept(program) : nullptr; }
    void leave(std::uint32_t open, std::uint32_t within) {
        if (source_.left) source_.left(open, within);
    }

    // Keep original call-block indices while choosing sites. A caller with no
    // local kernel needs its K built in SSA only if an accepted callee uses it.
    struct Plan {
        std::vector<std::pair<std::uint32_t, std::shared_ptr<const Function>>> calls;
        std::vector<std::pair<std::uint32_t, LeafPath>> leaf_paths;
        using ClassTests = std::vector<std::pair<std::uint64_t, std::uint32_t>>;
        std::vector<std::pair<std::uint32_t, ClassTests>> dispatches;
        // Dispatches inlined without tests of their own that leave native code
        // at a class they have not seen.
        std::uint32_t leaving_dispatches = 0;
    };

    // Inlines what the rules allow into `f`, at `level` below the root, with
    // the functions of `chain` (f's included) above it. Returns f's size
    // after its own inlining, starting from `own`.
    Size inline_into(Function& f, std::vector<std::uint32_t>& chain, std::uint32_t level, Size own,
                     std::span<const std::uint32_t> cold_blocks = {}) {
        // The blocks that are exits of a Dispatch, and the Dispatch blocks.
        std::vector<std::uint8_t> dispatch_exit(f.blocks.size(), 0);
        std::vector<std::uint32_t> dispatches;
        std::vector<std::uint32_t> calls;
        bool unsupported = false;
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
            else if (has_call) {
                refuse("unsupported call sequence");
                unsupported = true;
            }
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
        const auto initial_open = total_open_;
        std::uint64_t caller_growth = 0;
        const auto room = [&](const Size& add, const Growth& growth) {
            const bool fits_legacy = level == 0 ? total_ + add.ops - add.open <= limit_ &&
                                                     total_open_ + add.open <= limit_ / open_share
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
            own.open += add.open;
            own.bare += add.bare;
            caller_growth += growth.caller;
            if (level == 0) {
                total_ += add.ops - add.open;
                total_open_ += add.open;
            }
        };
        // A function that makes two calls of itself or more ends at least
        // every other of its activations at a base case. (One that makes only
        // one of them each time, as a search does, gains little and pays the
        // test.)
        const bool branching = level == 0 && std::ranges::count_if(calls, [&](std::uint32_t b) {
            return f.insts[call_site(f, b)->call].imm == f.function;
        }) >= 2;
        // Calls of open callees come last, and only where they are worth a
        // program: in a loop of the root, or where nothing else keeps `f`
        // from being inlined itself.
        // A dispatch with a single exit is a call of that exit's callee.
        const auto callee_at = [&](std::uint32_t b) {
            const auto site = call_site(f, b);
            return site ? static_cast<std::uint32_t>(f.insts[site->call].imm) : none;
        };
        const auto single_exit = [&](std::uint32_t d) {
            const auto table = static_cast<std::uint32_t>(f.insts[f.blocks[d].insts.back()].imm);
            if (table >= f.dispatch_tables.size() || f.dispatch_tables[table].exits.size() != 1) return none;
            const auto exit = f.dispatch_tables[table].exits.front().second;
            return exit < f.blocks[d].succs.size() ? callee_at(f.blocks[d].succs[exit]) : none;
        };
        const auto settled = [&](std::uint32_t callee) {
            return callee == none || !source_.program || source_.program(callee, f.function).settled;
        };
        const auto open = std::stable_partition(calls.begin(), calls.end(), [&](std::uint32_t b) { return settled(callee_at(b)); });
        const auto open_dispatch =
            std::stable_partition(dispatches.begin(), dispatches.end(), [&](std::uint32_t d) { return settled(single_exit(d)); });
        const auto plan_call = [&](std::uint32_t b, bool wanted) {
            const auto site = *call_site(f, b);
            const auto& call = f.insts[site.call];
            const auto callee = prepare(static_cast<std::uint32_t>(call.imm), chain, level + 1, max_callee_blocks, wanted);
            if (!callee) {
                if (!branching || call.imm != f.function) return;
                auto leaf = leaf_path(static_cast<std::uint32_t>(call.imm), chain);
                if (!leaf || !compatible(f, site, *leaf->ir)) return;
                if (const auto& parent = leaf->parent; parent && compatible(f, site, *parent->ir)) {
                    const Growth growth{0, clone_cost(f, site, *parent->ir)};
                    if (room(parent->size, growth)) {
                        grow(parent->size, growth);
                        plan.leaf_paths.emplace_back(b, *parent);
                        return;
                    }
                }
                const Growth growth{0, clone_cost(f, site, *leaf->ir)};
                if (!room(leaf->size, growth)) return;
                grow(leaf->size, growth);
                plan.leaf_paths.emplace_back(b, *std::move(leaf));
                return;
            }
            const auto cost = callee->outlines_helper || callee->size.extended != 0
                                  ? clone_cost(f, site, *callee->ir) : 0;
            const Growth growth{callee->outlines_helper ? cost : 0, cost};
            if (!room(callee->size, growth)) return;
            if (!compatible(f, site, *callee->ir)) {
                refuse("arguments or results do not fit");
                return;
            }
            plan.calls.emplace_back(b, callee->ir);
            grow(callee->size, growth);
        };
        for (auto b = calls.begin(); b != open; ++b) plan_call(*b, false);
        for (auto d = dispatches.begin(); d != open_dispatch; ++d) plan_dispatch(f, *d, chain, level, room, grow, plan, false);
        if (open != calls.end() || open_dispatch != dispatches.end()) {
            const auto settled_sites = static_cast<std::size_t>((open - calls.begin()) + (open_dispatch - dispatches.begin()));
            Opening opened;
            const auto small = [&](std::uint32_t callee) {
                if (!can_open(callee, chain, level + 1, opened)) return false;
                return within_room(opened) && own.blocks + opened.blocks <= max_opened_blocks;
            };
            const bool alone =
                level != 0 && own.ops <= max_opened_ops && !unsupported && plan.calls.size() == settled_sites &&
                plan.dispatches.empty() && !needs_a_frame_apart_from_calls(f) &&
                std::all_of(open, calls.end(), [&](auto b) { return small(callee_at(b)); }) &&
                std::all_of(open_dispatch, dispatches.end(), [&](auto d) { return small(single_exit(d)); });
            const auto in_the_root = [&](std::uint32_t b, std::uint32_t callee) {
                Opening one;
                return on_cycle(f, b, false) && can_open(callee, chain, level + 1, one) &&
                       one.blocks <= max_root_open_blocks && within_room(one);
            };
            const auto plan_open = [&](std::uint32_t b, std::uint32_t callee, const auto& plan_site) {
                const auto planned = plan.calls.size();
                plan_site(level == 0 ? in_the_root(b, callee) : alone);
                if (plan.calls.size() != planned) ++opened_;
                else leave(callee, f.function);
            };
            for (auto b = open; b != calls.end(); ++b) {
                plan_open(*b, callee_at(*b), [&](bool wanted) { plan_call(*b, wanted); });
            }
            for (auto d = open_dispatch; d != dispatches.end(); ++d) {
                plan_open(*d, single_exit(*d),
                          [&](bool wanted) { plan_dispatch(f, *d, chain, level, room, grow, plan, wanted); });
            }
        }
        const bool brings_kernel =
            std::ranges::any_of(plan.calls, [](const auto& call) { return call.second->inline_kernels; }) ||
            std::ranges::any_of(plan.leaf_paths, [](const auto& call) { return call.second.ir->inline_kernels; });
        if (brings_kernel ? !f.inline_kernels : f.kernel_steps_ahead) {
            // Use the same SSA builder as a caller with a local square root.
            // It threads K from every entry through phis, budgets, frame
            // states, calls and their reloads. The underlying CFG is identical.
            // Or take K out again, which was expected here in vain.
            auto rebuilt = level == 0 ? build(image_, *f.region, false, f.variant, brings_kernel, kept(*f.region))
                                      : build_inline_callee(image_, *f.region, variant_, brings_kernel, cold_blocks, kept(*f.region));
            if (!rebuilt.program) {
                refuse("caller kernel counter could not be lowered");
                total_ = initial_total;
                total_open_ = initial_open;
                return initial;
            }
            if (level != 0) restrict_to_function_entry(rebuilt.program->ir);
            f = std::move(rebuilt.program->ir);
        }
        if (brings_kernel && f.kernel_steps_ahead) ++f.pass_counts["inline.kernel_counter"];
        f.kernel_steps_ahead = false;
        for (const auto& [block, callee] : plan.calls) splice(f, call_site(f, block).value(), *callee);
        for (const auto& [block, leaf] : plan.leaf_paths) splice_leaf_path(f, block, leaf);
        for (const auto& [dispatch, tests] : plan.dispatches) {
            class_tests(f, dispatch, tests);
            ++f.class_tested_dispatches;
        }
        f.class_tested_dispatches += plan.leaving_dispatches;
        return own;
    }

    template <typename Room, typename Grow>
    void plan_dispatch(const Function& f, std::uint32_t d, std::vector<std::uint32_t>& chain, std::uint32_t level,
                         const Room& room, const Grow& grow, Plan& plan, bool wanted) {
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
        bool each = false;
        if (monomorphic) {
            exits.push_back(table.exits.front().second);
        } else {
            const auto [program, index] = f.dispatch_origins[table_index];
            const auto* record = source_.record ? source_.record(*f.programs[program], index) : nullptr;
            std::vector<std::uint64_t> tags;
            if (record == nullptr) return refuse("no dispatch profile");
            if (!record->read(tags)) return refuse("too many receiver classes");
            each = record->late.load(std::memory_order_relaxed);
            for (const auto tag : tags) {
                const auto found = std::lower_bound(table.exits.begin(), table.exits.end(), tag,
                                                    [](const auto& entry, std::uint64_t key) { return entry.first < key; });
                if (found == table.exits.end() || found->first != tag) continue;
                tests.emplace_back(tag, found->second);
                if (std::find(exits.begin(), exits.end(), found->second) == exits.end()) exits.push_back(found->second);
            }
            if (exits.size() > max_class_exits) return refuse("too many dispatch exits");
        }
        if (exits.empty()) return refuse("no profiled dispatch target");
        // Every exit's callee must pass, or nothing is inlined here. After a
        // late target (DispatchRecord::late) one that does not pass is left to
        // the original dispatch, behind the class tests of the others.
        std::vector<std::pair<CallSite, Callee>> chosen;
        const auto block_limit = monomorphic ? max_callee_blocks : max_dispatch_blocks;
        const auto choose = [&](std::uint32_t exit) {
            if (exit == table.fallback || exit >= f.blocks[d].succs.size()) {
                refuse("unsupported dispatch exit");
                return false;
            }
            const auto block = f.blocks[d].succs[exit];
            const auto site = call_site(f, block);
            if (!site || f.blocks[block].preds.size() != 1 || f.insts[f.blocks[block].insts.front()].op == Op::Phi) {
                refuse("unsupported dispatch exit");
                return false;
            }
            const auto callee =
                prepare(static_cast<std::uint32_t>(f.insts[site->call].imm), chain, level + 1, block_limit, wanted);
            if (!callee) return false;
            if (!compatible(f, *site, *callee->ir)) {
                refuse("arguments or results do not fit");
                return false;
            }
            chosen.emplace_back(*site, *callee);
            return true;
        };
        const auto leave_to_dispatch = [&](std::uint32_t exit) {
            std::erase_if(tests, [&](const auto& test) { return test.second == exit; });
        };
        std::vector<std::uint32_t> passed;
        for (const auto exit : exits) {
            if (choose(exit)) passed.push_back(exit);
            else if (each) leave_to_dispatch(exit);
            else return;
        }
        if (passed.empty()) return;
        // When every listed tag has been seen, the dispatch itself is
        // the whole set of tests, including the original fallback. Keeping
        // one edge per arm also lets a later dispatch use the selected tag.
        if (tests.size() == table.exits.size()) tests.clear();
        // A dispatch is accepted as a group. If an extension enables one
        // arm, charge the whole group and its additional class tests.
        Size added;
        Growth growth;
        const auto fits = [&] {
            added = {};
            growth = {};
            bool extends_caller = false;
            bool extends_program = false;
            for (const auto& [site, callee] : chosen) {
                added.ops += callee.size.ops;
                added.blocks += callee.size.blocks;
                added.open += callee.size.open;
                extends_caller |= callee.outlines_helper || (!monomorphic && callee.size.blocks > max_dispatch_blocks);
                extends_program |= callee.size.extended != 0;
            }
            if (extends_caller || extends_program) {
                growth.program = 4 + 4 * tests.size();
                for (const auto& [site, callee] : chosen) growth.program += clone_cost(f, site, *callee.ir);
                if (extends_caller) growth.caller = growth.program;
            }
            return room(added, growth);
        };
        while (!fits()) {
            // The targets are in the order in which they came first.
            if (!each || chosen.size() == 1) return;
            if (tests.empty()) {
                for (const auto& [tag, exit] : table.exits) tests.emplace_back(tag, exit);
            }
            leave_to_dispatch(passed.back());
            passed.pop_back();
            chosen.pop_back();
        }
        for (const auto& [site, callee] : chosen) plan.calls.emplace_back(site.block, callee.ir);
        grow(added, growth);
        // A dispatch that keeps only the targets it has seen tests the class
        // itself, and leaves native code at any other.
        const auto [origin, original] = f.dispatch_origins[table_index];
        const bool leaves = table.exits.size() < f.programs[origin]->dispatch_tables[original].exits.size();
        if (!tests.empty()) plan.dispatches.emplace_back(d, std::move(tests));
        else if (leaves) ++plan.leaving_dispatches;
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

    // The image blocks of open callees, and the graph nodes to prove for them.
    struct Opening {
        std::uint64_t blocks = 0;
        std::uint64_t nodes = 0;
    };
    bool within_room(const Opening& more) const {
        return formed_.blocks + more.blocks <= max_formed_blocks && formed_.nodes + more.nodes <= max_proved_nodes;
    }

    // Whether an open callee has a program or can get one that could be
    // inlined at `level` below `chain`, by what the image tells without
    // forming it: neither may a function it calls stand in the way. Adds what
    // they need to `needs`.
    bool can_open(std::uint32_t function, std::vector<std::uint32_t>& chain, std::uint32_t level, Opening& needs) const {
        if (level > max_depth || std::find(chain.begin(), chain.end(), function) != chain.end()) return false;
        const auto found = source_.program(function, chain.back());
        if (found.region != nullptr) {
            if (!found.settled) needs.blocks += found.region->blocks.size();
            return true;
        }
        const auto& image = image_.functions.at(function);
        if (level == 1 && image.blocks.size() > max_root_open_image_blocks) return false;
        needs.blocks += image.blocks.size();
        if (found.settled || !source_.can_form || needs.blocks > max_formed_blocks || uses_storage_regions(image) ||
            makes_requests(image)) return false;
        const auto nodes = source_.can_form(function);
        if (!nodes) return false;
        needs.nodes += *nodes;
        chain.push_back(function);
        const bool calls_too = std::ranges::all_of(image.blocks, [&](const nvr::Block& block) {
            return std::ranges::all_of(block.exits, [&](const nvr::Exit& exit) {
                return exit.kind != nvr::ExitKind::Call || can_open(exit.target, chain, level + 1, needs);
            });
        });
        chain.pop_back();
        return calls_too;
    }

    // Whether `f` has an operation that needs a frame of its own besides its
    // calls.
    static bool needs_a_frame_apart_from_calls(const Function& f) {
        return std::ranges::any_of(f.blocks, [&](const Block& block) {
            return std::ranges::any_of(block.insts, [&](std::uint32_t id) {
                return f.insts[id].op == Op::Helper || f.insts[id].op == Op::Leave;
            });
        });
    }

    // The blocks of a loop-free callee that call a function which has run,
    // but far too little to be compiled. The checkpoint of such an exit
    // precedes the call's assignments, counter update and poll.
    std::vector<std::uint32_t> cold_calls(const tier2::Region& program) const {
        std::vector<std::uint32_t> blocks;
        if (std::ranges::any_of(program.entries, [](const auto& e) { return e.loop_header; })) return blocks;
        const auto& function = image_.functions[program.function];
        for (const auto& op : program.code) {
            if (op.code != tier2::Code::Call || op.a == program.function || op.a >= image_.functions.size() ||
                op.block >= function.blocks.size()) continue;
            if (std::ranges::all_of(function.blocks[op.block].exits, [&](const auto& exit) {
                    return exit.kind == nvr::ExitKind::Trap || (exit.kind == nvr::ExitKind::Call && exit.target == op.a);
                }) && source_.program(op.a, program.function).cold) {
                blocks.push_back(op.block);
            }
        }
        return blocks;
    }

    // The graph of a callee with its own calls inlined, or the reason why it
    // has none. The calls of `cold_blocks` are exits in it; they stay so if
    // the kernel counter forces a second SSA build.
    void prepare_body(const tier2::Region& program, std::vector<std::uint32_t>& chain, std::uint32_t level, const Size& base,
                      bool settled, std::span<const std::uint32_t> cold_blocks, PreparedCallee& prepared) {
        prepared.refusal = nullptr;
        auto built = build_inline_callee(image_, program, variant_, false, cold_blocks, kept(program));
        if (!built.program) {
            prepared.refusal = "callee could not be lowered";
            return;
        }
        auto& ir = built.program->ir;
        restrict_to_function_entry(ir);
        const bool outlines_helper = ir.outlined_helper_exits != 0;
        chain.push_back(program.function);
        auto own = inline_into(ir, chain, level, base, cold_blocks);
        chain.pop_back();
        if (!settled) own.open = own.bare = own.ops;
        prepared.refusal = inlining_refusal(ir, own);
        const auto most = settled ? max_opened_ops : level == 1 ? max_root_open_ops : max_callee_ops;
        if (!prepared.refusal && ((own.bare != 0 && own.ops > most) ||
                                  (settled && own.open != 0 && own.ops > max_ops_above_open))) {
            prepared.refusal = "open callees make the callee large";
        }
        if (prepared.refusal) return;
        // Only the function that calls them has to be that small. Its callers
        // would otherwise lose their inlining to a call on a path that never
        // ran.
        if (settled) own.bare = 0;
        detail::remove_unreachable(ir);
        detail::compact(ir);
        if (!cold_blocks.empty() && std::ranges::none_of(ir.insts, [](const Inst& in) { return in.op == Op::Return; })) {
            prepared.refusal = "no return without an outlined call";
            return;
        }
        prepared.callee = Callee{std::make_shared<const Function>(std::move(ir)), own, outlines_helper};
    }

    // The callee `function`'s IR after its own inlining at `level`, when it
    // passes the rules; `max_blocks` is the most blocks it may have. The
    // program of an open callee is used, and formed, only when `wanted`.
    std::optional<Callee> prepare(std::uint32_t function, std::vector<std::uint32_t>& chain, std::uint32_t level,
                                  std::uint64_t max_blocks, bool wanted = false) {
        const auto reject = [&](const char* reason) -> std::optional<Callee> {
            refuse(reason);
            return std::nullopt;
        };
        // No recursion on the current chain.
        if (std::find(chain.begin(), chain.end(), function) != chain.end()) return reject("recursive call");
        const auto found_program = source_.program ? source_.program(function, chain.back()) : InlineSource::CalleeProgram{};
        const auto* program = found_program.region;
        if (!found_program.settled) {
            if (wanted && program == nullptr && source_.form) {
                formed_.blocks += image_.functions.at(function).blocks.size();
                formed_.nodes += source_.can_form(function).value_or(0);
                program = source_.form(function);
            }
            if (!wanted || program == nullptr) {
                leave(function, chain.back());
                return reject("callee program not settled");
            }
        }
        if (program == nullptr) return reject("callee has no function program");
        if (!program->program || program->entries.empty() || program->entries.front().block != 0) {
            return reject("callee has no function entry");
        }
        for (const auto slot : program->entries.front().reads) {
            if (slot >= program->parameter_count) return reject("callee entry reads non-parameters");
        }
        if (uses_storage_regions(image_.functions.at(function))) return reject("callee uses storage regions");
        if (makes_requests(image_.functions.at(function))) return reject("callee makes a host request");
        const auto base = size_of(*program);
        if (base.blocks > max_blocks) return reject("callee block limit");
        if (base.ops > max_callee_ops) return reject("callee operation limit");
        auto key = chain;
        key.push_back(function);
        key.push_back(level);
        const auto [found, inserted] = prepared_.try_emplace(std::move(key));
        auto& prepared = found->second;
        if (inserted) {
            prepare_body(*program, chain, level, base, found_program.settled, {}, prepared);
            // A call that is left on a side path need not keep the callee
            // out: where it hardly ever runs it becomes an exit instead.
            if (prepared.refusal == needs_a_frame && level == 1) {
                const auto cold_blocks = cold_calls(*program);
                if (!cold_blocks.empty()) {
                    prepare_body(*program, chain, level, base, found_program.settled, cold_blocks, prepared);
                }
            }
        }
        if (prepared.refusal) return reject(prepared.refusal);
        if (prepared.callee->size.blocks > max_blocks) return reject("callee block limit after nested inlining");
        return prepared.callee;
    }

    // Whether the value `id` of a callee can be computed at a call of it,
    // before the call: comparisons and logic, none of which can fail, on
    // integer parameters and constants.
    static bool from_arguments(const Function& g, std::uint32_t id, unsigned depth = 0) {
        if (id == none || depth > 4) return false;
        const auto& in = g.insts[id];
        if (in.type.type != Type::Int) return false;
        switch (in.op) {
        case Op::Const: return true;
        case Op::EntryLoad: return in.imm < g.parameter_count;
        case Op::Phi: return in.count == 1 && from_arguments(g, g.extras[in.extra], depth + 1);
        case Op::Lift: break;
        default: return false;
        }
        switch (in.lifted.op) {
        case lift::Opcode::Equal:
        case lift::Opcode::NotEqual:
        case lift::Opcode::Less:
        case lift::Opcode::LessEqual:
        case lift::Opcode::Greater:
        case lift::Opcode::GreaterEqual:
        case lift::Opcode::And:
        case lift::Opcode::Or:
            return from_arguments(g, in.operands[0], depth + 1) && from_arguments(g, in.operands[1], depth + 1);
        case lift::Opcode::Not: return from_arguments(g, in.operands[0], depth + 1);
        default: return false;
        }
    }

    // Whether the code from `block` on returns, and reaches nothing that
    // needs a frame of its own.
    static bool returns_without_a_frame(const Function& g, std::uint32_t block) {
        std::vector<std::uint8_t> seen(g.blocks.size(), 0);
        std::vector<std::uint32_t> work{block};
        seen[block] = 1;
        bool returns = false;
        while (!work.empty()) {
            const auto b = work.back();
            work.pop_back();
            for (const auto id : g.blocks[b].insts) {
                const auto op = g.insts[id].op;
                if (needs_frame(g.insts[id])) return false;
                returns |= op == Op::Return;
            }
            for (const auto s : g.blocks[b].succs) {
                if (!seen[s]) {
                    seen[s] = 1;
                    work.push_back(s);
                }
            }
        }
        return returns;
    }

    // A kernel called directly needs none, but takes most of the time of the
    // function around it: copies of that function would cost more to compile
    // than the frames they save.
    static bool needs_frame(const Inst& in) {
        const auto op = in.op;
        if (op == Op::FastOp && charges_steps(in.imm)) return true;
        return op == Op::Call || op == Op::Helper || op == Op::Leave || op == Op::WriteBack || op == Op::PureKernel;
    }

    // A constructor that branches on a signed parameter x > 0 can inline
    // one more level when every self-call passes x - d with a positive
    // constant d. For x <= 0 there is no call. For 0 < x <= min(d), every
    // child receives a nonpositive argument, even for wrapping subtraction.
    // The real arithmetic, its checks and the original branch still run.
    struct Children {
        std::uint32_t bound = 0x7fffffff;
        std::vector<std::uint32_t> sites;
    };
    std::optional<Children> leaf_children(const Function& g, const LeafPath& leaf) const {
        if (leaf.side || task_variant(variant_) || g.inline_kernels || g.max_inline_depth + 2 > max_depth)
            return std::nullopt;
        const auto& test = g.insts[leaf.test];
        if (test.op != Op::Lift || test.lifted.op != lift::Opcode::Greater ||
            !test.lifted.is_signed || test.lifted.width != 32) return std::nullopt;
        if (std::ranges::none_of(g.insts, [](const Inst& in) { return in.op == Op::AllocObject; }))
            return std::nullopt;
        const auto source = [&](std::uint32_t id) {
            for (unsigned n = 0; n < 12 && id != none; ++n) {
                const auto& in = g.insts[id];
                if (in.op != Op::Phi || in.count != 1) return id;
                id = g.extras[in.extra];
            }
            return none;
        };
        const auto arg = source(test.operands[0]), zero = source(test.operands[1]);
        if (arg == none || g.insts[arg].op != Op::EntryLoad || g.insts[arg].type.width != 32 ||
            zero == none || g.insts[zero].op != Op::Const || g.insts[zero].imm != 0) return std::nullopt;
        const auto slot = g.insts[arg].imm;
        Children children;
        for (std::uint32_t b = 0; b < g.blocks.size(); ++b) {
            bool has_call = false;
            const auto site = call_site(g, b, &has_call);
            if (!has_call) continue;
            if (!site || children.sites.size() >= 4) return std::nullopt;
            const auto& call = g.insts[site->call];
            if (call.imm != g.function || slot >= call.count) return std::nullopt;
            const auto next = source(g.extras[call.extra + slot]);
            if (next == none) return std::nullopt;
            const auto& update = g.insts[next];
            if (update.op != Op::Lift || update.lifted.width != 32 || source(update.operands[0]) != arg)
                return std::nullopt;
            const auto by = source(update.operands[1]);
            if (by == none || g.insts[by].op != Op::Const) return std::nullopt;
            auto d = static_cast<std::uint32_t>(g.insts[by].imm);
            if (update.lifted.op == lift::Opcode::AddWrapping) d = 0U - d;
            else if (update.lifted.op != lift::Opcode::Subtract &&
                     update.lifted.op != lift::Opcode::SubtractWrapping) return std::nullopt;
            if (!d || d > 0x7fffffff) return std::nullopt;
            children.bound = std::min(children.bound, d);
            children.sites.push_back(b);
        }
        if (children.sites.size() < 2) return std::nullopt;
        return children;
    }

    // Use the same splice as an ordinary inlined call. Keep the single
    // leaf as a fallback when the additional paths would exceed a limit.
    void parent_of_leaves(Function& g, const Children& children, Size cost, LeafPath& leaf) {
        cost.ops += children.sites.size() * leaf.size.ops;
        if (cost.ops > max_callee_ops) return;
        for (const auto b : children.sites) {
            const auto site = call_site(g, b);
            if (!site || !compatible(g, *site, *leaf.ir)) return;
            cost.extended += clone_cost(g, *site, *leaf.ir);
            if (cost.extended > max_extended_caller_cost) return;
            splice(g, *site, *leaf.ir);
        }
        cost.blocks = g.blocks.size();
        if (inlining_refusal(g, cost)) return;
        auto parent = std::make_shared<LeafPath>();
        parent->test = leaf.test;
        parent->bound = children.bound;
        parent->size = cost;
        parent->ir = std::make_shared<const Function>(std::move(g));
        leaf.parent = std::move(parent);
    }

    // The leaf path of a function that calls itself: from the entry the code
    // runs straight to a branch on a test of the arguments, one side of which
    // returns without a frame.
    std::optional<LeafPath> leaf_path(std::uint32_t function, std::vector<std::uint32_t>& chain) {
        const auto [found, inserted] = leaf_paths_.try_emplace(function);
        if (!inserted) return found->second;
        const auto program = source_.program ? source_.program(function, chain.back()) : InlineSource::CalleeProgram{};
        if (!program.settled) leave(function, chain.back());
        if (!program.settled || program.region == nullptr) return std::nullopt;
        const auto& region = *program.region;
        if (!region.program || region.entries.empty() || region.entries.front().block != 0) return std::nullopt;
        if (std::ranges::any_of(region.entries.front().reads,
                                [&](auto slot) { return slot >= region.parameter_count; })) return std::nullopt;
        if (uses_storage_regions(image_.functions.at(function)) || makes_requests(image_.functions.at(function))) {
            return std::nullopt;
        }
        const auto base = size_of(region);
        if (base.blocks > max_callee_blocks || base.ops > max_callee_ops) return std::nullopt;
        auto built = build_inline_callee(image_, region, variant_, false, {}, kept(region));
        if (!built.program) return std::nullopt;
        auto& g = built.program->ir;
        restrict_to_function_entry(g);
        const auto own = inline_into(g, chain, 1, base);
        detail::remove_unreachable(g);
        detail::compact(g);

        auto b = g.entries.front().ir_block;
        for (std::size_t steps = 0; g.blocks[b].succs.size() == 1; ++steps) {
            if (steps > g.blocks.size() ||
                std::ranges::any_of(g.blocks[b].insts, [&](auto id) { return needs_frame(g.insts[id]); })) {
                return std::nullopt;
            }
            b = g.blocks[b].succs.front();
        }
        if (g.blocks[b].insts.empty() ||
            std::ranges::any_of(g.blocks[b].insts, [&](auto id) { return needs_frame(g.insts[id]); })) {
            return std::nullopt;
        }
        const auto branch = g.blocks[b].insts.back();
        if (g.insts[branch].op != Op::Branch || g.blocks[b].succs.size() != 2 ||
            g.blocks[b].succs[0] == g.blocks[b].succs[1]) {
            return std::nullopt;
        }
        LeafPath leaf;
        leaf.test = g.insts[branch].operands[0];
        if (!from_arguments(g, leaf.test)) return std::nullopt;
        const bool on_true = returns_without_a_frame(g, g.blocks[b].succs[0]);
        const bool on_false = returns_without_a_frame(g, g.blocks[b].succs[1]);
        if (on_true == on_false) return std::nullopt;
        leaf.side = on_true;
        const auto children = leaf_children(g, leaf);
        std::optional<Function> parent;
        if (children) parent = g;
        // The branch becomes a jump to that side. The other is unreachable
        // then: it leads to a frame, and that side to none.
        const auto kept = g.blocks[b].succs[on_true ? 0 : 1];
        const auto dropped = g.blocks[b].succs[on_true ? 1 : 0];
        if (g.blocks[dropped].preds.size() != 1) return std::nullopt;
        g.blocks[dropped].preds.clear();
        g.blocks[b].succs = {kept};
        g.insts[branch].op = Op::Jump;
        g.insts[branch].operands[0] = none;
        detail::remove_unreachable(g);
        if (g.blocks.size() > max_dispatch_blocks) return std::nullopt;
        leaf.size = {g.blocks.size(), std::min<std::uint64_t>(base.ops, g.insts.size())};
        leaf.ir = std::make_shared<const Function>(std::move(g));
        if (children) parent_of_leaves(*parent, *children, own, leaf);
        found->second = std::move(leaf);
        return found->second;
    }

    static const char* inlining_refusal(const Function& f, const Size& size) {
        if (size.blocks > max_callee_blocks) return "callee block limit after nested inlining";
        if (size.ops > max_callee_ops) return "callee operation limit after nested inlining";
        if (!inlinable(f)) return needs_a_frame;
        return nullptr;
    }

public:
    // Whether a function is a callee no rule inlines, whatever it calls.
    static bool keeps_its_frame(const nvr::Function& function) {
        return uses_storage_regions(function) || makes_requests(function);
    }

private:
    // Whether a function has a storage region operation (NVR 1.7) in any
    // block, lifted or not.
    static bool uses_storage_regions(const nvr::Function& function) {
        return std::any_of(function.blocks.begin(), function.blocks.end(), [](const nvr::Block& block) {
            return std::any_of(block.exits.begin(), block.exits.end(), [](const nvr::Exit& exit) {
                return exit.kind == nvr::ExitKind::State && nvr::is_region_operation(exit.operation);
            });
        });
    }

    // Whether the function makes a host request in any block. Such a request
    // needs a frame of its own to be served in place (Op::HostReady); inlined,
    // it would deoptimize every time. In practice these are the standard
    // library's wrappers of one import, also those that return early for an
    // empty argument: their callers stay out by the call that is left.
    static bool makes_requests(const nvr::Function& function) {
        return std::ranges::any_of(function.blocks, [](const nvr::Block& block) {
            return std::ranges::any_of(block.exits, [](const nvr::Exit& exit) { return exit.kind == nvr::ExitKind::Host; });
        });
    }

    // The callee's code from entry 0 never writes a frame, never calls, also
    // no kernel (needs_frame), and reads only the counters at entry.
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
                case Op::WriteBack:
                case Op::PureKernel: return false;
                case Op::FastOp:
                    if (charges_steps(in.imm)) return false;
                    break;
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

    // Tests the arguments of the call in `block` and runs the callee's leaf
    // path in place where the test selects it, else the call as before.
    void splice_leaf_path(Function& f, std::uint32_t block, const LeafPath& leaf) {
        const auto site = call_site(f, block).value();
        const auto resume = f.blocks[block].succs.front();
        const auto origin = f.insts[site.call];
        const auto make = [&](Inst in) {
            in.origin_block = origin.origin_block;
            in.origin_function = origin.origin_function;
            in.origin_seq = origin.origin_seq;
            return add_inst(f, std::move(in));
        };
        const auto inlined = add_block(f, f.blocks[block]);
        const auto called = add_block(f, f.blocks[block]);

        // The call as it was, for the other side. The block's step is counted
        // on both: a deoptimization of FrameEnter replays the block.
        const auto charged = origin.operands[0];
        const bool charges_here = f.insts[charged].op == Op::CounterAdd &&
                                  std::ranges::find(f.blocks[block].insts, charged) != f.blocks[block].insts.end();
        std::map<std::uint32_t, std::uint32_t> copies;
        auto state = origin.state;
        const auto copy = [&](std::uint32_t id) {
            if (id == none) return;
            auto in = f.insts[id];
            if (const auto found = copies.find(in.operands[0]); found != copies.end()) in.operands[0] = found->second;
            if (in.state != none) in.state = state;
            copies[id] = add_inst(f, std::move(in));
            f.blocks[called].insts.push_back(copies[id]);
        };
        if (charges_here) {
            copy(charged);
            auto committed = f.states[state];
            if (committed.blocks == charged) committed.blocks = copies.at(charged);
            state = static_cast<std::uint32_t>(f.states.size());
            f.states.push_back(std::move(committed));
        }
        copy(site.write_back);
        copy(site.call);
        for (const auto word : site.words) copy(word);
        copy(site.reload);
        copy(site.kernel_reload);
        copy(site.jump);

        // The call moves to a block of its own, the frame's cells with it.
        auto& insts = f.blocks[block].insts;
        const auto moves = [&](std::uint32_t id) {
            return id == site.write_back || id == site.call || id == site.reload || id == site.jump ||
                   id == site.kernel_reload || std::ranges::find(site.words, id) != site.words.end() ||
                   f.insts[id].op == Op::FrameEnter || (charges_here && id == charged);
        };
        std::ranges::copy_if(insts, std::back_inserter(f.blocks[inlined].insts), moves);
        std::erase_if(insts, moves);
        std::map<std::uint32_t, std::uint32_t> made;
        const std::function<std::uint32_t(std::uint32_t)> at_call = [&](std::uint32_t id) -> std::uint32_t {
            if (const auto found = made.find(id); found != made.end()) return found->second;
            auto in = leaf.ir->insts[id];
            std::uint32_t value = none;
            if (in.op == Op::EntryLoad) {
                value = f.extras[f.insts[site.call].extra + in.imm];
            } else if (in.op == Op::Phi) {
                value = at_call(leaf.ir->extras[in.extra]);
            } else {
                for (auto& operand : in.operands) {
                    if (operand != none) operand = at_call(operand);
                }
                if (id == leaf.test && leaf.bound) {
                    Inst bound;
                    bound.op = Op::Const;
                    bound.type = integer(32);
                    bound.imm = leaf.bound;
                    in.operands[1] = make(bound);
                    insts.push_back(in.operands[1]);
                }
                in.guard = none;
                value = make(std::move(in));
                insts.push_back(value);
            }
            made[id] = value;
            return value;
        };
        const auto test = at_call(leaf.test);
        Inst branch;
        branch.op = Op::Branch;
        branch.operands[0] = test;
        insts.push_back(make(std::move(branch)));
        f.blocks[block].succs = leaf.side ? std::vector{inlined, called} : std::vector{called, inlined};
        f.blocks[inlined].preds = {block};
        f.blocks[inlined].succs = {resume};
        f.blocks[called].preds = {block};
        replace_pred(f.blocks[resume], block, inlined);

        // The call returns to the join of the leaf path's returns.
        const auto join = splice(f, call_site(f, inlined).value(), *leaf.ir, true);
        f.blocks[called].succs = {join};
        f.blocks[join].preds.push_back(called);
        for (const auto id : f.blocks[join].insts) {
            if (f.insts[id].op != Op::Phi) break;
            const auto from = f.insts[id].extra;
            f.insts[id].extra = static_cast<std::uint32_t>(f.extras.size());
            for (std::uint32_t k = 0; k < f.insts[id].count; ++k) f.extras.push_back(f.extras[from + k]);
            f.extras.push_back(copies.at(id));
            ++f.insts[id].count;
        }
        ++f.pass_counts["inline.leaf_path"];
        if (leaf.bound) ++f.pass_counts["inline.leaf_parent"];
    }

    // Copies `g` into `f` in place of the call at `site`. Returns the block
    // its returns join in. With `also_called` the call itself will return
    // there as well.
    std::uint32_t splice(Function& f, const CallSite& site, const Function& g, bool also_called = false) {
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
        // The callee's type tests, each as the equal one `f` has already:
        // equal checks of one entry then have one key in value numbering.
        std::vector<std::uint32_t> tests;
        for (const auto& test : g.type_tests) {
            const auto found = std::find(f.type_tests.begin(), f.type_tests.end(), test);
            tests.push_back(static_cast<std::uint32_t>(found - f.type_tests.begin()));
            if (found == f.type_tests.end()) f.type_tests.push_back(test);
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
                in.op == Op::AllocObject || in.op == Op::Append || in.op == Op::FastOp) {
                in.aux += oe;
            }
            if (in.op == Op::Dispatch) in.imm += od;
            // The counter checks and the returns of a callee without inline
            // kernels see the caller's K, which does not change in it.
            if ((in.op == Op::Budget || in.op == Op::TextRun) && in.operands[1] == none) in.operands[1] = kernel;
            if (in.op == Op::Return && in.operands[2] == none) in.operands[2] = kernel;
            if (in.op == Op::CheckKind || in.op == Op::TestKind) in.imm = tests.at(in.imm);
            f.insts.push_back(std::move(in));
        }
        f.exits.insert(f.exits.end(), g.exits.begin(), g.exits.end());
        f.own_exits.insert(f.own_exits.end(), g.own_exits.begin(), g.own_exits.end());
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
            state.tag = map(state.tag);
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
        std::uint64_t cells = 0;
        {
            auto& insts = f.blocks[x].insts;
            for (const auto id : insts) {
                if (f.insts[id].op != Op::FrameEnter) continue;
                f.insts[id].flags |= Charged;
                cells = f.insts[id].imm;
            }
            if (cells == 0 && task_variant(f.variant)) throw std::logic_error("tier 3: an inlined call without its frame's cells");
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
            if (cells != 0) {
                Inst leave;
                leave.op = Op::FrameLeave;
                leave.imm = cells;
                leave.flags = Effect;
                leave.origin_block = f.insts[ret].origin_block;
                leave.origin_function = f.insts[ret].origin_function;
                leave.origin_seq = f.insts[ret].origin_seq;
                const auto leave_id = add_inst(f, std::move(leave));
                f.blocks[b].insts.insert(f.blocks[b].insts.end() - 1, leave_id);
            }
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
        // the callee's blocks run before the caller's next ones. So does one
        // that an operation with steps of its own goes on at.
        const bool after_call = also_called || follows_charge(f, resume) || std::any_of(
            f.blocks[resume].preds.begin(), f.blocks[resume].preds.end(), [&](std::uint32_t p) {
                return call_site(f, p).has_value() || std::ranges::any_of(f.blocks[p].preds, [&](std::uint32_t q) {
                    return f.blocks[q].succs.size() == 1 && call_site(f, q).has_value();
                });
            });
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
        return join;
    }

    // Whether some path to `block` has an operation that charges steps of its
    // own (charges_own_steps) after its last Budget and its last counted block.
    static bool follows_charge(const Function& f, std::uint32_t block) {
        std::vector<std::uint8_t> seen(f.blocks.size(), 0);
        std::vector<std::uint32_t> work(f.blocks[block].preds.begin(), f.blocks[block].preds.end());
        while (!work.empty()) {
            const auto b = work.back();
            work.pop_back();
            if (seen[b]) continue;
            seen[b] = 1;
            const auto& insts = f.blocks[b].insts;
            const auto last = std::find_if(insts.rbegin(), insts.rend(), [&](std::uint32_t id) {
                const auto& in = f.insts[id];
                return in.op == Op::Budget || in.op == Op::BudgetHeld || in.op == Op::CounterAdd || charges_own_steps(f, in);
            });
            if (last == insts.rend()) work.insert(work.end(), f.blocks[b].preds.begin(), f.blocks[b].preds.end());
            else if (charges_own_steps(f, f.insts[*last])) return true;
        }
        return false;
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
        state.tag = state.tag == none ? none : edge(state.tag);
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
    const Variant variant_;
    std::uint64_t limit_ = 0;
    std::uint64_t total_ = 0;
    // Of open callees: their ops in the root, apart from `total_`, what the
    // programs formed for them took, and their calls inlined.
    std::uint64_t total_open_ = 0;
    Opening formed_;
    std::uint64_t opened_ = 0;
    // Callees prepared so far, by inline chain, function and level.
    std::map<std::vector<std::uint32_t>, PreparedCallee> prepared_;
    // Leaf paths found so far, by function (none: it has no such path).
    std::map<std::uint32_t, std::optional<LeafPath>> leaf_paths_;
};

} // namespace

bool expects_inline_kernel(const nvr::Image& image, const tier2::Region& program, const InlineSource& source) {
    if (has_inline_kernel(image, program)) return false;
    // For a kernel further down, the limits on growth decide too often.
    constexpr std::uint32_t max_expected_depth = 2;
    enum class Finds : std::uint8_t { Frame, Nothing, Kernel };
    std::map<std::uint32_t, Finds> found{{program.function, Finds::Frame}};
    // What inlining `callee` would bring; a callee that keeps a call keeps
    // its frame, unless the call hardly ever runs. Each callee is asked once.
    const auto finds = [&](const auto& self, std::uint32_t callee, std::uint32_t within, std::uint32_t level) -> Finds {
        const auto [known, first] = found.try_emplace(callee, Finds::Frame);
        if (!first) return known->second;
        const auto target = source.program(callee, within);
        if (!target.settled) return target.cold && level > 1 ? Finds::Nothing : Finds::Frame;
        if (target.region == nullptr || level > max_depth || Inliner::keeps_its_frame(image.functions.at(callee))) return Finds::Frame;
        const auto size = size_of(*target.region);
        if (size.blocks > max_callee_blocks || size.ops > max_callee_ops) return Finds::Frame;
        auto result = level <= max_expected_depth && has_inline_kernel(image, *target.region) ? Finds::Kernel : Finds::Nothing;
        for (const auto& op : target.region->code) {
            if (op.code != tier2::Code::Call) continue;
            const auto inner = self(self, op.a, callee, level + 1);
            if (inner == Finds::Frame) return Finds::Frame;
            result = std::max(result, inner);
        }
        return found[callee] = result;
    };
    return std::ranges::any_of(program.code, [&](const auto& op) {
        return op.code == tier2::Code::Call && finds(finds, op.a, program.function, 1) == Finds::Kernel;
    });
}

std::string inline_calls(const nvr::Image& image, Function& function, const InlineSource& source, bool verify) {
    if (function.region == nullptr) return {};
    Inliner(image, source, function.variant).run(function);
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
